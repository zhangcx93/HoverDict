#include "ai/ai_internal.h"
#include "ai/http_client.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstring>

namespace hoverdict {
namespace ai_detail {

namespace {

bool isPreResponseConnectionReset(const HttpResponse& resp) {
    return resp.statusCode == 0 && resp.error.find("connection reset") != std::string::npos;
}

size_t trailingIncompleteUtf8Bytes(const std::string& s) {
    if (s.empty()) return 0;
    size_t cont = 0;
    while (cont < 3 && cont < s.size()) {
        const unsigned char b = static_cast<unsigned char>(s[s.size() - 1 - cont]);
        if ((b & 0xC0u) == 0x80u) ++cont;
        else break;
    }
    if (cont == s.size() || cont >= 3) return 0;
    const unsigned char lead = static_cast<unsigned char>(s[s.size() - 1 - cont]);
    size_t expectedLen = 1;
    if (lead < 0x80u) expectedLen = 1;
    else if ((lead & 0xE0u) == 0xC0u && lead >= 0xC2u) expectedLen = 2;
    else if ((lead & 0xF0u) == 0xE0u) expectedLen = 3;
    else if ((lead & 0xF8u) == 0xF0u && lead <= 0xF4u) expectedLen = 4;
    else return 0;
    const size_t haveLen = cont + 1;
    return (haveLen < expectedLen) ? haveLen : 0;
}

bool parseChatResponse(CloudConnectorKind kind,
                       const std::string& body,
                       std::string& outText,
                       std::string& outUsage,
                       std::string& outErr,
                       bool* outThinkingConsumed = nullptr,
                       bool* outTruncated = nullptr,
                       std::string* outFinishReason = nullptr) {
    if (kind == CloudConnectorKind::GeminiNative) {
        return parseGeminiNativeResponse(body, outText, outUsage, outErr,
                                         outThinkingConsumed, outTruncated, outFinishReason);
    }
    if (kind == CloudConnectorKind::OllamaNative) {
        return parseOllamaNativeResponse(body, outText, outUsage, outErr,
                                         outThinkingConsumed, outTruncated, outFinishReason);
    }
    return parseOpenAiChatResponse(body, outText, outUsage, outErr,
                                   outThinkingConsumed, outTruncated, outFinishReason);
}

struct ConnectorCallContext {
    std::string normEp;
    CloudConnectorKind kind = CloudConnectorKind::GenericOpenAi;
    bool isLocal = false;
    bool explicitOllamaNativeUrl = false;
    bool hasImg = false;
    std::string capKey;
    EndpointCapFlags caps;
    std::string targetUrl;
    std::string bearerTok;
    std::string extraHdrs;

    bool init(const ChatCallRequest& req, bool streaming, std::string& outErr) {
        normEp = normalizeEndpointUrl(req.endpoint);
        if (normEp.empty()) { outErr = "Endpoint URL is empty"; return false; }

        kind = detectCloudConnector(normEp);
        isLocal = isLocalEndpointUrl(normEp);
        capKey = makeEndpointCapKey(normEp, req.model);
        caps = getEndpointCapFlags(capKey);

        if (kind == CloudConnectorKind::OllamaNative && req.audioBytes && !req.audioBytes->empty()) {
            // Ollama /api/chat lacks input_audio; route multimodal audio calls via /v1/chat/completions.
            kind = CloudConnectorKind::GenericOpenAi;
        }
        if (kind == CloudConnectorKind::OllamaNative && !caps.fallbackToOpenAi && !caps.ollamaShowProbed) {
            probeOllamaModelCapabilities(normEp, req.model, req.apiKey, req.cancelFlag);
            caps = getEndpointCapFlags(capKey);
        }
        if (kind == CloudConnectorKind::OllamaNative && caps.fallbackToOpenAi) {
            kind = CloudConnectorKind::GenericOpenAi;
        }

        const std::string lowOrigPath = parseEndpointUrl(normEp).pathLower;
        explicitOllamaNativeUrl = (lowOrigPath.find("/api/chat") != std::string::npos ||
                                   lowOrigPath.find("/api/generate") != std::string::npos);
        hasImg = (req.jpegImage && !req.jpegImage->empty());
        refreshTargetUrl(req, streaming);
        bearerTok = (kind == CloudConnectorKind::GeminiNative) ? std::string{} : req.apiKey;
        extraHdrs = (kind == CloudConnectorKind::GeminiNative && !req.apiKey.empty())
            ? ("x-goog-api-key: " + req.apiKey + "\r\n") : std::string{};
        return true;
    }

    void refreshTargetUrl(const ChatCallRequest& req, bool streaming) {
        if (kind == CloudConnectorKind::GeminiNative) {
            targetUrl = streaming ? buildGeminiNativeStreamUrl(normEp, req.model)
                                  : buildGeminiNativeUrl(normEp, req.model);
        } else if (kind == CloudConnectorKind::OllamaNative) {
            targetUrl = buildOllamaNativeUrl(normEp);
        } else {
            targetUrl = normalizeOpenAiChatUrl(normEp);
        }
    }

