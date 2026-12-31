#include "caption/caption_client.h"
#include "caption/caption_context.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_translator.h"
#include "caption/local_speech_stream.h"
#include "caption/realtime_caption_session.h"
#include "ai/ai_client.h"
#include "ai/ai_chat_transport.h"
#include "ai/http_client.h"
#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace hoverdict {

namespace {

using namespace ai_detail;

std::string buildSinglePassAudioSystemPrompt(const std::string& targetLang,
                                             CaptionDisplayMode mode,
                                             const std::string& sceneContextBlock,
                                             bool continuingIncompleteSentence,
                                             bool hasLeadingOverlap) {
    const std::string silenceRule =
        "CRITICAL RULE 1: Check the attached audio clip first. If it has NO clearly intelligible spoken human words "
        "(silence, music, SFX, noise), output ONLY `O: [SILENCE]`" +
        std::string(continuingIncompleteSentence ? " (never repeat [Active incomplete sentence] on silence).\n" : ".\n");
    const std::string origRule = continuingIncompleteSentence
        ? (hasLeadingOverlap
               ? "2. The clip continues [Active incomplete sentence] (~0.16s leading audio overlap). Output `O:` as the updated combined sentence (deduplicating the boundary overlap only). Do not force a period if unfinished.\n"
               : "2. The clip continues [Active incomplete sentence] after a brief pause with ZERO audio overlap. Output `O:` as [Active incomplete sentence] followed by the newly spoken words (do NOT drop repeated boundary words). Do not force a period if unfinished.\n")
        : "2. Transcribe ONLY the words spoken in this clip in their original language with natural punctuation, using <scene> only to disambiguate proper nouns/jargon.\n";

    std::string prompt;
    if (mode == CaptionDisplayMode::OriginalOnly) {
        prompt = "Real-time live speech transcription engine.\n" + silenceRule + origRule +
                 "3. Put distinct sentences or natural subtitle breaks on separate lines inside `O:`. Plain text only:\n"
                 "O: <spoken words, or [SILENCE]>";
    } else {
        const std::string dest = targetLang.empty() ? "Simplified Chinese" : targetLang;
        prompt = "Real-time live speech transcription & simultaneous translation engine.\n" + silenceRule + origRule +
                 "3. Translate `O:` naturally into " + dest + " (keep terminology consistent with <scene>). If `O:` is ALREADY completely in " + dest +
                 ", output `T: [SAME]`. If mixed, translate only foreign parts into " + dest + ".\n"
                 "4. For multiple sentences/breaks, put matching lines in the exact same count & order in `O:` and `T:`. Plain text only:\n"
                 "O: <spoken words>\n"
                 "T: <natural " + dest + " translation, or [SAME]>";
    }
    if (!sceneContextBlock.empty()) prompt += "\n" + sceneContextBlock;
    return prompt;
}

std::string mergeAsrPromptHints(const std::string& asrContextHint,
                                const std::string& asrContinuationPrompt,
                                size_t maxBytes = 240) {
    return buildWhisperNaturalPrompt(asrContextHint, asrContinuationPrompt, maxBytes);
}

bool isExplicitAsrTranscribeModelName(const std::string& model) {
    const std::string low = toLowerAscii(trimAscii(model));
    if (low.empty()) return false;
    if (isSpeechModelName(low)) return true;
    static constexpr const char* kKeys[] = {
        "whisper", "transcribe", "sensevoice", "funasr", "parakeet", "canary", "moonshine", "-asr", "_asr", "/asr"
    };
    for (const char* k : kKeys) {
        if (low.find(k) != std::string::npos) return true;
    }
    return false;
}

void probeUncachedOllamaAudioIfNeeded(const std::string& primEp,
                                      const std::string& primMd,
                                      const std::string& primKey) {
    if (primEp.empty() || primMd.empty()) return;
    if (detectCloudConnector(primEp) == CloudConnectorKind::GenericOpenAi) {
        static std::mutex sMu;
        static std::unordered_map<std::string, uint64_t> sRetryAfter;
        const std::string key = normalizeEndpointUrl(primEp) + "|" + toLowerAscii(trimAscii(primMd));
        const uint64_t now = platform::monotonicMs();
        bool shouldProbeTags = false;
        {
            std::lock_guard<std::mutex> lk(sMu);
            auto it = sRetryAfter.find(key);
            if (it == sRetryAfter.end() || now >= it->second) {
                if (sRetryAfter.size() >= 64) sRetryAfter.clear();
                sRetryAfter[key] = now + 15000ULL;
                shouldProbeTags = true;
            }
        }
        if (shouldProbeTags) {
            LocalRuntimeManager::probeEndpointModels(primEp, primKey);
        }
    }
    if (detectCloudConnector(primEp) == CloudConnectorKind::OllamaNative) {
        probeOllamaModelCapabilities(primEp, primMd, primKey);
    }
}

std::string formatAudioDurSec(double sec) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2fs", sec);
    return buf;
}

bool isBailianSyncFlashAsrModel(const std::string& model) {
    const std::string low = toLowerAscii(trimAscii(model));
    if (low.find("realtime") != std::string::npos ||
        low.find("streaming") != std::string::npos ||
        low.find("filetrans") != std::string::npos) {
        return false;
    }
    return low.rfind("qwen-audio-", 0) == 0 || low.rfind("fun-asr-flash", 0) == 0;
}

