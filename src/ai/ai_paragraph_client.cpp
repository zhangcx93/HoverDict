#include "ai/ai_client.h"
#include "ai/ai_internal.h"
#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"
#include "ocr/sentence_extractor.h"

#include <algorithm>
#include <chrono>

namespace hoverdict {

namespace {

using namespace ai_detail;

struct ResolvedAiEndpoints {
    AiProvider provider = AiProvider::Off;
    bool isCloud = false;
    bool isExternal = false;
    bool isSplit = false;
    bool useVision = false;
    std::string primaryEp;
    std::string primaryModel;
    std::string primaryKey;
    std::string transEp;
    std::string transModel;
    std::string transKey;
    std::string sourceTag;

    bool hasSplitTranslator() const { return isSplit && !transEp.empty() && !transModel.empty(); }
    bool isDedicatedMtTranslate(const AppConfig& cfg, const std::string& md) const {
        return (!isExternal && cfg.ai.translateIsDedicatedMt) || isDedicatedMtModelName(md);
    }
    bool resolveEffectiveVision(bool hasImage, const std::atomic<bool>* cancelFlag) const {
        if (!useVision || !hasImage) return false;
        if (isExternal) {
            probeOllamaModelCapabilities(primaryEp, primaryModel, primaryKey, cancelFlag);
            return endpointModelSupportsVision(primaryEp, primaryModel);
        }
        return true;
    }
};

ResolvedAiEndpoints resolveAiEndpoints(const AppConfig& cfg) {
    ResolvedAiEndpoints r;
    r.provider = cfg.ai.effectiveProvider();
    r.isCloud = (r.provider == AiProvider::CloudApi);
    r.isExternal = (r.provider == AiProvider::ExternalLocal);
    r.isSplit = cfg.ai.effectiveIsSplit();
    r.primaryEp = cfg.ai.effectivePrimaryEndpoint();
    r.primaryModel = cfg.ai.effectivePrimaryModel();
    r.primaryKey = cfg.ai.effectivePrimaryApiKey();
    r.transEp = cfg.ai.effectiveTranslateEndpoint();
    r.transModel = cfg.ai.effectiveTranslateModel();
    r.transKey = cfg.ai.effectiveTranslateApiKey();
    r.useVision = cfg.ai.effectiveVisionEnabled() && endpointModelSupportsVision(r.primaryEp, r.primaryModel);
    r.sourceTag = r.isCloud
        ? std::string(cloudConnectorDisplayTag(detectCloudConnector(r.primaryEp)))
        : (r.isExternal ? inferExternalServerLabel(r.primaryEp) : "Built-in");
    return r;
}

std::string formatProviderLabel(const std::string& full, const std::string& fallback) {
    return (full.size() > 28) ? fallback : full;
}

double elapsedMsSince(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

} // namespace

AiExplainResult AiClient::explainOrTranslateText(const AppConfig& cfg,
                                                 const std::string& inputText,
                                                 const std::atomic<bool>* cancelFlag,
                                                 const DictEntry* initialDict) {
    auto t0 = std::chrono::steady_clock::now();
    AiExplainResult res;

    std::string trimmed = trimAscii(inputText);
    if (trimmed.empty()) return res;

    const auto ep = resolveAiEndpoints(cfg);
    if (ep.provider == AiProvider::Off) {
        res.errorMessage = "AI mode is turned off in Settings";
        return res;
    }

    const std::string targetLang = cfg.targetLanguage.empty() ? "Simplified Chinese" : cfg.targetLanguage;
    const std::string altLang = pickAlternateTargetForSameLangInput(cfg, targetLang);
    const std::string effectiveDest = inputProbablyMatchesTargetLang(trimmed, targetLang) ? altLang : targetLang;

    const bool looksLikeSentence = inputLooksLikeSentence(trimmed);
    const bool useCloudFastTrans = ep.isCloud && cfg.ai.cloudFastPipeline && looksLikeSentence && !ep.transModel.empty();
    std::string endpoint = (ep.isSplit && !ep.transEp.empty()) ? ep.transEp : ep.primaryEp;
    std::string model    = ((ep.isSplit || useCloudFastTrans) && !ep.transModel.empty()) ? ep.transModel : ep.primaryModel;
    std::string apiKey   = ep.isSplit ? ep.transKey : ep.primaryKey;
    if (endpoint.empty() || model.empty()) {
        res.errorMessage = "AI endpoint/model not configured";
        return res;
    }
    bool useDedicatedMt = !ep.isCloud && ep.isSplit && ep.isDedicatedMtTranslate(cfg, model);
    if (!looksLikeSentence && useDedicatedMt && !ep.primaryEp.empty() && !ep.primaryModel.empty()) {
        endpoint = ep.primaryEp;
        model = ep.primaryModel;
        apiKey = ep.primaryKey;
        useDedicatedMt = false;
    }

    if (looksLikeSentence && useDedicatedMt) {
        std::string mtPrompt =
            "Translate the following text into " + effectiveDest +
            ". Preserve inline math symbols or code identifiers naturally. Note that you should ONLY output the translated result without any additional explanation:\n\n" +
            trimmed;
        ChatCallResponse mtRes = executeChatCompletion({
            endpoint, model, apiKey, "", mtPrompt, nullptr, 1536,
            cfg.ai.timeoutMs, cancelFlag, AiJsonSchemaKind::None, nullptr
        });
        if (mtRes.ok) {
            res.ok = true;
            res.sentence.text = trimmed;
            res.translation.text = stripThinkBlocks(mtRes.assistantText);
            res.providerLabel = formatProviderLabel(ep.sourceTag + " MT \xC2\xB7 " + model, ep.sourceTag + " MT");
        } else {
            res.errorMessage = std::move(mtRes.error);
        }
    } else {
        std::string sysPrompt, userPrompt;
        buildTextLookupPrompts(ep.isCloud, looksLikeSentence, targetLang, altLang, effectiveDest,
                               trimmed, initialDict, sysPrompt, userPrompt);

        const AiJsonSchemaKind textSchema = looksLikeSentence
            ? AiJsonSchemaKind::SentenceTranslate : AiJsonSchemaKind::WordExplain;
        ChatCallResponse textRes = executeChatCompletion({
            endpoint, model, apiKey, sysPrompt, userPrompt, nullptr,
            ep.isCloud ? 4096 : 1536, cfg.ai.timeoutMs, cancelFlag, textSchema, nullptr
        });
        if (textRes.ok) {
            OcrHit synthetic;
            synthetic.word = looksLikeSentence ? "" : trimmed;
            synthetic.sentence = looksLikeSentence ? trimmed : "";
            const std::string fallbackTag = ep.sourceTag;
            auto st = parseAiExplainJsonDetailed(textRes.assistantText, synthetic, res);
            if (st == LlmJsonParseStatus::Ok || st == LlmJsonParseStatus::OkSalvaged) {
                if (looksLikeSentence) {
                    res.sentence.text = trimmed;
                    res.sentence.highlights.clear();
                    res.translation.highlights.clear();
                    res.typoOf.clear();
                } else if (initialDict && initialDict->found) {
                    res.typoOf.clear();
                }
                res.providerLabel = formatProviderLabel(ep.sourceTag + " \xC2\xB7 " + model, fallbackTag);
            } else {
                std::string plain = trimAscii(stripThinkBlocks(textRes.assistantText));
                if (textRes.truncated && !plain.empty() && plain.front() == '{') {
                    res.ok = false;
                    res.errorMessage = "Model response truncated before JSON completed";
                } else {
                    res.ok = true;
                    res.sentence.text = trimmed;
                    res.translation.text = std::move(plain);
                    res.providerLabel = fallbackTag;
                }
            }
        } else {
            res.errorMessage = std::move(textRes.error);
        }
    }

    res.elapsedMs = elapsedMsSince(t0);
    return res;
}

bool AiClient::alignSentencePair(const AppConfig& cfg,
                                 const HighlightedText& sentence,
                                 const HighlightedText& translation,
                                 const std::function<DictEntry(const std::string&)>& dictLookup,
                                 std::vector<WordAlignment>& outAlignments,
                                 const std::atomic<bool>* cancelFlag,
                                 const std::vector<WordAlignment>* precomputedDictAlignments) {
    outAlignments.clear();
    if (sentence.text.empty() || translation.text.empty()) return false;
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return false;

    const auto ep = resolveAiEndpoints(cfg);
    if (ep.provider == AiProvider::Off) return false;

    std::string endpoint = ep.primaryEp, model = ep.primaryModel, apiKey = ep.primaryKey;
    if (ep.hasSplitTranslator() && !ep.isDedicatedMtTranslate(cfg, ep.transModel)) {
        endpoint = ep.transEp; model = ep.transModel; apiKey = ep.transKey;
    } else if (ep.isCloud && cfg.ai.cloudFastPipeline && !ep.transModel.empty() &&
               (!isSlowerCloudReasoningModel(ep.transModel) || isSlowerCloudReasoningModel(ep.primaryModel))) {
        model = ep.transModel;
    }
    if (endpoint.empty() || model.empty()) return false;

    std::string userMsg = "S: " + sentence.text + "\nT: " + translation.text;
    auto t0 = std::chrono::steady_clock::now();
    const int alignTimeout = std::min(std::max(cfg.ai.timeoutMs, 10000), 20000);
    ChatCallResponse alignRes = executeChatCompletion({
        endpoint, model, apiKey, getAlignSystemPrompt(), userMsg, nullptr, ep.isCloud ? 2048 : 1024,
        alignTimeout, cancelFlag, AiJsonSchemaKind::WordAlign, nullptr
    });
    if (!alignRes.ok || (cancelFlag && cancelFlag->load(std::memory_order_acquire))) return false;

    JsonValue root;
    if (!parseLlmJsonObject(alignRes.assistantText, root) || !root.isObject()) return false;
    const JsonValue* arrVal = (root.has("a") && root.get("a").isArray()) ? &root.get("a")
        : ((root.has("alignments") && root.get("alignments").isArray()) ? &root.get("alignments") : nullptr);
    if (!arrVal) return false;

    auto rawPairs = parseRawAlignmentPairs(*arrVal);
    // Contextual LLM pairs are primary (preserving full compounds & repeated words); offline dict fills unclaimed gaps.
    std::vector<WordAlignment> llmResolved = resolveWordAlignments(sentence, translation, rawPairs);
    const ScriptCounts alignSc = countScriptsUtf8(sentence.text);
    const bool allowDictGapFill = (alignSc.kana == 0 && alignSc.hangul == 0);
    if (allowDictGapFill && precomputedDictAlignments && !precomputedDictAlignments->empty()) {
        outAlignments = mergeAlignmentLists(sentence.text, translation.text, std::move(llmResolved), *precomputedDictAlignments);
    } else if (allowDictGapFill && dictLookup) {
        std::vector<WordAlignment> dictGap = resolveWordAlignments(sentence, translation, {});
        augmentWordAlignmentsWithDict(sentence, translation, dictLookup, dictGap);
        outAlignments = mergeAlignmentLists(sentence.text, translation.text, std::move(llmResolved), dictGap);
    } else {
        outAlignments = std::move(llmResolved);
    }
    logInfo("AI alignment refined in " + std::to_string(static_cast<int>(elapsedMsSince(t0))) +
            "ms (" + model + ", align=" + std::to_string(outAlignments.size()) + "/" + std::to_string(rawPairs.size()) +
            (alignRes.usageSummary.empty() ? "" : (", " + alignRes.usageSummary)) + ")");
    return !outAlignments.empty();
}

std::string AiClient::describeParagraphProvider(const AppConfig& cfg, bool useSplitTranslator) {
    const auto ep = resolveAiEndpoints(cfg);
    if (ep.provider == AiProvider::Off) return "Offline";
    if (useSplitTranslator && ep.isSplit && !ep.transModel.empty()) {
        return formatProviderLabel(ep.sourceTag + " \xC2\xB7 " + ep.transModel, ep.sourceTag + " Split");
    }
    if (ep.isCloud && cfg.ai.cloudFastPipeline && !ep.transModel.empty() &&
        (useSplitTranslator || endpointModelSupportsVision(ep.transEp, ep.transModel))) {
        return formatProviderLabel(ep.sourceTag + " \xC2\xB7 " + ep.transModel, ep.sourceTag);
    }
    if (ep.primaryModel.empty()) return ep.sourceTag;
    return formatProviderLabel(ep.sourceTag + " \xC2\xB7 " + ep.primaryModel, ep.sourceTag);
}

AiClient::ParagraphTranslateResult AiClient::translateParagraphStream(
    const AppConfig& cfg,
    const std::vector<uint8_t>& regionJpeg,
    const std::string& ocrTextFallback,
    const ScreenContext* screenCtx,
    TextStreamCallback onDelta,
    const std::atomic<bool>* cancelFlag,
    bool highDetailImage) {
    auto t0 = std::chrono::steady_clock::now();
    ParagraphTranslateResult res;

    const auto ep = resolveAiEndpoints(cfg);
    if (ep.provider == AiProvider::Off) {
        res.errorMessage = "AI mode is turned off in Settings";
        return res;
    }

    const std::string targetLang = cfg.targetLanguage.empty() ? "Simplified Chinese" : cfg.targetLanguage;
    const std::string altLang = pickAlternateTargetForSameLangInput(cfg, targetLang);
    const std::string trimmedOcr = trimAscii(ocrTextFallback);
    const bool hasCleanOcr = !trimmedOcr.empty() && !looksLikeGarbledOcrText(trimmedOcr);
    const bool canUseVision = ep.resolveEffectiveVision(!regionJpeg.empty(), cancelFlag);

    // Route priority: split translator + clean OCR -> VLM cropped region -> text-only OCR fallback.
    const bool useSplitTextRoute = (ep.hasSplitTranslator() && hasCleanOcr);
    bool useVisionRoute = (!useSplitTextRoute && canUseVision);
    const bool useCloudTransModel = ep.isCloud && cfg.ai.cloudFastPipeline && !ep.transModel.empty() &&
                                    (!useVisionRoute || endpointModelSupportsVision(ep.transEp, ep.transModel));

    const std::string& endpoint = (useSplitTextRoute || useCloudTransModel) ? ep.transEp    : ep.primaryEp;
    const std::string& model    = (useSplitTextRoute || useCloudTransModel) ? ep.transModel : ep.primaryModel;
    const std::string& apiKey   = (useSplitTextRoute || useCloudTransModel) ? ep.transKey   : ep.primaryKey;
    if (endpoint.empty() || model.empty()) {
        res.errorMessage = "AI endpoint/model not configured";
        return res;
    }

    res.providerLabel = describeParagraphProvider(cfg, useSplitTextRoute);
    const std::string ctxMeta = formatScreenContextForPrompt(screenCtx, {});

    const int paraBudgetMs = std::max(cfg.ai.timeoutMs, 25000);
    auto buildParagraphReq = [&](bool asVision, int reqTimeoutMs) -> ChatCallRequest {
        ChatCallRequest req;
        req.endpoint = endpoint;
        req.model = model;
        req.apiKey = apiKey;
        req.maxTokens = ep.isCloud ? 4096 : 2048;
        req.timeoutMs = reqTimeoutMs;
        req.cancelFlag = cancelFlag;
        req.schema = AiJsonSchemaKind::None;
        if (asVision) {
            req.jpegImage = &regionJpeg;
            req.imageDetail = highDetailImage ? "high" : nullptr;
        }
        const bool useDedicatedMt = !ep.isCloud && useSplitTextRoute && ep.isDedicatedMtTranslate(cfg, model);
        buildParagraphPrompts(asVision, useDedicatedMt, cfg, targetLang, altLang, trimmedOcr, ctxMeta,
                              req.systemPrompt, req.userText);
        return req;
    };

    if (!useVisionRoute && trimmedOcr.empty()) {
        res.ok = true;
        res.elapsedMs = elapsedMsSince(t0);
        return res;
    }

    ChatCallRequest req = buildParagraphReq(useVisionRoute, paraBudgetMs);
    ChatCallResponse streamRes = executeChatCompletionStream(req, onDelta);

    // If a local/Ollama model rejected the vision image before emitting any text, automatically retry
    // as a text-only stream whenever OCR fallback text is available (or flag visionRejected for caller).
    if (!streamRes.ok && streamRes.visionRejected && useVisionRoute) {
        if (!trimmedOcr.empty() && !(cancelFlag && cancelFlag->load())) {
            logInfo("Paragraph stream model rejected vision input; retrying cleanly with OCR text");
            useVisionRoute = false;
            int remMs = std::max(2000, paraBudgetMs - static_cast<int>(elapsedMsSince(t0)));
            ChatCallRequest textReq = buildParagraphReq(false, remMs);
            streamRes = executeChatCompletionStream(textReq, onDelta);
        } else {
            res.visionRejected = true;
        }
    }

    res.elapsedMs = elapsedMsSince(t0);
    if (!streamRes.ok) {
        res.translation = trimAscii(streamRes.assistantText);
        res.errorMessage = std::move(streamRes.error);
        if (res.errorMessage != "Cancelled") {
            logWarn("AI paragraph stream failed in " + std::to_string(static_cast<int>(res.elapsedMs)) +
                    "ms (" + res.errorMessage + ")");
        }
        return res;
    }

    res.ok = true;
    res.translation = trimAscii(streamRes.assistantText);
    logInfo("AI paragraph stream OK in " + std::to_string(static_cast<int>(res.elapsedMs)) + "ms (" +
            res.providerLabel + (useVisionRoute ? ", vision" : ", text") +
            (streamRes.usageSummary.empty() ? "" : (", " + streamRes.usageSummary)) + ")");
    return res;
}

} // namespace hoverdict