    bool shouldSendOllamaThink(const std::string& model, bool forceThinkOff = false) const {
        if (caps.omitReasoningEffort) return false;
        if (forceThinkOff) return true;
        return caps.ollamaShowProbed ? caps.ollamaSupportsThinking : isLikelyThinkingModelName(model);
    }

    bool shouldFallbackOllama404(const HttpResponse& resp) const {
        return kind == CloudConnectorKind::OllamaNative && !explicitOllamaNativeUrl &&
               (resp.statusCode == 404 || resp.statusCode == 405) &&
               toLowerAscii(resp.body).find("model") == std::string::npos;
    }

    void switchToOpenAiFallback(const ChatCallRequest& req, bool streaming) {
        caps.fallbackToOpenAi = true;
        updateEndpointCapFlags(capKey, [](EndpointCapFlags& f) { f.fallbackToOpenAi = true; });
        kind = CloudConnectorKind::GenericOpenAi;
        refreshTargetUrl(req, streaming);
    }

    bool handleVisionRejection(const HttpResponse& resp, const std::string& streamErr, ChatCallResponse& out) const {
        if (!hasImg) return false;
        const bool rejected = isVisionRejectionError(resp.statusCode, resp.body) ||
                              (!streamErr.empty() && isVisionRejectionError(500, streamErr));
        if (!rejected) return false;
        updateEndpointCapFlags(capKey, [](EndpointCapFlags& f) { f.omitVision = true; });
        out.visionRejected = true;
        out.error = !streamErr.empty() ? streamErr : extractApiErrorMessage(resp.statusCode, resp.body);
        return true;
    }

    // Surgical + stepwise 400/422 downgrade shared by non-stream and stream paths.
    // Never mutates global EndpointCapCache on auth/key/region/quota/size errors, and only persists
    // speculative fallthrough downgrades to global cache once a downgraded retry succeeds.
    bool hasPendingSpeculativeCaps = false;

    void commitPendingCapsIfAny() {
        if (!hasPendingSpeculativeCaps) return;
        hasPendingSpeculativeCaps = false;
        const EndpointCapFlags committed = caps;
        updateEndpointCapFlags(capKey, [committed](EndpointCapFlags& f) {
            f.omitReasoningEffort   |= committed.omitReasoningEffort;
            f.geminiPreferLowThinking |= committed.geminiPreferLowThinking;
            f.omitJsonSchema        |= committed.omitJsonSchema;
            f.omitResponseFormat    |= committed.omitResponseFormat;
            f.omitMediaResolution   |= committed.omitMediaResolution;
        });
    }