bool executeBailianSyncFlashAsr(const std::string& endpoint,
                                const std::string& model,
                                const std::string& apiKey,
                                const std::vector<uint8_t>& wavBytes,
                                const std::string& contextHint,
                                int timeoutMs,
                                const std::atomic<bool>* cancelFlag,
                                std::string& outTranscript,
                                std::string& outError) {
    outTranscript.clear();
    outError.clear();

    const std::string norm = normalizeEndpointUrl(endpoint);
    std::string url = norm;
    if (url.find("/api/v1/services/") == std::string::npos) {
        std::string origin = parseEndpointUrl(norm).origin;
        if (origin.empty()) origin = "https://dashscope.aliyuncs.com";
        url = origin + "/api/v1/services/aigc/multimodal-generation/generation";
    }

    JsonValue msgs = JsonValue::array();
    const std::string cleanCtx = trimAscii(truncateUtf8Bytes(trimAscii(contextHint), 380));
    if (!cleanCtx.empty()) {
        JsonValue tp = JsonValue::object();
        tp["type"] = "input_text";
        tp["text"] = cleanCtx;
        JsonValue tc = JsonValue::array();
        tc.push_back(std::move(tp));
        JsonValue tm = JsonValue::object();
        tm["role"] = "user";
        tm["content"] = std::move(tc);
        msgs.push_back(std::move(tm));
    }

    JsonValue ia = JsonValue::object();
    ia["data"] = "data:audio/wav;base64," + base64Encode(wavBytes.data(), wavBytes.size());
    JsonValue ap = JsonValue::object();
    ap["type"] = "input_audio";
    ap["input_audio"] = std::move(ia);
    JsonValue ac = JsonValue::array();
    ac.push_back(std::move(ap));
    JsonValue am = JsonValue::object();
    am["role"] = "user";
    am["content"] = std::move(ac);
    msgs.push_back(std::move(am));

    JsonValue input = JsonValue::object();
    input["messages"] = std::move(msgs);

    JsonValue params = JsonValue::object();
    params["format"] = "wav";
    params["sample_rate"] = "16000";

    JsonValue payload = JsonValue::object();
    payload["model"] = trimAscii(model).empty() ? "qwen-audio-3.1-asr-flash" : trimAscii(model);
    payload["input"] = std::move(input);
    payload["parameters"] = std::move(params);

    HttpResponse resp = httpPostJson(url, payload.dump(), apiKey, timeoutMs, cancelFlag, "X-DashScope-SSE: disable\r\n");
    if (!resp.ok()) {
        outError = resp.error.empty() ? extractApiErrorMessage(resp.statusCode, resp.body) : resp.error;
        return false;
    }

    JsonValue root;
    if (!JsonValue::parse(resp.body, root) || !root.isObject()) {
        outError = "Invalid JSON response from Bailian ASR";
        return false;
    }

    std::string raw;
    if (root.get("sentence").get("text").isString()) {
        raw = root.get("sentence").get("text").asString();
    } else if (root.get("output").get("text").isString()) {
        raw = root.get("output").get("text").asString();
    } else if (root.get("output").get("sentence").get("text").isString()) {
        raw = root.get("output").get("sentence").get("text").asString();
    } else if (root.get("output").get("output").get("sentence").get("text").isString()) {
        raw = root.get("output").get("output").get("sentence").get("text").asString();
    }
    outTranscript = sanitizeCaptionTranscript(raw);
    return true;
}

} // namespace

std::string buildAudioTranscriptionsUrl(const std::string& chatOrBaseEndpoint) {
    const std::string norm = normalizeEndpointUrl(chatOrBaseEndpoint);
    if (norm.empty()) return {};
    const std::string lowPath = parseEndpointUrl(norm).pathLower;
    if (lowPath.find("/audio/transcriptions") != std::string::npos ||
        (lowPath.size() >= 10 && lowPath.compare(lowPath.size() - 10, 10, "/inference") == 0)) {
        return norm;
    }
    const std::string base = extractEndpointBaseForApi(norm);
    return base.empty() ? std::string{} : (base + "/v1/audio/transcriptions");
}

bool executeAudioTranscriptionsMultipart(const std::string& chatOrBaseEndpoint,
                                         const std::string& transcribeModel,
                                         const std::string& apiKey,
                                         const EncodedAudioChunk& enc,
                                         const std::string& promptHint,
                                         int timeoutMs,
                                         const std::atomic<bool>* cancelFlag,
                                         std::string& outTranscript,
                                         std::string& outError,
                                         bool sendTemperatureZero) {
    outTranscript.clear();
    outError.clear();
    const std::string url = buildAudioTranscriptionsUrl(chatOrBaseEndpoint);
    if (url.empty()) {
        outError = "Invalid transcription endpoint URL";
        return false;
    }
    const std::string boundary = "----HoverDictLiveCaptionBoundary9f4e2a1b";

    std::string body;
    body.reserve(enc.bytes.size() + 1024);
    auto addField = [&](const char* name, const std::string& val) {
        body += "--" + boundary + "\r\n";
        body += std::string("Content-Disposition: form-data; name=\"") + name + "\"\r\n\r\n";
        body += val + "\r\n";
    };

    addField("model", transcribeModel);
    addField("response_format", "json");
    if (sendTemperatureZero) addField("temperature", "0");
    if (!promptHint.empty()) addField("prompt", promptHint);

    body += "--" + boundary + "\r\n";
    body += "Content-Disposition: form-data; name=\"file\"; filename=\"speech." + enc.fileExt + "\"\r\n";
    body += "Content-Type: " + enc.mimeType + "\r\n\r\n";
    body.append(reinterpret_cast<const char*>(enc.bytes.data()), enc.bytes.size());
    body += "\r\n--" + boundary + "--\r\n";

    const std::string hdrs = "Content-Type: multipart/form-data; boundary=" + boundary + "\r\n";
    HttpResponse resp = httpPostJson(url, body, apiKey, timeoutMs, cancelFlag, hdrs);
    if (!resp.ok()) {
        outError = resp.error.empty() ? extractApiErrorMessage(resp.statusCode, resp.body) : resp.error;
        return false;
    }

    JsonValue j;
    if (JsonValue::parse(resp.body, j) && j.isObject()) {
        if (j.get("text").isString()) {
            outTranscript = sanitizeCaptionTranscript(j.get("text").asString());
            return true;
        }
        outError = extractApiErrorMessage(resp.statusCode, resp.body);
        return false;
    }
    const std::string trimmedBody = trimAscii(resp.body);
    const std::string lowHead = toLowerAscii(trimmedBody.substr(0, std::min<size_t>(32, trimmedBody.size())));
    if (lowHead.rfind("<!doctype", 0) == 0 || lowHead.rfind("<html", 0) == 0 ||
        (!trimmedBody.empty() && trimmedBody.front() == '{')) {
        outError = "Unexpected non-JSON transcription response";
        return false;
    }
    outTranscript = sanitizeCaptionTranscript(trimmedBody);
    return true;
}