    bool tryDowngradeOn4xx(const ChatCallRequest& req,
                           const std::string& lowBody,
                           bool allowSchemaDowngrade,
                           bool forceOllamaThinkOff,
                           const char*& forceOaiReasoning) {
        if (isNonCapability4xxErrorBody(lowBody)) return false;

        auto markExplicit = [&](auto fn) { fn(caps); updateEndpointCapFlags(capKey, fn); return true; };
        auto markSpeculative = [&](auto fn) { fn(caps); hasPendingSpeculativeCaps = true; return true; };

        if (kind == CloudConnectorKind::GeminiNative) {
            if (!caps.omitReasoningEffort &&
                (lowBody.find("thinking") != std::string::npos ||
                 lowBody.find("minimal") != std::string::npos ||
                 lowBody.find("budget") != std::string::npos)) {
                if (!caps.geminiPreferLowThinking) {
                    return markExplicit([](EndpointCapFlags& f) { f.geminiPreferLowThinking = true; });
                }
                return markExplicit([](EndpointCapFlags& f) { f.omitReasoningEffort = true; });
            }
            if (!caps.omitMediaResolution &&
                (lowBody.find("mediaresolution") != std::string::npos || lowBody.find("media_resolution") != std::string::npos)) {
                return markExplicit([](EndpointCapFlags& f) { f.omitMediaResolution = true; });
            }
            if (allowSchemaDowngrade && !caps.omitJsonSchema && schemaUsesJsonFormat(req.schema) &&
                (lowBody.find("schema") != std::string::npos || lowBody.find("propertyordering") != std::string::npos)) {
                return markExplicit([](EndpointCapFlags& f) { f.omitJsonSchema = true; });
            }
            if (!caps.geminiPreferLowThinking && !caps.omitReasoningEffort &&
                !isGeminiHeliumModel(req.model)) {
                return markSpeculative([](EndpointCapFlags& f) { f.geminiPreferLowThinking = true; });
            }
            if (!caps.omitReasoningEffort) return markSpeculative([](EndpointCapFlags& f) { f.omitReasoningEffort = true; });
            if (!caps.omitMediaResolution && hasImg) return markSpeculative([](EndpointCapFlags& f) { f.omitMediaResolution = true; });
            if (allowSchemaDowngrade && !caps.omitJsonSchema &&
                schemaUsesJsonFormat(req.schema) && req.schema != AiJsonSchemaKind::GenericJson) {
                return markSpeculative([](EndpointCapFlags& f) { f.omitJsonSchema = true; });
            }
            return false;
        }
        if (kind == CloudConnectorKind::OllamaNative) {
            const bool sendingThink = shouldSendOllamaThink(req.model, forceOllamaThinkOff);
            if (sendingThink && lowBody.find("think") != std::string::npos) {
                return markExplicit([](EndpointCapFlags& f) { f.omitReasoningEffort = true; });
            }
            if (sendingThink && !allowSchemaDowngrade) {
                return markSpeculative([](EndpointCapFlags& f) { f.omitReasoningEffort = true; });
            }
            if (allowSchemaDowngrade && !caps.omitJsonSchema &&
                schemaUsesJsonFormat(req.schema) && req.schema != AiJsonSchemaKind::GenericJson) {
                return (lowBody.find("schema") != std::string::npos || lowBody.find("format") != std::string::npos)
                    ? markExplicit([](EndpointCapFlags& f) { f.omitJsonSchema = true; })
                    : markSpeculative([](EndpointCapFlags& f) { f.omitJsonSchema = true; });
            }
            if (allowSchemaDowngrade && !caps.omitResponseFormat && schemaUsesJsonFormat(req.schema)) {
                return markSpeculative([](EndpointCapFlags& f) { f.omitResponseFormat = true; });
            }
            if (sendingThink) return markSpeculative([](EndpointCapFlags& f) { f.omitReasoningEffort = true; });
            return false;
        }

        const bool sentReasoning = !caps.omitReasoningEffort &&
            (kind == CloudConnectorKind::Bailian ||
             (forceOaiReasoning && forceOaiReasoning[0] != '\0') ||
             !chooseDefaultReasoningEffort(normEp, req.model).empty());
        if (sentReasoning) {
            const bool explicitThinkingReject =
                lowBody.find("reasoning") != std::string::npos ||
                lowBody.find("enable_thinking") != std::string::npos ||
                lowBody.find("thinking") != std::string::npos;
            if (kind == CloudConnectorKind::Bailian) {
                // Never speculatively disable `enable_thinking: false` on Bailian unless the error body explicitly rejects thinking.
                if (explicitThinkingReject) {
                    return markExplicit([](EndpointCapFlags& f) { f.omitReasoningEffort = true; });
                }
            } else if (explicitThinkingReject ||
                       !allowSchemaDowngrade || caps.omitResponseFormat || !schemaUsesJsonFormat(req.schema)) {
                forceOaiReasoning = nullptr;
                return explicitThinkingReject
                    ? markExplicit([](EndpointCapFlags& f) { f.omitReasoningEffort = true; })
                    : markSpeculative([](EndpointCapFlags& f) { f.omitReasoningEffort = true; });
            }
        }
        if (allowSchemaDowngrade &&
            (kind == CloudConnectorKind::OpenAiNative ||
             kind == CloudConnectorKind::Bailian ||
             (kind == CloudConnectorKind::GenericOpenAi && isLocal)) &&
            !caps.omitJsonSchema && schemaUsesJsonFormat(req.schema) && req.schema != AiJsonSchemaKind::GenericJson) {
            return (lowBody.find("json_schema") != std::string::npos || lowBody.find("schema") != std::string::npos ||
                    lowBody.find("response_format") != std::string::npos)
                ? markExplicit([](EndpointCapFlags& f) { f.omitJsonSchema = true; })
                : markSpeculative([](EndpointCapFlags& f) { f.omitJsonSchema = true; });
        }
        if (allowSchemaDowngrade && !caps.omitResponseFormat && schemaUsesJsonFormat(req.schema)) {
            return (lowBody.find("response_format") != std::string::npos)
                ? markExplicit([](EndpointCapFlags& f) { f.omitResponseFormat = true; })
                : markSpeculative([](EndpointCapFlags& f) { f.omitResponseFormat = true; });
        }
        return false;
    }
};

} // namespace

ChatCallResponse executeChatCompletion(const ChatCallRequest& req) {
    ChatCallResponse out;
    ConnectorCallContext ctx;
    if (!ctx.init(req, false, out.error)) return out;

    bool forceOllamaThinkOff = false;
    const char* forceOaiReasoning = nullptr;
    int minOutputTokens = (ctx.kind == CloudConnectorKind::OllamaNative && isOllamaMandatoryLowThinkModel(req.model))
        ? std::max(req.maxTokens, 1536) : 0;

    auto buildBody = [&]() -> std::string {
        if (ctx.kind == CloudConnectorKind::GeminiNative) {
            return buildGeminiNativePayload(req, ctx.caps.omitReasoningEffort, ctx.caps.omitMediaResolution,
                                            ctx.caps.omitJsonSchema, minOutputTokens,
                                            ctx.caps.geminiPreferLowThinking || req.preferLowThinking).dump();
        }
        if (ctx.kind == CloudConnectorKind::OllamaNative) {
            const bool sendThink = ctx.shouldSendOllamaThink(req.model, forceOllamaThinkOff);
            const char* thinkLvl = (sendThink && isOllamaMandatoryLowThinkModel(req.model)) ? "low" : nullptr;
            return buildOllamaNativePayload(req, false, sendThink, thinkLvl,
                                            ctx.caps.omitJsonSchema, ctx.caps.omitResponseFormat, minOutputTokens).dump();
        }
        const char* effOaiReasoning = forceOaiReasoning;
        if (!effOaiReasoning && req.preferLowThinking &&
            chooseDefaultReasoningEffort(req.endpoint, req.model) == "minimal") {
            effOaiReasoning = "low";
        }
        return buildOpenAiCompatiblePayload(req, ctx.kind, ctx.caps.omitReasoningEffort, ctx.caps.omitJsonSchema,
                                            ctx.caps.omitResponseFormat, effOaiReasoning, minOutputTokens).dump();
    };

    const bool canRetryTransient = (!ctx.isLocal || req.allowLocalTransientRetry);
    const int totalBudgetMs = std::max(1000, req.timeoutMs);
    const uint64_t overallDeadline = platform::monotonicMs() + static_cast<uint64_t>(totalBudgetMs);
    const bool hasAud = (req.audioBytes && !req.audioBytes->empty());
    const bool canHedge = req.allowHedge && canRetryTransient && totalBudgetMs >= 3500;

    std::string bodyStr = buildBody();
    HttpResponse resp;
    bool retriedConnReset = false;
    bool retriedThinkingBudget = false;

    for (int pass = 0; pass < 2; ++pass) {
        uint64_t now = platform::monotonicMs();
        if (now >= overallDeadline) { resp.error = "Timed out"; resp.statusCode = 0; break; }
        int remMs = static_cast<int>(overallDeadline - now);

        const bool usedHedge = (pass == 0 && canHedge && !retriedThinkingBudget);
        if (usedHedge) {
            HedgeCallParams hp{
                ctx.targetUrl, bodyStr, ctx.bearerTok, ctx.extraHdrs, ctx.capKey,
                ctx.isLocal, ctx.hasImg, hasAud, isSlowerCloudReasoningModel(req.model),
                overallDeadline, req.cancelFlag
            };
            resp = runHedgedPostRequest(hp);
        } else {
            resp = httpPostJson(ctx.targetUrl, bodyStr, ctx.bearerTok, remMs, req.cancelFlag, ctx.extraHdrs);
        }

        // Retry once immediately when a pooled keep-alive/HTTP2 socket resets before any response headers arrive.
        if (!usedHedge && !retriedConnReset && isPreResponseConnectionReset(resp) &&
            !(req.cancelFlag && req.cancelFlag->load(std::memory_order_acquire))) {
            uint64_t nowR = platform::monotonicMs();
            if (nowR + 800 < overallDeadline) {
                retriedConnReset = true;
                resp = httpPostJson(ctx.targetUrl, bodyStr, ctx.bearerTok,
                                    static_cast<int>(overallDeadline - nowR), req.cancelFlag, ctx.extraHdrs,
                                    /*isolatedConnection=*/!ctx.isLocal);
            }
        }

        // If a non-Ollama OpenAI-only proxy runs on port 11434 and returns 404/405 for /api/chat,
        // fall back cleanly to /v1/chat/completions and cache per endpoint|model.
        if (ctx.shouldFallbackOllama404(resp)) {
            uint64_t nowFb = platform::monotonicMs();
            if (nowFb + 500 < overallDeadline) {
                ctx.switchToOpenAiFallback(req, false);
                bodyStr = buildBody();
                resp = httpPostJson(ctx.targetUrl, bodyStr, ctx.bearerTok,
                                    static_cast<int>(overallDeadline - nowFb), req.cancelFlag, ctx.extraHdrs);
            }
        }

        if (ctx.handleVisionRejection(resp, {}, out)) return out;

        for (int dg = 0; dg < 3 && (resp.statusCode == 400 || resp.statusCode == 422); ++dg) {
            if (ctx.handleVisionRejection(resp, {}, out)) return out;
            if (!ctx.tryDowngradeOn4xx(req, toLowerAscii(resp.body), true, forceOllamaThinkOff, forceOaiReasoning)) break;
            uint64_t nowDg = platform::monotonicMs();
            if (nowDg >= overallDeadline) break;
            bodyStr = buildBody();
            resp = httpPostJson(ctx.targetUrl, bodyStr, ctx.bearerTok,
                                static_cast<int>(overallDeadline - nowDg), req.cancelFlag, ctx.extraHdrs);
        }

        if (resp.ok()) {
            ctx.commitPendingCapsIfAny();
            bool thinkingConsumed = false, truncated = false;
            std::string finishReason;
            bool parsed = parseChatResponse(ctx.kind, resp.body, out.assistantText, out.usageSummary, out.error,
                                            &thinkingConsumed, &truncated, &finishReason);
            // If a thinking model exhausted max_tokens/num_predict on hidden reasoning and returned empty content,
            // retry once with thinking disabled (or larger output budget if thinking cannot be turned off).
            if (!parsed && thinkingConsumed && !retriedThinkingBudget &&
                !(req.cancelFlag && req.cancelFlag->load(std::memory_order_relaxed))) {
                uint64_t nowTk = platform::monotonicMs();
                if (nowTk + 1500 < overallDeadline) {
                    retriedThinkingBudget = true;
                    if (ctx.kind == CloudConnectorKind::GeminiNative) {
                        minOutputTokens = std::max(req.maxTokens * 2, 4096);
                    } else if (ctx.kind == CloudConnectorKind::OllamaNative) {
                        if (!ctx.shouldSendOllamaThink(req.model, forceOllamaThinkOff) && !ctx.caps.omitReasoningEffort) {
                            forceOllamaThinkOff = true;
                        } else {
                            minOutputTokens = std::max(req.maxTokens * 2, 3072);
                        }
                    } else if (!ctx.caps.omitReasoningEffort && (!forceOaiReasoning || forceOaiReasoning[0] == '\0')) {
                        forceOaiReasoning = "none";
                    } else {
                        minOutputTokens = std::max(req.maxTokens * 2, 4096);
                    }
                    bodyStr = buildBody();
                    continue;
                }
            }
            out.ok = parsed;
            out.truncated = truncated;
            out.finishReason = std::move(finishReason);
            return out;
        }
        break;
    }

    if (!resp.ok()) {
        ctx.handleVisionRejection(resp, {}, out);
        out.error = !resp.error.empty() ? resp.error : extractApiErrorMessage(resp.statusCode, resp.body);
    }
    return out;
}

void ThinkTagStreamFilter::feed(const std::string& in, const std::function<void(const std::string&)>& emit) {
    if (in.empty()) return;
    static constexpr const char kOpenTag[] = "<think>";
    static constexpr size_t kOpenLen = 7;
    static constexpr const char kCloseTag[] = "</think>";
    static constexpr size_t kCloseLen = 8;

    std::string buf = pending_ + in;
    pending_.clear();

    std::string out;
    out.reserve(buf.size());
    size_t i = 0;
    while (i < buf.size()) {
        if (inThink_) {
            size_t closePos = buf.find(kCloseTag, i);
            if (closePos != std::string::npos) {
                i = closePos + kCloseLen;
                inThink_ = false;
                skipLeadingWs_ = true;
                continue;
            }
            const size_t maxKeep = std::min(kCloseLen - 1, buf.size() - i);
            for (size_t k = maxKeep; k > 0; --k) {
                if (std::memcmp(buf.data() + buf.size() - k, kCloseTag, k) == 0) {
                    pending_.assign(buf.data() + buf.size() - k, k);
                    break;
                }
            }
            break;
        }

        size_t ltPos = buf.find('<', i);
        if (ltPos == std::string::npos) {
            out.append(buf, i, buf.size() - i);
            break;
        }
        if (ltPos > i) out.append(buf, i, ltPos - i);
        const size_t rem = buf.size() - ltPos;
        if (rem >= kOpenLen) {
            if (std::memcmp(buf.data() + ltPos, kOpenTag, kOpenLen) == 0) {
                inThink_ = true;
                i = ltPos + kOpenLen;
            } else {
                out.push_back('<');
                i = ltPos + 1;
            }
        } else {
            if (std::memcmp(buf.data() + ltPos, kOpenTag, rem) == 0) {
                pending_.assign(buf.data() + ltPos, rem);
                break;
            }
            out.push_back('<');
            i = ltPos + 1;
        }
    }

    if (!utf8Carry_.empty()) {
        out.insert(0, utf8Carry_);
        utf8Carry_.clear();
    }

    if (skipLeadingWs_ && !out.empty()) {
        size_t firstNonWs = 0;
        while (firstNonWs < out.size() &&
               (out[firstNonWs] == ' ' || out[firstNonWs] == '\t' ||
                out[firstNonWs] == '\r' || out[firstNonWs] == '\n')) {
            ++firstNonWs;
        }
        if (firstNonWs > 0) out.erase(0, firstNonWs);
        if (!out.empty()) skipLeadingWs_ = false;
    }

    if (const size_t hold = trailingIncompleteUtf8Bytes(out); hold > 0) {
        utf8Carry_.assign(out.data() + (out.size() - hold), hold);
        out.erase(out.size() - hold);
    }

    if (!out.empty() && emit) emit(out);
}

void ThinkTagStreamFilter::flush(const std::function<void(const std::string&)>& emit) {
    std::string tail = std::move(utf8Carry_);
    utf8Carry_.clear();
    if (!inThink_ && !pending_.empty()) {
        tail += pending_;
    }
    pending_.clear();
    if (!tail.empty()) {
        skipLeadingWs_ = false;
        if (emit) emit(tail);
    }
}

SseDeltaExtractor::SseDeltaExtractor(CloudConnectorKind kind, bool preserveLeadingWs)
    : kind_(kind), thinkFilter_(preserveLeadingWs) {}

void SseDeltaExtractor::processLine(const std::string& rawLine,
                                    const std::function<void(const std::string&)>& onText) {
    if (done_) return;
    std::string line = rawLine;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty() || line[0] == ':') return;

    // Native Ollama /api/chat streams NDJSON (one JSON object per line, no "data:" prefix).
    if (kind_ == CloudConnectorKind::OllamaNative && line.rfind("data:", 0) != 0) {
        std::string trimmed = trimAscii(line);
        if (trimmed.empty() || trimmed.front() != '{') return;
        JsonValue chunk;
        if (!JsonValue::parse(trimmed, chunk) || !chunk.isObject()) return;
        sawSseData_ = true;
        rawFallback_.clear();
        if (chunk.get("error").isString() && !chunk.get("error").asString().empty()) {
            streamError_ = sanitizeErrorSnippet(chunk.get("error").asString());
            done_ = true;
            return;
        }
        if (std::string u = formatTokenUsage(chunk.get("prompt_eval_count").asInt(0),
                                             chunk.get("eval_count").asInt(0)); !u.empty()) {
            usageSummary_ = std::move(u);
        }
        if (chunk.get("message").isObject()) {
            const std::string& delta = chunk.get("message").get("content").asString();
            if (!delta.empty()) thinkFilter_.feed(delta, onText);
        }
        if (chunk.get("done").asBool(false)) {
            std::string doneReason = chunk.get("done_reason").asString();
            if (!doneReason.empty()) {
                finishReason_ = doneReason;
                if (doneReason == "length") truncated_ = true;
            }
            done_ = true;
        }
        return;
    }