bool testExternalAsrConnection(const AppConfig& cfg,
                               std::string& outError,
                               const std::atomic<bool>* cancelFlag,
                               int timeoutMs) {
    outError.clear();
    const std::string ep = trimAscii(cfg.ai.effectiveExternalAsrEndpoint());
    std::string md = trimAscii(cfg.ai.externalAsrModel);
    if (md.empty() && !trimAscii(cfg.ai.externalAsrEndpoint).empty()) md = "whisper-1";
    if (ep.empty() || md.empty()) {
        outError = "ASR endpoint or model is empty";
        return false;
    }
    const std::string key = trimAscii(cfg.ai.effectiveExternalAsrApiKey());

    std::vector<int16_t> silentPcm(4000, 0); // 0.25s @ 16kHz
    EncodedAudioChunk wav;
    encodePcm16MonoToWav(silentPcm.data(), silentPcm.size(), kCaptionSampleRate, wav.bytes);
    wav.mimeType = "audio/wav";
    wav.formatTag = "wav";
    wav.fileExt = "wav";

    const std::string lowPath = parseEndpointUrl(normalizeEndpointUrl(ep)).pathLower;
    const bool explicitMultipart = lowPath.find("/audio/transcriptions") != std::string::npos ||
                                   (lowPath.size() >= 10 && lowPath.compare(lowPath.size() - 10, 10, "/inference") == 0);
    const std::string lowMd = toLowerAscii(md);
    const bool isBailian = (detectCloudConnector(ep) == CloudConnectorKind::Bailian);
    const bool preferMultipart = explicitMultipart ||
                                 (!isBailian &&
                                  (lowMd.find("whisper") != std::string::npos ||
                                   lowMd.find("sensevoice") != std::string::npos ||
                                   lowMd.find("transcribe") != std::string::npos));

    auto tryChatAudio = [&](std::string& errOut) -> bool {
        if (isBailian && isBailianSyncFlashAsrModel(md)) {
            std::string syncTxt;
            return executeBailianSyncFlashAsr(ep, md, key, wav.bytes, {}, std::max(2000, timeoutMs),
                                              cancelFlag, syncTxt, errOut);
        }
        ChatCallRequest req;
        req.endpoint = ep;
        req.model = md;
        req.apiKey = key;
        req.systemPrompt = (lowMd.find("qwen3-asr") != std::string::npos)
            ? std::string{}
            : std::string("Transcribe spoken words only; output nothing on silence.");
        req.includeEmptySystemPrompt = (lowMd.find("qwen3-asr") != std::string::npos);
        req.audioBytes = &wav.bytes;
        req.audioMimeType = "audio/wav";
        req.audioFormatTag = "wav";
        req.maxTokens = 32;
        req.timeoutMs = std::max(2000, timeoutMs);
        req.cancelFlag = cancelFlag;
        req.schema = AiJsonSchemaKind::None;
        req.allowHedge = false;
        ChatCallResponse r = executeChatCompletion(req);
        if (r.ok || r.error.find("Empty content") != std::string::npos) return true;
        errOut = r.error;
        return false;
    };

    std::string dummyTxt;
    if (preferMultipart) {
        if (executeAudioTranscriptionsMultipart(ep, md, key, wav, "", std::max(2000, timeoutMs),
                                                cancelFlag, dummyTxt, outError, true)) {
            return true;
        }
        if (!explicitMultipart && !(cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
            std::string chatErr;
            if (tryChatAudio(chatErr)) { outError.clear(); return true; }
        }
        return false;
    }

    if (tryChatAudio(outError)) return true;
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return false;
    std::string mpErr;
    if (executeAudioTranscriptionsMultipart(ep, md, key, wav, "", std::max(2000, timeoutMs),
                                            cancelFlag, dummyTxt, mpErr, true)) {
        outError.clear();
        return true;
    }
    if (outError.empty()) outError = mpErr;
    return false;
}

ResolvedCaptionRoute resolveCaptionRoute(const AppConfig& cfg,
                                         const ModelManager& modelMgr) {
    ResolvedCaptionRoute r;
    const AiProvider prov = cfg.ai.effectiveProvider();

    InstalledModel speechModel;
    const bool hasLocalSpeech = SpeechRuntimeRunner::resolveInstalledSpeechModel(cfg, modelMgr, speechModel);

    if (prov == AiProvider::CloudApi && !trimAscii(cfg.ai.cloudEndpoint).empty() && !trimAscii(cfg.ai.cloudModel).empty()) {
        const std::string ep = trimAscii(cfg.ai.cloudEndpoint);
        const std::string md = trimAscii(cfg.ai.cloudModel);
        const std::string key = trimAscii(cfg.ai.cloudApiKey);
        const CloudConnectorKind kind = detectCloudConnector(ep);
        const std::string lowHost = parseEndpointUrl(normalizeEndpointUrl(ep)).hostLower;
        const std::string lowMd = toLowerAscii(md);

        r.primaryEndpoint = ep;
        r.primaryModel = md;
        r.primaryApiKey = key;
        r.translateEndpoint = ep;
        r.translateModel = cfg.ai.cloudTranslateModel.empty() ? md : trimAscii(cfg.ai.cloudTranslateModel);
        r.translateApiKey = key;
        r.translateIsDedicatedMt = isDedicatedMtModelName(r.translateModel);

        if (kind == CloudConnectorKind::GeminiNative) {
            r.kind = CaptionRouteKind::RealtimeGeminiLive;
            r.providerBadge = "Gemini Live";
            if (cfg.ai.cloudTranslateModel.empty() && lowMd.find("flash-lite") == std::string::npos) {
                if (isSlowerCloudReasoningModel(md)) {
                    r.translateModel = "gemini-3.5-flash-lite";
                    r.translateFallbackModel = md;
                } else {
                    r.translateModel = md;
                    r.translateFallbackModel = "gemini-3.5-flash-lite";
                }
            } else if (!cfg.ai.cloudTranslateModel.empty()) {
                // Fall back to primary model (or fast flash-lite when primary is a slow reasoning/pro model).
                const std::string fb = isSlowerCloudReasoningModel(md) ? "gemini-3.5-flash-lite" : md;
                if (fb != r.translateModel) {
                    r.translateFallbackModel = fb;
                } else if (toLowerAscii(r.translateModel).find("flash-lite") == std::string::npos) {
                    r.translateFallbackModel = "gemini-3.5-flash-lite";
                }
            }
            return r;
        }

        auto applyExplicitCloudAsrOverride = [&]() {
            const bool extMode = (toLowerAscii(trimAscii(cfg.ai.externalAsrMode)) == "external");
            const std::string extEp = trimAscii(cfg.ai.externalAsrEndpoint);
            const std::string extMd = trimAscii(cfg.ai.externalAsrModel);
            const std::string extKey = trimAscii(cfg.ai.externalAsrApiKey);
            if (extMode && (!extEp.empty() || !extMd.empty())) {
                r.externalSpeechEndpoint = extEp.empty() ? ep : extEp;
                r.externalSpeechModel = extMd.empty() ? "whisper-1" : extMd;
                r.externalSpeechApiKey = extKey.empty() ? key : extKey;
            } else if (isExplicitAsrTranscribeModelName(md)) {
                r.externalSpeechModel = md;
                if (cfg.ai.cloudTranslateModel.empty()) {
                    r.translateEndpoint.clear();
                    r.translateModel.clear();
                    r.translateIsDedicatedMt = false;
                }
            }
        };

        if (kind == CloudConnectorKind::Bailian) {
            r.kind = CaptionRouteKind::RealtimeBailian;
            r.providerBadge = "Bailian Live";
            applyExplicitCloudAsrOverride();
            if (!r.translateModel.empty()) {
                r.translateFallbackModel = (toLowerAscii(r.translateModel) != "qwen4-35b-a3b")
                    ? "qwen4-35b-a3b"
                    : "qwen3.8-flash";
            }
            return r;
        }

        if (kind == CloudConnectorKind::OpenAiNative || lowHost.find("api.openai.com") != std::string::npos) {
            r.kind = CaptionRouteKind::RealtimeOpenAi;
            r.providerBadge = "OpenAI Live";
            applyExplicitCloudAsrOverride();
            if (cfg.ai.cloudTranslateModel.empty() && isSlowerCloudReasoningModel(md)) {
                r.translateModel = "gpt-4o-mini";
                r.translateFallbackModel = md;
            }
            return r;
        }

        if ((lowHost.find("openrouter.ai") != std::string::npos &&
             (lowMd.find("gemini") != std::string::npos || isAudioCapableOmniModelName(lowMd))) ||
            isAudioCapableOmniModelName(lowMd)) {
            r.kind = CaptionRouteKind::SinglePassCloudAudio;
            r.providerBadge = "Cloud Audio";
            return r;
        }

        if (hasLocalSpeech) {
            r.kind = CaptionRouteKind::TwoStageLocalSpeech;
            r.localSpeechModel = std::move(speechModel);
            r.providerBadge = r.localSpeechModel.displayName + " + Cloud";
            return r;
        }

        if (kind == CloudConnectorKind::GenericOpenAi ||
            (toLowerAscii(trimAscii(cfg.ai.externalAsrMode)) == "external" &&
             !trimAscii(cfg.ai.externalAsrEndpoint).empty())) {
            r.kind = CaptionRouteKind::TwoStageOpenAiCloud;
            applyExplicitCloudAsrOverride();
            r.providerBadge = !r.externalSpeechModel.empty() ? r.externalSpeechModel : "Cloud Transcribe";
            return r;
        }
    }

    if (prov == AiProvider::BuiltinLocal || prov == AiProvider::ExternalLocal) {
        const std::string primEp = trimAscii(cfg.ai.effectivePrimaryEndpoint());
        const std::string primMd = trimAscii(cfg.ai.effectivePrimaryModel());
        const std::string primKey = trimAscii(cfg.ai.effectivePrimaryApiKey());
        const bool isSplit = cfg.ai.effectiveIsSplit();
        const bool builtinPrimaryReady = (prov != AiProvider::BuiltinLocal) ||
                                         !trimAscii(cfg.ai.managedLlama.modelPath).empty();
        const bool builtinTransReady = (prov != AiProvider::BuiltinLocal) ||
                                       (isSplit ? !trimAscii(cfg.ai.managedLlama.translateModelPath).empty()
                                                : builtinPrimaryReady);
        auto assignLocalStage2Translator = [&]() {
            if (!builtinTransReady) return;
            r.translateEndpoint = isSplit ? trimAscii(cfg.ai.effectiveTranslateEndpoint()) : primEp;
            r.translateModel = isSplit ? trimAscii(cfg.ai.effectiveTranslateModel()) : primMd;
            r.translateApiKey = isSplit ? trimAscii(cfg.ai.effectiveTranslateApiKey()) : primKey;
            r.translateIsDedicatedMt =
                (prov == AiProvider::BuiltinLocal && !cfg.ai.translateModel.empty() && cfg.ai.translateIsDedicatedMt) ||
                isDedicatedMtModelName(r.translateModel);
        };

        if (prov == AiProvider::ExternalLocal &&
            toLowerAscii(trimAscii(cfg.ai.externalAsrMode)) == "external") {
            const std::string asrEp = trimAscii(cfg.ai.effectiveExternalAsrEndpoint());
            std::string asrMd = trimAscii(cfg.ai.externalAsrModel);
            if (asrMd.empty() && !trimAscii(cfg.ai.externalAsrEndpoint).empty()) {
                asrMd = "whisper-1";
            }
            if (!asrEp.empty() && !asrMd.empty()) {
                r.kind = CaptionRouteKind::TwoStageLocalSpeech;
                r.externalSpeechEndpoint = asrEp;
                r.externalSpeechModel = asrMd;
                r.externalSpeechApiKey = trimAscii(cfg.ai.effectiveExternalAsrApiKey());
                assignLocalStage2Translator();
                r.providerBadge = asrMd;
                return r;
            }
            // Explicit External ASR mode with incomplete endpoint/model -> surface unconfigured hint
            r.kind = CaptionRouteKind::Unconfigured;
            return r;
        }

        if (hasLocalSpeech) {
            r.kind = CaptionRouteKind::TwoStageLocalSpeech;
            r.localSpeechModel = std::move(speechModel);
            assignLocalStage2Translator();
            r.providerBadge = r.localSpeechModel.displayName;
            return r;
        }

        if (builtinPrimaryReady && !primEp.empty() && !primMd.empty()) {
            if (!isAudioCapableOmniModelName(primMd) && !endpointModelSupportsOllamaAudio(primEp, primMd)) {
                probeUncachedOllamaAudioIfNeeded(primEp, primMd, primKey);
            }
            if (isAudioCapableOmniModelName(primMd) || endpointModelSupportsOllamaAudio(primEp, primMd)) {
                r.kind = CaptionRouteKind::SinglePassLocalOmni;
                r.primaryEndpoint = primEp;
                r.primaryModel = primMd;
                r.primaryApiKey = primKey;
                r.providerBadge = primMd;
                return r;
            }
        }
    }

    if (hasLocalSpeech) {
        r.kind = CaptionRouteKind::TwoStageLocalSpeech;
        r.localSpeechModel = std::move(speechModel);
        r.providerBadge = r.localSpeechModel.displayName;
        return r;
    }

    r.kind = CaptionRouteKind::Unconfigured;
    return r;
}

bool isRealtimeCaptionRouteKind(CaptionRouteKind k) {
    return k == CaptionRouteKind::RealtimeGeminiLive ||
           k == CaptionRouteKind::RealtimeOpenAi ||
           k == CaptionRouteKind::RealtimeBailian;
}

bool routeSupportsRealtimeLiveTranslate(CaptionRouteKind k) {
    return k == CaptionRouteKind::RealtimeGeminiLive ||
           k == CaptionRouteKind::RealtimeBailian;
}

std::string formatLiveTranslateGlossaryContext(const CaptionSessionContext& ctx) {
    std::string out = ctx.topic.empty() ? std::string{} : ("Context: " + ctx.topic + ".");
    if (!ctx.glossary.empty()) {
        if (!out.empty()) out += " ";
        out += "Glossary (use these exact translations when heard): " + ctx.glossary;
    }
    return out;
}

std::string buildRealtimeRouteSessionConfig(const AppConfig& cfg,
                                            const ResolvedCaptionRoute& route,
                                            CaptionDisplayMode dispMode,
                                            const CaptionSessionContext& initCtx,
                                            RealtimeSessionConfig& outCfg) {
    outCfg = RealtimeSessionConfig{};
    if (!isRealtimeCaptionRouteKind(route.kind)) return {};

    outCfg.endpoint = route.primaryEndpoint;
    outCfg.apiKey = route.primaryApiKey;

    if (route.kind == CaptionRouteKind::RealtimeGeminiLive) {
        // Keep Gemini `languageCodes` empty for native 88-language auto-detection (never forward OCR sourceLanguages).
        const std::string targetCode = (dispMode != CaptionDisplayMode::OriginalOnly)
            ? mapTargetLanguageToBcp47(cfg.targetLanguage) : std::string{};
        const bool wantLiveTr = cfg.captionUseLiveTranslate &&
                                dispMode != CaptionDisplayMode::OriginalOnly &&
                                !targetCode.empty();
        outCfg.kind = wantLiveTr ? RealtimeStreamKind::GeminiLiveTranslate
                                 : RealtimeStreamKind::GeminiLiveTranscribe;
        if (wantLiveTr) {
            outCfg.targetLanguageCode = targetCode;
            outCfg.initialPromptHint = initCtx.formatForCloudVocabulary();
            outCfg.initialGlossaryHint = formatLiveTranslateGlossaryContext(initCtx);
        } else {
            outCfg.initialPromptHint = initCtx.speechGrounded ? initCtx.formatForCloudVocabulary() : std::string{};
        }
    } else if (route.kind == CaptionRouteKind::RealtimeBailian) {
        // Keep `initialLanguageCodes` empty for native multilingual auto-detection (never forward OCR sourceLanguages).
        const std::string targetCode = (dispMode != CaptionDisplayMode::OriginalOnly)
            ? mapTargetLanguageToBailianLiveTranslateCode(cfg.targetLanguage) : std::string{};
        const bool wantLiveTr = cfg.captionUseLiveTranslate &&
                                dispMode != CaptionDisplayMode::OriginalOnly &&
                                !targetCode.empty();
        outCfg.kind = wantLiveTr ? RealtimeStreamKind::BailianLiveTranslate
                                 : RealtimeStreamKind::BailianRealtimeTranscribe;
        if (wantLiveTr) {
            outCfg.targetLanguageCode = targetCode;
            outCfg.initialGlossaryHint = formatLiveTranslateGlossaryContext(initCtx);
            if (toLowerAscii(trimAscii(route.translateModel)).find("livetranslate") != std::string::npos) {
                outCfg.modelOverride = trimAscii(route.translateModel);
            }
        } else {
            outCfg.initialPromptHint = initCtx.speechGrounded ? initCtx.formatForBailianAsrContext() : std::string{};
            if (!route.externalSpeechModel.empty()) {
                outCfg.modelOverride = trimAscii(route.externalSpeechModel);
            }
        }
    } else {
        outCfg.kind = RealtimeStreamKind::OpenAiRealtimeTranscribe;
        outCfg.initialPromptHint = initCtx.speechGrounded ? initCtx.formatForAsrPrompt() : std::string{};
        if (!route.externalSpeechModel.empty()) {
            outCfg.modelOverride = trimAscii(route.externalSpeechModel);
        }
    }

    std::string langSig;
    if (outCfg.kind == RealtimeStreamKind::BailianRealtimeTranscribe) {
        for (const auto& lc : sanitizeGeminiLanguageCodes(outCfg.initialLanguageCodes)) {
            langSig += lc + ",";
        }
    }
    return std::to_string(static_cast<int>(outCfg.kind)) + "|" +
           outCfg.targetLanguageCode + "|" +
           outCfg.modelOverride + "|" +
           langSig + "|" +
           route.primaryEndpoint + "|" +
           route.primaryApiKey;
}

CaptionTurnOutcome executeCaptionChunk(
    const AppConfig& cfg,
    const ResolvedCaptionRoute& route,
    const SpeechAudioChunk& audioChunk,
    CaptionDisplayMode displayMode,
    const std::string& rollingContextBlock,
    const std::string& asrContinuationPrompt,
    const std::function<bool(const AppConfig&, const std::atomic<bool>*,
                             std::shared_ptr<void>&, std::string&)>& prepareLocalLlm,
    const CaptionTurnCallbacks& cbs,
    const std::atomic<bool>* cancelFlag,
    const std::string& activeSentenceDraft,
    const std::string& activeTranslationDraft,
    const std::string& sceneContextBlock,
    const std::string& asrContextHint) {

    CaptionTurnOutcome outcome;
    if (audioChunk.pcm16Mono.empty() || route.kind == CaptionRouteKind::Unconfigured) {
        outcome.errorMessage = "Live Caption model not configured";
        return outcome;
    }
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return outcome;

    const uint64_t tStartMs = platform::monotonicMs();
    const bool isLocalRoute = (route.kind == CaptionRouteKind::SinglePassLocalOmni);
    const int timeoutMs = isLocalRoute
        ? std::clamp(cfg.ai.timeoutMs, 6000, 15000)
        : std::clamp(cfg.ai.timeoutMs, 5000, 8500);
    const double clipSec = (audioChunk.sampleRate > 0)
        ? (static_cast<double>(audioChunk.pcm16Mono.size()) / static_cast<double>(audioChunk.sampleRate))
        : 0.0;
    const std::string clipDur = formatAudioDurSec(clipSec);
    const bool extendingActive = !activeSentenceDraft.empty();

    // Path 1: Single-Pass Multimodal Audio SSE (Cloud Gemini/OpenRouter or Local Gemma 4 E2B/E4B)
    if (route.kind == CaptionRouteKind::SinglePassCloudAudio ||
        route.kind == CaptionRouteKind::RealtimeGeminiLive ||
        route.kind == CaptionRouteKind::SinglePassLocalOmni) {

        std::shared_ptr<void> localGuard;
        if (route.kind == CaptionRouteKind::SinglePassLocalOmni &&
            cfg.ai.effectiveProvider() == AiProvider::BuiltinLocal && prepareLocalLlm) {
            std::string wakeErr;
            if (!prepareLocalLlm(cfg, cancelFlag, localGuard, wakeErr)) {
                outcome.errorMessage = wakeErr;
                return outcome;
            }
        }

        const CloudConnectorKind kind = detectCloudConnector(normalizeEndpointUrl(route.primaryEndpoint));
        const bool isGeminiNative = (kind == CloudConnectorKind::GeminiNative);

        EncodedAudioChunk enc;
        if (route.kind == CaptionRouteKind::SinglePassLocalOmni) {
            encodePcm16MonoToWav(audioChunk.pcm16Mono.data(), audioChunk.pcm16Mono.size(),
                                 audioChunk.sampleRate, enc.bytes);
            enc.mimeType = "audio/wav";
            enc.formatTag = "wav";
            enc.fileExt = "wav";
        } else {
            encodeCaptionAudioForCloud(audioChunk.pcm16Mono.data(), audioChunk.pcm16Mono.size(),
                                       audioChunk.sampleRate, /*allowAac=*/isGeminiNative, enc);
        }

        const bool continuingIncomplete = extendingActive && !audioChunk.isFullUtteranceWindow;
        const bool hasLeadingOverlap = (audioChunk.leadingOverlapSamples > 0);
        ChatCallRequest req;
        req.endpoint = route.primaryEndpoint;
        req.model = route.primaryModel;
        req.apiKey = route.primaryApiKey;
        req.systemPrompt = buildSinglePassAudioSystemPrompt(
            cfg.targetLanguage, displayMode, sceneContextBlock, continuingIncomplete, hasLeadingOverlap);
        if (!rollingContextBlock.empty()) req.userText += rollingContextBlock;
        if (continuingIncomplete) {
            req.userText += "[Active incomplete sentence]\n" + activeSentenceDraft + "\n";
            req.userText += std::string("[Attached audio: next speech slice (") +
                            (hasLeadingOverlap ? "~0.16s leading overlap" : "no leading overlap") +
                            ") — output O: [SILENCE] if no clear speech; otherwise output the updated combined sentence" +
                            std::string(displayMode == CaptionDisplayMode::OriginalOnly ? "]" : " + full translation]");
        } else {
            req.userText += "[Attached audio — output O: [SILENCE] if no clear speech; otherwise transcribe ONLY words spoken in this clip]";
        }
        req.audioBytes = &enc.bytes;
        req.audioMimeType = enc.mimeType.c_str();
        req.audioFormatTag = enc.formatTag.c_str();
        req.maxTokens = 320;
        req.timeoutMs = timeoutMs;
        req.cancelFlag = cancelFlag;
        req.schema = AiJsonSchemaKind::None;
        req.allowLocalTransientRetry = (route.kind == CaptionRouteKind::SinglePassLocalOmni);
        const bool isLocalOrOllama = isLocalRoute ||
                                     cfg.ai.effectiveProvider() == AiProvider::ExternalLocal ||
                                     isLocalEndpointUrl(req.endpoint) ||
                                     (detectCloudConnector(req.endpoint) == CloudConnectorKind::OllamaNative);
        req.allowHedge = !isLocalOrOllama;

        const std::string& durationPriorPrefix = audioChunk.isFullUtteranceWindow ? std::string{} : activeSentenceDraft;
        auto reconcileWindowPartial = [&](ParsedCaptionTurn pt, bool isDone) -> ParsedCaptionTurn {
            if (!extendingActive || pt.explicitlyEmpty) return pt;
            if (!audioChunk.isFullUtteranceWindow) {
                return reconcileExtendedSentenceTurn(activeSentenceDraft, activeTranslationDraft, pt, isDone);
            }
            if (!isDone) {
                if (countUtf8Codepoints(normalizeCaptionCompareKey(pt.original)) <
                    countUtf8Codepoints(normalizeCaptionCompareKey(activeSentenceDraft))) {
                    pt.original = activeSentenceDraft;
                }
                const std::string nPrevT = normalizeCaptionCompareKey(activeTranslationDraft);
                const std::string nIncT = normalizeCaptionCompareKey(pt.translation);
                const bool extendsT = !nPrevT.empty() && nIncT.size() > nPrevT.size() &&
                                      nIncT.compare(0, nPrevT.size(), nPrevT) == 0;
                if (!activeTranslationDraft.empty() && !extendsT) pt.translation = activeTranslationDraft;
            }
            return pt;
        };

        std::string acc;
        ChatCallResponse resp = executeChatCompletionStream(req, [&](const std::string& delta) {
            acc += delta;
            if (!cbs.onStreamingUpdate) return;
            ParsedCaptionTurn pt = parseCaptionProtocolText(acc, displayMode, /*streamingPartial=*/true);
            if (!pt.explicitlyEmpty && !pt.original.empty() &&
                !isPlausibleSpeechForAudioDuration(reconcileWindowPartial(pt, false).original, durationPriorPrefix, clipSec)) {
                return;
            }
            const std::string trTrim = trimAscii(pt.translation);
            const bool samePrefix = !trTrim.empty() && trTrim.front() == '[' && trTrim.size() <= 6u &&
                                    std::strncmp("[same]", toLowerAscii(trTrim).c_str(), trTrim.size()) == 0;
            if (isSameLanguageCaptionSentinel(pt.translation) || samePrefix) {
                pt.translation.clear();
            } else if (displayMode != CaptionDisplayMode::OriginalOnly && !pt.original.empty() && !pt.translation.empty()) {
                if (isUntranslatedCaptionEcho(pt.original, pt.translation, cfg.targetLanguage) ||
                    (captionTextAlreadyPureTargetLang(pt.original, cfg.targetLanguage) &&
                     normalizeCaptionCompareKey(pt.original) == normalizeCaptionCompareKey(pt.translation))) {
                    pt.translation.clear();
                }
            }
            cbs.onStreamingUpdate(reconcileWindowPartial(std::move(pt), false));
        });

        const uint64_t elapsedMs = platform::monotonicMs() - tStartMs;
        if (!resp.ok) {
            outcome.errorMessage = resp.error.empty() ? "Live Caption audio stream failed" : resp.error;
            if (!(cancelFlag && cancelFlag->load(std::memory_order_acquire))) {
                logWarn("LiveCaption [" + route.providerBadge + " " + route.primaryModel + "] clip=" + clipDur +
                        " failed in " + std::to_string(elapsedMs) + "ms: " + outcome.errorMessage);
            }
            return outcome;
        }

        ParsedCaptionTurn finalPt = parseCaptionProtocolText(acc.empty() ? resp.assistantText : acc, displayMode);
        if (isSameLanguageCaptionSentinel(finalPt.translation)) {
            finalPt.translation.clear();
            finalPt.explicitSameLanguage = true;
        } else if (displayMode != CaptionDisplayMode::OriginalOnly && !finalPt.original.empty() && !finalPt.translation.empty()) {
            if (isUntranslatedCaptionEcho(finalPt.original, finalPt.translation, cfg.targetLanguage)) {
                finalPt.translation.clear();
                finalPt.explicitSameLanguage = false;
            } else if (captionTextAlreadyPureTargetLang(finalPt.original, cfg.targetLanguage) &&
                       normalizeCaptionCompareKey(finalPt.original) == normalizeCaptionCompareKey(finalPt.translation)) {
                finalPt.translation.clear();
                finalPt.explicitSameLanguage = true;
            }
        }
        if (!finalPt.explicitlyEmpty && !finalPt.original.empty()) {
            const std::string checkOrig = reconcileWindowPartial(finalPt, true).original;
            if (!isPlausibleSpeechForAudioDuration(checkOrig, durationPriorPrefix, clipSec)) {
                logInfo("LiveCaption [" + route.providerBadge + "] suppressed implausible speech burst on " + clipDur + " clip");
                finalPt = ParsedCaptionTurn{};
                finalPt.explicitlyEmpty = true;
            }
        }
        if (extendingActive && !finalPt.explicitlyEmpty) finalPt = reconcileWindowPartial(std::move(finalPt), true);

        outcome.ok = true;
        outcome.finalTurn = std::move(finalPt);
        logInfo("LiveCaption [" + route.providerBadge + " " + route.primaryModel + "] clip=" + clipDur +
                (extendingActive ? " (extend)" : " (new)") +
                " latency=" + std::to_string(elapsedMs) + "ms" +
                (outcome.finalTurn.explicitlyEmpty ? " [SILENCE]" : "") +
                (resp.usageSummary.empty() ? "" : (" (" + resp.usageSummary + ")")));
        return outcome;
    }

    // Path 2: OpenAI-compatible or Bailian REST Transcription Fallback (Stage-2 translation runs asynchronously in CaptionTranslationPool)
    std::string rawSlice;
    const std::string mergedAsrPrompt = mergeAsrPromptHints(asrContextHint, asrContinuationPrompt, 240);
    if (route.kind == CaptionRouteKind::TwoStageOpenAiCloud ||
        route.kind == CaptionRouteKind::RealtimeOpenAi ||
        route.kind == CaptionRouteKind::RealtimeBailian) {
        const std::string transEp = !route.externalSpeechEndpoint.empty()
            ? route.externalSpeechEndpoint : route.primaryEndpoint;
        const std::string transKey = !route.externalSpeechApiKey.empty()
            ? route.externalSpeechApiKey : route.primaryApiKey;
        const bool isBailian = (detectCloudConnector(transEp) == CloudConnectorKind::Bailian);
        std::string transMd = trimAscii(route.externalSpeechModel);
        if (transMd.empty() && !trimAscii(cfg.ai.externalAsrModel).empty()) {
            transMd = trimAscii(cfg.ai.externalAsrModel);
        }
        if (transMd.empty()) {
            transMd = isExplicitAsrTranscribeModelName(route.primaryModel)
                ? trimAscii(route.primaryModel)
                : std::string(isBailian ? "qwen-audio-3.1-asr-flash" : "gpt-4o-mini-transcribe");
        }
        EncodedAudioChunk enc;
        if (isBailian) {
            encodePcm16MonoToWav(audioChunk.pcm16Mono.data(), audioChunk.pcm16Mono.size(),
                                 audioChunk.sampleRate, enc.bytes);
            enc.mimeType = "audio/wav";
            enc.formatTag = "wav";
            enc.fileExt = "wav";

            if (isBailianSyncFlashAsrModel(transMd)) {
                if (!executeBailianSyncFlashAsr(transEp, transMd, transKey, enc.bytes, mergedAsrPrompt,
                                                timeoutMs, cancelFlag, rawSlice, outcome.errorMessage)) {
                    return outcome;
                }
            } else {
                ChatCallRequest req;
                req.endpoint = transEp;
                req.model = transMd;
                req.apiKey = transKey;
                req.systemPrompt = mergedAsrPrompt;
                req.includeEmptySystemPrompt = mergedAsrPrompt.empty();
                req.audioBytes = &enc.bytes;
                req.audioMimeType = "audio/wav";
                req.audioFormatTag = "wav";
                req.maxTokens = 256;
                req.timeoutMs = timeoutMs;
                req.cancelFlag = cancelFlag;
                req.schema = AiJsonSchemaKind::None;
                req.allowHedge = false;
                ChatCallResponse r = executeChatCompletion(req);
                if (!r.ok) {
                    if (r.error.find("Empty content") != std::string::npos) {
                        outcome.ok = true;
                        outcome.finalTurn.explicitlyEmpty = true;
                        return outcome;
                    }
                    outcome.errorMessage = r.error;
                    return outcome;
                }
                rawSlice = sanitizeCaptionTranscript(r.assistantText);
            }
        } else {
            encodeCaptionAudioForCloud(audioChunk.pcm16Mono.data(), audioChunk.pcm16Mono.size(),
                                       audioChunk.sampleRate, /*allowAac=*/false, enc);
            if (!executeAudioTranscriptionsMultipart(
                    transEp, transMd, transKey,
                    enc, mergedAsrPrompt, timeoutMs, cancelFlag, rawSlice, outcome.errorMessage)) {
                return outcome;
            }
        }
    } else {
        outcome.errorMessage = "Unsupported fallback caption route";
        return outcome;
    }

    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return outcome;
    if (rawSlice.empty() || !isPlausibleSpeechForAudioDuration(rawSlice, {}, clipSec)) {
        outcome.ok = true;
        outcome.finalTurn.explicitlyEmpty = true;
        return outcome;
    }

    std::string combinedOriginal = extendingActive
        ? joinOverlapDedupedTranscript(activeSentenceDraft, rawSlice)
        : std::move(rawSlice);
    if (cbs.onOriginalDraft) cbs.onOriginalDraft(combinedOriginal);

    outcome.ok = true;
    outcome.finalTurn.original = std::move(combinedOriginal);
    outcome.finalTurn.sawStructuredTag = true;
    return outcome;
}

} // namespace hoverdict