    if (line.rfind("data:", 0) != 0) return;
    sawSseData_ = true;
    rawFallback_.clear();
    size_t pos = 5;
    while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) ++pos;
    std::string payload = line.substr(pos);
    if (payload.empty()) return;
    if (payload == "[DONE]") { done_ = true; return; }

    JsonValue chunk;
    if (!JsonValue::parse(payload, chunk) || !chunk.isObject()) return;

    if (kind_ == CloudConnectorKind::GeminiNative) {
        if (chunk.get("usageMetadata").isObject()) {
            const auto& um = chunk.get("usageMetadata");
            int imgTok = 0;
            if (um.get("promptTokensDetails").isArray()) {
                for (const auto& d : um.get("promptTokensDetails").asArray()) {
                    if (d.isObject() &&
                        (d.get("modality").asString() == "IMAGE" || d.get("modality").asString() == "AUDIO")) {
                        imgTok += d.get("tokenCount").asInt(0);
                    }
                }
            }
            if (std::string u = formatTokenUsage(um.get("promptTokenCount").asInt(0),
                                                 um.get("candidatesTokenCount").asInt(0),
                                                 imgTok,
                                                 um.get("thoughtsTokenCount").asInt(0),
                                                 um.get("cachedContentTokenCount").asInt(0)); !u.empty()) {
                usageSummary_ = std::move(u);
            }
        }
        const auto& cands = chunk.get("candidates");
        if (cands.isArray() && !cands.asArray().empty()) {
            const auto& cand0 = cands.asArray()[0];
            std::string finish = cand0.get("finishReason").asString();
            if (!finish.empty()) {
                finishReason_ = finish;
                if (finish == "MAX_TOKENS") truncated_ = true;
            }
            const auto& parts = cand0.get("content").get("parts");
            if (parts.isArray()) {
                std::string delta;
                for (const auto& p : parts.asArray()) {
                    if (!p.isObject() || p.get("thought").asBool(false)) continue;
                    const std::string& t = p.get("text").asString();
                    if (!t.empty()) delta += t;
                }
                if (!delta.empty()) thinkFilter_.feed(delta, onText);
            }
        }
        return;
    }

    if (chunk.get("usage").isObject()) {
        const auto& u = chunk.get("usage");
        if (std::string us = formatTokenUsage(u.get("prompt_tokens").asInt(0),
                                              u.get("completion_tokens").asInt(0)); !us.empty()) {
            usageSummary_ = std::move(us);
        }
    }
    const auto& choices = chunk.get("choices");
    if (!choices.isArray() || choices.asArray().empty()) return;
    const auto& ch0 = choices.asArray()[0];
    std::string finish = ch0.get("finish_reason").asString();
    if (!finish.empty()) {
        finishReason_ = finish;
        if (finish == "length") truncated_ = true;
    }
    std::string delta;
    std::string reasDelta;
    if (ch0.get("delta").isObject()) {
        const auto& d = ch0.get("delta");
        delta = d.get("content").asString();
        reasDelta = d.get("reasoning_content").asString();
    } else if (ch0.get("message").isObject()) {
        const auto& m = ch0.get("message");
        delta = m.get("content").asString();
        reasDelta = m.get("reasoning_content").asString();
    }
    if (!reasDelta.empty()) reasoningText_ += reasDelta;
    if (!delta.empty()) thinkFilter_.feed(delta, onText);
}

void SseDeltaExtractor::feed(const char* data, size_t len,
                             const std::function<void(const std::string&)>& onText) {
    if (!data || len == 0 || done_) return;
    if (!sawSseData_ && rawFallback_.size() < 262144) {
        rawFallback_.append(data, std::min<size_t>(len, 262144 - rawFallback_.size()));
    }
    lineBuf_.append(data, len);
    size_t start = 0;
    while (true) {
        size_t nl = lineBuf_.find('\n', start);
        if (nl == std::string::npos) break;
        processLine(lineBuf_.substr(start, nl - start), onText);
        start = nl + 1;
        if (done_) break;
    }
    if (start > 0) lineBuf_.erase(0, start);
}

void SseDeltaExtractor::finish(const std::function<void(const std::string&)>& onText) {
    if (!lineBuf_.empty() && !done_) {
        processLine(lineBuf_, onText);
        lineBuf_.clear();
    }
    if (!sawSseData_ && !rawFallback_.empty()) {
        JsonValue fbRoot;
        if (kind_ != CloudConnectorKind::GeminiNative && kind_ != CloudConnectorKind::OllamaNative &&
            JsonValue::parse(rawFallback_, fbRoot) && fbRoot.isObject()) {
            const auto& chs = fbRoot.get("choices");
            if (chs.isArray() && !chs.asArray().empty()) {
                const std::string rc = chs.asArray()[0].get("message").get("reasoning_content").asString();
                if (!rc.empty()) reasoningText_ = rc;
            }
        }
        std::string fullText, usage, err;
        if (parseChatResponse(kind_, rawFallback_, fullText, usage, err)) {
            if (!usage.empty()) usageSummary_ = usage;
            thinkFilter_.feed(fullText, onText);
        }
    }
    thinkFilter_.flush(onText);
}

ChatCallResponse executeChatCompletionStream(const ChatCallRequest& req,
                                             const std::function<void(const std::string&)>& onDelta) {
    ChatCallResponse out;
    ConnectorCallContext ctx;
    if (!ctx.init(req, true, out.error)) return out;

    int minOutputTokens = 0;
    auto buildBody = [&]() -> std::string {
        if (ctx.kind == CloudConnectorKind::GeminiNative) {
            return buildGeminiNativePayload(req, ctx.caps.omitReasoningEffort, ctx.caps.omitMediaResolution,
                                            ctx.caps.omitJsonSchema, minOutputTokens,
                                            ctx.caps.geminiPreferLowThinking || req.preferLowThinking).dump();
        }
        if (ctx.kind == CloudConnectorKind::OllamaNative) {
            const bool sendThink = ctx.shouldSendOllamaThink(req.model);
            const char* thinkLvl = (sendThink && isOllamaMandatoryLowThinkModel(req.model)) ? "low" : nullptr;
            const int minTok = std::max(minOutputTokens, (sendThink && thinkLvl) ? std::max(req.maxTokens, 2048) : 0);
            return buildOllamaNativePayload(req, true, sendThink, thinkLvl,
                                            ctx.caps.omitJsonSchema, ctx.caps.omitResponseFormat, minTok).dump();
        }
        JsonValue payload = buildOpenAiCompatiblePayload(req, ctx.kind, ctx.caps.omitReasoningEffort,
                                                         ctx.caps.omitJsonSchema, ctx.caps.omitResponseFormat,
                                                         nullptr, minOutputTokens);
        payload["stream"] = true;
        if (ctx.kind == CloudConnectorKind::Bailian) {
            JsonValue so = JsonValue::object();
            so["include_usage"] = true;
            payload["stream_options"] = std::move(so);
        }
        return payload.dump();
    };

    const int budgetMs = std::max(2000, req.timeoutMs);
    const uint64_t overallDeadline = platform::monotonicMs() + static_cast<uint64_t>(budgetMs);
    auto remainingBudgetMs = [&]() -> int {
        uint64_t now = platform::monotonicMs();
        return (now < overallDeadline) ? static_cast<int>(overallDeadline - now) : 0;
    };

    std::string bodyStr = buildBody();
    bool emittedAny = false;
    bool truncated = false;
    std::string accumulated, reasoningText, usageSummary, streamErr, finishReason;
    HttpResponse resp;

    auto runOnce = [&](int callTimeoutMs, bool isolated = false) {
        accumulated.clear();
        reasoningText.clear();
        streamErr.clear();
        finishReason.clear();
        truncated = false;
        emittedAny = false;
        SseDeltaExtractor extractor(ctx.kind, /*preserveLeadingWs=*/!req.assistantPrefix.empty());
        auto emitChunk = [&](const std::string& delta) {
            if (delta.empty()) return;
            emittedAny = true;
            accumulated += delta;
            if (onDelta) onDelta(delta);
        };
        resp = httpPostJsonStream(ctx.targetUrl, bodyStr, ctx.bearerTok, std::max(1000, callTimeoutMs),
                                  [&](const char* data, size_t len) -> bool {
                                      if (req.cancelFlag && req.cancelFlag->load(std::memory_order_relaxed)) return false;
                                      extractor.feed(data, len, emitChunk);
                                      return true;
                                  },
                                  req.cancelFlag, ctx.extraHdrs, isolated);
        if (resp.ok()) {
            extractor.finish(emitChunk);
            usageSummary = extractor.usageSummary();
            reasoningText = extractor.reasoningText();
            streamErr = extractor.streamError();
            finishReason = extractor.finishReason();
            truncated = extractor.truncated();
        }
    };

    const bool canRetryTransient = (!ctx.isLocal || req.allowLocalTransientRetry);
    const bool hasAud = (req.audioBytes && !req.audioBytes->empty());
    const bool canHedge = req.allowHedge && canRetryTransient && budgetMs >= 3500;

    if (canHedge) {
        HedgeCallParams hp{
            ctx.targetUrl, bodyStr, ctx.bearerTok, ctx.extraHdrs, ctx.capKey,
            ctx.isLocal, ctx.hasImg, hasAud, isSlowerCloudReasoningModel(req.model),
            overallDeadline, req.cancelFlag
        };
        HedgedStreamResult hr = runHedgedStreamRequest(hp, ctx.kind, onDelta);
        resp = std::move(hr.resp);
        accumulated = std::move(hr.accumulated);
        usageSummary = std::move(hr.usageSummary);
        streamErr = std::move(hr.streamErr);
        finishReason = std::move(hr.finishReason);
        truncated = hr.truncated;
        emittedAny = hr.emittedAny;
    } else {
        runOnce(budgetMs);
        if (!emittedAny && isPreResponseConnectionReset(resp) &&
            !(req.cancelFlag && req.cancelFlag->load(std::memory_order_acquire))) {
            if (int rem = remainingBudgetMs(); rem >= 800) runOnce(rem, /*isolated=*/!ctx.isLocal);
        }
    }

    if (!emittedAny && ctx.shouldFallbackOllama404(resp)) {
        if (int rem = remainingBudgetMs(); rem >= 500) {
            ctx.switchToOpenAiFallback(req, true);
            bodyStr = buildBody();
            runOnce(rem);
        }
    }

    if (!emittedAny && ctx.handleVisionRejection(resp, streamErr, out)) return out;

    const bool allowSchemaDowngrade = schemaUsesJsonFormat(req.schema);
    const char* unusedReasoning = nullptr;
    for (int dg = 0; dg < 3 && !emittedAny && (resp.statusCode == 400 || resp.statusCode == 422); ++dg) {
        if (ctx.handleVisionRejection(resp, {}, out)) return out;
        std::string lowBody = toLowerAscii(resp.body);
        if (!ctx.tryDowngradeOn4xx(req, lowBody, allowSchemaDowngrade, false, unusedReasoning)) {
            if (ctx.kind != CloudConnectorKind::GeminiNative &&
                ctx.kind != CloudConnectorKind::OllamaNative &&
                lowBody.find("stream") != std::string::npos) {
                int rem = remainingBudgetMs();
                if (rem < 1000) break;
                ChatCallRequest fbReq = req;
                fbReq.timeoutMs = rem;
                ChatCallResponse fb = executeChatCompletion(fbReq);
                if (fb.ok) {
                    ctx.commitPendingCapsIfAny();
                    std::string clean = stripThinkBlocks(fb.assistantText);
                    if (!clean.empty() && onDelta) onDelta(clean);
                    fb.assistantText = std::move(clean);
                }
                return fb;
            }
            break;
        }
        int rem = remainingBudgetMs();
        if (rem < 500) break;
        bodyStr = buildBody();
        runOnce(rem);
    }

    if (resp.ok() && truncated && !emittedAny &&
        !(req.cancelFlag && req.cancelFlag->load(std::memory_order_relaxed))) {
        if (int rem = remainingBudgetMs(); rem >= 2000) {
            logInfo("AI stream exhausted output budget before emitting content; retrying with larger token limit");
            minOutputTokens = std::max(req.maxTokens * 2, 4096);
            bodyStr = buildBody();
            runOnce(rem);
        }
    }

    if (!resp.ok()) {
        if (emittedAny && resp.error.empty()) {
            out.ok = true;
            out.assistantText = std::move(accumulated);
            out.reasoningText = std::move(reasoningText);
            out.usageSummary = std::move(usageSummary);
            out.truncated = truncated;
            out.finishReason = std::move(finishReason);
            return out;
        }
        if (!emittedAny) ctx.handleVisionRejection(resp, {}, out);
        out.assistantText = std::move(accumulated);
        out.reasoningText = std::move(reasoningText);
        out.error = !resp.error.empty() ? resp.error : extractApiErrorMessage(resp.statusCode, resp.body);
        return out;
    }

    if (resp.ok()) ctx.commitPendingCapsIfAny();

    if (!streamErr.empty() && !emittedAny) {
        out.error = std::move(streamErr);
        return out;
    }

    out.ok = true;
    out.assistantText = std::move(accumulated);
    out.reasoningText = std::move(reasoningText);
    out.usageSummary = std::move(usageSummary);
    out.truncated = truncated;
    out.finishReason = std::move(finishReason);
    return out;
}

} // namespace ai_detail
} // namespace hoverdict
