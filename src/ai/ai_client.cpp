#include "ai/ai_client.h"
#include "ai/ai_internal.h"
#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "common/i18n.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "ocr/sentence_extractor.h"

#include <algorithm>
#include <chrono>
#include <cmath>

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

std::string formatExplainDiagSuffix(const OcrHit& ocrHit,
                                    const AiExplainResult& res,
                                    size_t rawAlignCount) {
    if (!res.hasSentence()) return {};
    std::string out = " | align=" + std::to_string(res.alignments.size());
    if (rawAlignCount > 0) out += "/" + std::to_string(rawAlignCount);
    if (!res.sentence.text.empty()) {
        const bool trimmed = ocrHit.hasSentenceContext && !ocrHit.sentence.empty() &&
                             res.sentence.text != ocrHit.sentence;
        std::string snip = truncateUtf8Bytes(res.sentence.text, 140);
        for (char& ch : snip) if (ch == '\r' || ch == '\n') ch = ' ';
        out += trimmed ? " | sent(cleaned)=\"" : " | sent=\"";
        out += snip + "\"";
    }
    return out;
}

std::string formatUnparseableDiag(const std::string& raw,
                                  const std::string& parseErr,
                                  const std::string& usage,
                                  const std::string& finishReason,
                                  bool truncated) {
    std::string meta = "len=" + std::to_string(raw.size());
    if (!finishReason.empty()) meta += ", finish=" + finishReason;
    else if (truncated) meta += ", truncated=true";
    if (!usage.empty()) meta += ", " + usage;
    if (!parseErr.empty()) meta += ", err=" + parseErr;
    if (raw.size() <= 420) {
        return "[" + meta + "] " + raw;
    }
    std::string head = truncateUtf8Bytes(raw, 200);
    size_t tailStart = (raw.size() > 200) ? (raw.size() - 200) : 0;
    while (tailStart < raw.size() && (static_cast<unsigned char>(raw[tailStart]) & 0xC0) == 0x80) ++tailStart;
    return "[" + meta + "] head=" + head + " ... tail=" + raw.substr(tailStart);
}

struct ExplainJsonCallOutcome {
    LlmJsonParseStatus status = LlmJsonParseStatus::InvalidJson;
    bool visionRejected = false;
    std::string usageSummary;
};

ExplainJsonCallOutcome executeExplainJsonWithRetry(
    ChatCallRequest req,
    int retryMaxTokens,
    const OcrHit& parseHit,
    const std::chrono::steady_clock::time_point& t0,
    int timeoutMs,
    const char* logRole,
    AiExplainResult& outRes,
    size_t& outRawAlignCount,
    const std::function<void(AiExplainResult)>& onPartial = nullptr,
    const std::string& partialProvLabel = {}) {
    ExplainJsonCallOutcome out;
    for (int tryIdx = 0; tryIdx < 2; ++tryIdx) {
        ChatCallResponse cRes;
        if (onPartial && tryIdx == 0) {
            std::string acc;
            bool emittedPartial = false;
            cRes = executeChatCompletionStream(req, [&](const std::string& delta) {
                acc += delta;
                if (!emittedPartial && acc.size() >= 32) {
                    AiExplainResult partial;
                    if (tryExtractPartialStreamingHoverJson(acc, parseHit.word, partial)) {
                        emittedPartial = true;
                        partial.providerLabel = partialProvLabel;
                        partial.elapsedMs = elapsedMsSince(t0);
                        onPartial(std::move(partial));
                    }
                }
            });
        } else {
            cRes = executeChatCompletion(req);
        }
        out.usageSummary = std::move(cRes.usageSummary);
        out.visionRejected = cRes.visionRejected;
        if (!cRes.ok) {
            outRes.errorMessage = std::move(cRes.error);
            return out;
        }
        std::string parseErr;
        out.status = parseAiExplainJsonDetailed(cRes.assistantText, parseHit, outRes, &parseErr, &outRawAlignCount);
        if (out.status == LlmJsonParseStatus::Ok || out.status == LlmJsonParseStatus::OkSalvaged) {
            if (out.status == LlmJsonParseStatus::OkSalvaged) {
                logInfo(std::string("Recovered truncated/partial ") + logRole + " JSON (" +
                        (cRes.finishReason.empty() ? "partial" : ("finish=" + cRes.finishReason)) +
                        (out.usageSummary.empty() ? "" : (", " + out.usageSummary)) + ")");
            }
            return out;
        }
        if (out.status == LlmJsonParseStatus::EmptyResponse) {
            return out;
        }
        if (cRes.truncated && tryIdx == 0 && !(req.cancelFlag && req.cancelFlag->load()) &&
            elapsedMsSince(t0) + 2500.0 < timeoutMs) {
            logInfo(std::string(logRole) + " JSON truncated (" +
                    (cRes.finishReason.empty() ? "length" : cRes.finishReason) +
                    (out.usageSummary.empty() ? "" : (", " + out.usageSummary)) +
                    "); retrying once with larger token limit");
            req.maxTokens = retryMaxTokens;
            req.timeoutMs = std::max(1500, timeoutMs - static_cast<int>(elapsedMsSince(t0)));
            outRes = AiExplainResult{};
            continue;
        }
        logWarn(std::string("Unparseable ") + logRole + " output: " +
                formatUnparseableDiag(cRes.assistantText, parseErr, out.usageSummary,
                                      cRes.finishReason, cRes.truncated));
        outRes.errorMessage = cRes.truncated ? "Model response truncated before JSON completed"
                                             : "Could not parse model JSON output";
        return out;
    }
    return out;
}

} // namespace

bool shouldAttachVisionForCloudLookup(const OcrHit& hit,
                                      bool offlineDictFound,
                                      const ScreenContext& ctx) {
    if (!hit.found || hit.word.empty()) return true;
    if (hit.isProvisionalCjkChar) return true;
    if (!offlineDictFound) return true;
    if (!hit.hasSentenceContext || hit.sentence.empty()) return true;
    if (looksLikeMojibakeToken(hit.word) || looksLikeMojibakeToken(hit.rawToken)) return true;
    if (looksLikeGarbledOcrText(hit.sentence) ||
        (!hit.paragraphContext.empty() && looksLikeGarbledOcrText(hit.paragraphContext)) ||
        hasSuspiciousOcrSentenceBoundary(hit)) return true;
    if (ctx.surfaceKind == "fullscreen" || ctx.surfaceKind == "desktop" || ctx.surfaceKind == "taskbar") {
        return true;
    }
    return false;
}

namespace {

bool configInvolvesCjk(const AppConfig& cfg) {
    if (isChineseTargetLanguage(cfg.targetLanguage)) return true;
    for (const auto& raw : cfg.sourceLanguages) {
        const std::string code = normalizeSourceLanguageCode(raw);
        if (code == "zh" || code == "ja") return true;
    }
    return false;
}

} // namespace

void attachCjkPixelGlyphHint(const CjkGlyphMatcher* matcher,
                             const std::function<DictEntry(const std::string&)>& dictLookup,
                             const AppConfig& cfg,
                             const CapturedImage& img,
                             OcrHit& hit,
                             CjkGlyphMatch& outMatch) {
    outMatch = CjkGlyphMatch{};
    if (!matcher || !matcher->isReady() || !configInvolvesCjk(cfg)) return;

    const bool checkFallback = !hit.found;
    const bool checkProvisionalCjk = hit.found && (hit.isProvisionalCjkChar || isSingleCjkIdeographUtf8(hit.word));
    const bool checkVisualToken = hit.found && !hit.hasSentenceContext &&
        (isCjkDominantUtf8(hit.word) || (dictLookup && !dictLookup(hit.word).found && hit.word.size() <= 6));
    if (!checkFallback && !checkProvisionalCjk && !checkVisualToken) return;

    const RectI* knownBox = (checkProvisionalCjk && !hit.wordRect.empty()) ? &hit.wordRect : nullptr;
    outMatch = matcher->matchAtCursor(img, knownBox);
    if (knownBox && (!outMatch.valid || !outMatch.isStrong)) {
        CjkGlyphMatch cursorMatch = matcher->matchAtCursor(img, nullptr);
        if (cursorMatch.valid && cursorMatch.isStrong) {
            outMatch = std::move(cursorMatch);
        }
    }
    if (!outMatch.valid || !outMatch.isStrong) return;

    DictEntry matchDict = dictLookup ? dictLookup(outMatch.topCharUtf8) : DictEntry{};
    hit.visualGlyphHint = CjkGlyphMatcher::formatVisualHint(outMatch, matchDict.found ? &matchDict : nullptr);

    if (!checkFallback && !hit.word.empty() && outMatch.topCharUtf8 != hit.word) {
        const float ocrScore = isSingleCjkIdeographUtf8(hit.word) ? matcher->scoreCandidate(outMatch, hit.word) : -1.0f;
        if (ocrScore < 0.0f || (outMatch.topScore - ocrScore) >= 0.045f) {
            hit.ocrContradictedByGlyphMatch = true;
            logInfo("CJK pixel-stroke matcher contradicts OCR '" + hit.word + "' -> '" + outMatch.topCharUtf8 +
                    "' (match=" + std::to_string(static_cast<int>(std::lround(outMatch.topScore * 100.0f))) +
                    "%, margin=+" + std::to_string(static_cast<int>(std::lround(outMatch.margin * 100.0f))) + "%)");
        }
    } else {
        logInfo("CJK pixel-stroke match '" + outMatch.topCharUtf8 + "' (score=" +
                std::to_string(static_cast<int>(std::lround(outMatch.topScore * 100.0f))) +
                "%, margin=+" + std::to_string(static_cast<int>(std::lround(outMatch.margin * 100.0f))) + "%)");
    }
}

void refineVlmLookAlikeWithGlyphMatcher(const CjkGlyphMatcher* matcher,
                                        const std::function<DictEntry(const std::string&)>& dictLookup,
                                        const AppConfig& cfg,
                                        const CapturedImage& img,
                                        const OcrHit& baseHit,
                                        const CjkGlyphMatch& cjkMatch,
                                        const std::atomic<bool>* cancelFlag,
                                        AiExplainResult& aiRes) {
    if (!matcher || !dictLookup || !aiRes.ok || !cjkMatch.valid || !cjkMatch.isStrong) return;
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return;
    if (cjkMatch.topScore < 0.80f || cjkMatch.margin < 0.055f) return;

    const std::string cleanAiWord = sanitizeAiWord(aiRes.word);
    if (cleanAiWord.empty() || cleanAiWord.find(cjkMatch.topCharUtf8) != std::string::npos) return;

    // Check single-char CJK output OR 2-4 char CJK compound containing a look-alike of `topCharUtf8`
    const size_t cpCount = countUtf8Codepoints(cleanAiWord);
    if (cpCount == 0 || cpCount > 4) return;

    std::string suspectedChar;
    float worstMatchLookAlikeScore = -1.0f;
    for (size_t pos = 0; pos < cleanAiWord.size(); ) {
        const size_t b0 = pos;
        const uint32_t cp = decodeUtf8Codepoint(cleanAiWord, pos);
        if (!isCjkIdeographCp(cp)) {
            if (cpCount == 1) return;
            continue;
        }
        std::string ch = cleanAiWord.substr(b0, pos - b0);
        const float sc = matcher->scoreCandidate(cjkMatch, ch);
        if (sc >= 0.56f && (cjkMatch.topScore - sc) >= 0.055f && sc > worstMatchLookAlikeScore) {
            worstMatchLookAlikeScore = sc;
            suspectedChar = std::move(ch);
        }
    }
    if (suspectedChar.empty()) return;

    DictEntry matchDict = dictLookup(cjkMatch.topCharUtf8);
    if (!matchDict.found) return;

    const int topPct = std::clamp(static_cast<int>(std::lround(cjkMatch.topScore * 100.0f)), 1, 99);
    const int vlmPct = std::clamp(static_cast<int>(std::lround(worstMatchLookAlikeScore * 100.0f)), 1, 99);
    logInfo("CJK pixel-stroke verifier caught VLM look-alike '" + suspectedChar + "' in '" + cleanAiWord + "' (" +
            std::to_string(vlmPct) + "%) vs '" + cjkMatch.topCharUtf8 + "' (" +
            std::to_string(topPct) + "%); confirming exact character");

    auto replaceSubstrAll = [](std::string text, const std::string& from, const std::string& to) {
        if (from.empty() || from == to) return text;
        size_t p = 0;
        while ((p = text.find(from, p)) != std::string::npos) {
            text.replace(p, from.size(), to);
            p += to.size();
        }
        return text;
    };

    const std::string correctedWord = (cpCount == 1)
        ? cjkMatch.topCharUtf8
        : replaceSubstrAll(cleanAiWord, suspectedChar, cjkMatch.topCharUtf8);
    DictEntry targetDict = dictLookup(correctedWord);
    if (!targetDict.found) targetDict = matchDict;

    OcrHit lockedHit;
    lockedHit.found = true;
    lockedHit.word = correctedWord;
    lockedHit.rawToken = correctedWord;
    lockedHit.isProvisionalCjkChar = false;
    lockedHit.ocrContradictedByGlyphMatch = false;
    lockedHit.nearbyUiTexts = baseHit.nearbyUiTexts;

    if (!aiRes.sentence.text.empty()) {
        std::string fixedSent = replaceSubstrAll(aiRes.sentence.text, suspectedChar, cjkMatch.topCharUtf8);
        if (!isBareSingleWordEcho(fixedSent, lockedHit.word)) {
            lockedHit.sentence = std::move(fixedSent);
            lockedHit.hasSentenceContext = true;
        }
    }

    // Run a fast TEXT-ONLY confirmation pass (empty JPEG!) so the VLM's vision-encoder look-alike
    // frequency bias (e.g. embedding rare '苶' as common '茶') cannot override the pixel-verified character.
    const std::vector<uint8_t> noImage;
    AiExplainResult refined = AiClient::explainAndTranslate(
        cfg, lockedHit, noImage, cancelFlag, &img.context, targetDict.found ? &targetDict : nullptr);
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return;
    if (refined.ok) {
        if (refined.word.empty() || refined.word.find(cjkMatch.topCharUtf8) == std::string::npos) {
            refined.word = correctedWord;
        }
        aiRes = std::move(refined);
    }
}

AiExplainResult AiClient::explainAndTranslate(const AppConfig& cfg,
                                              const OcrHit& ocrHit,
                                              const std::vector<uint8_t>& markedRoiJpeg,
                                              const std::atomic<bool>* cancelFlag,
                                              const ScreenContext* screenCtx,
                                              const DictEntry* initialDict,
                                              bool deferAlignments,
                                              const std::function<void(AiExplainResult)>& onPartialResult) {
    auto t0 = std::chrono::steady_clock::now();
    AiExplainResult res;

    const auto ep = resolveAiEndpoints(cfg);
    if (ep.provider == AiProvider::Off) { res.errorMessage = "AI disabled"; return res; }
    if (ep.primaryEp.empty() || ep.primaryModel.empty()) {
        res.errorMessage = "AI endpoint/model not configured";
        return res;
    }

    const std::string targetLang = cfg.targetLanguage.empty() ? "Simplified Chinese" : cfg.targetLanguage;
    const bool includeInlineAlign = !(ep.isCloud && deferAlignments);
    const std::string hoverExamples = buildPromptExamplesForHover(targetLang, includeInlineAlign);
    const std::string exampleJson = buildPromptExampleJson(targetLang);
    const std::string dictGapRule = buildDictGapPromptRule(targetLang);
    const bool ocrSentGarbled = looksLikeGarbledOcrText(ocrHit.sentence) ||
                                (!ocrHit.paragraphContext.empty() && looksLikeGarbledOcrText(ocrHit.paragraphContext));
    const bool ocrLowConfidence = ocrHit.isProvisionalCjkChar || ocrHit.ocrContradictedByGlyphMatch ||
                                  (initialDict && !initialDict->found) ||
                                  looksLikeMojibakeToken(ocrHit.word) || ocrSentGarbled;
    const DictEntry* promptDict = ocrHit.ocrContradictedByGlyphMatch ? nullptr : initialDict;
    const std::string promptDictWord = ocrHit.ocrContradictedByGlyphMatch ? std::string{} : ocrHit.word;
    const std::string dictGapHint = formatDictGapHintForPrompt(promptDict, promptDictWord, ocrLowConfidence);
    const std::string sourceHintLine = buildSourceHintLine(cfg);
    const std::string screenContextBlock = formatScreenContextForPrompt(screenCtx, ocrHit.nearbyUiTexts);
    // For Vision prompts, avoid echoing the unverified cursor line as ground-truth "Nearby visible UI/screen text"
    // so misread OCR tokens on the hovered line (e.g. "不想闫汽车味") never anchor the VLM against the actual pixels.
    std::vector<std::string> visionNearbyTexts;
    if (!ocrHit.nearbyUiTexts.empty()) {
        const std::string cursorLineLow = toLowerUtf8(trimAscii(ocrHit.sentence));
        visionNearbyTexts.reserve(ocrHit.nearbyUiTexts.size());
        for (const auto& s : ocrHit.nearbyUiTexts) {
            if (!cursorLineLow.empty() && toLowerUtf8(trimAscii(s)) == cursorLineLow) continue;
            visionNearbyTexts.push_back(s);
        }
    }
    const std::string visionScreenContextBlock = formatScreenContextForPrompt(screenCtx, visionNearbyTexts);
    const bool ocrHasSafeSentence =
        ocrHit.hasSentenceContext && !ocrHit.sentence.empty() && !ocrSentGarbled;
    const double ocrRelPos = computeOcrWordRelPos(ocrHit);
    const std::vector<uint8_t>* imgPtr =
        ep.resolveEffectiveVision(!markedRoiJpeg.empty(), cancelFlag) ? &markedRoiJpeg : nullptr;

    const int totalBudgetMs = std::max(2000, cfg.ai.timeoutMs);
    auto remainingBudgetMs = [&]() {
        return std::max(1500, totalBudgetMs - static_cast<int>(elapsedMsSince(t0)));
    };
    size_t rawAlignCount = 0;
    std::string usageSummary;
    bool usedVision = (imgPtr != nullptr);

    if (ep.hasSplitTranslator()) {
        // ---- TWO-STAGE LOCAL PIPELINE ----
        OcrHit refined = ocrHit;
        if (!ocrHasSafeSentence) refined.sentence.clear();
        std::string stage1ContextMeaning, stage1Phonetic, stage1Lemma, stage1DictDef, stage1TypoOf, stage1Err;
        bool stage1InSentence = ocrHasSafeSentence;
        bool stage1Succeeded = false;

        if (imgPtr) {
            const std::string visionSys = buildVisionStage1SystemPrompt(targetLang, sourceHintLine, dictGapRule);
            const std::string visionUser = buildVisionUserPrompt(
                "Inspect the bottom-right red-framed close-up and bottom-left magnified strip FIRST for exact characters, AND use the top panel for full UI/game/chat/video/document context. Return the exact hovered word, its pronunciation & any missing dictionary fields, a scene-accurate " + targetLang + " contextual meaning, and (only if inside a real sentence) the cleaned complete sentence.",
                visionScreenContextBlock, ocrHit, ocrHasSafeSentence, dictGapHint);

            ChatCallResponse s1Res = executeChatCompletion({
                ep.primaryEp, ep.primaryModel, ep.primaryKey, visionSys, visionUser,
                imgPtr, ep.isCloud ? 2048 : 1024, cfg.ai.timeoutMs, cancelFlag,
                AiJsonSchemaKind::VisionStage1, nullptr
            });
            if (s1Res.ok) {
                JsonValue vo;
                std::string vParseErr;
                if (parseLlmJsonObject(s1Res.assistantText, vo, &vParseErr) && vo.isObject()) {
                    stage1Succeeded = true;
                    bool hasW = vo.has("word") && vo.get("word").isString();
                    std::string rawW = hasW ? vo.get("word").asString() : "";
                    std::string w = sanitizeAiWord(rawW);
                    std::string s = vo.get("sentence").isString() ? trimAscii(vo.get("sentence").asString()) : "";
                    stage1ContextMeaning = trimAscii(vo.get("context_meaning").asString());
                    if (!w.empty()) refined.word = w;
                    else if (hasW && trimAscii(rawW).empty() && ocrHit.word.empty()) refined.word.clear();
                    if (vo.get("typo_of").isString()) {
                        stage1TypoOf = sanitizeAiWord(vo.get("typo_of").asString());
                    }

                    if (vo.get("phonetic").isString()) {
                        stage1Phonetic = normalizePhoneticForWord(refined.word, vo.get("phonetic").asString());
                    }
                    if (vo.get("lemma").isString()) {
                        stage1Lemma = sanitizeAiWord(vo.get("lemma").asString());
                        if (!stage1Lemma.empty() && !refined.word.empty()) {
                            const bool trMode = hasTurkishSpecificChars(refined.word) || hasTurkishSpecificChars(stage1Lemma);
                            if (toLowerUtf8(stage1Lemma, trMode) == toLowerUtf8(refined.word, trMode)) stage1Lemma.clear();
                        }
                    }
                    if (vo.get("dict_def").isString()) {
                        stage1DictDef = sanitizeAiDictDef(vo.get("dict_def").asString());
                    }

                    bool hasInSent = vo.has("in_sentence") && vo.get("in_sentence").isBool();
                    std::string plainS = trimAscii(parseHighlightMarkers(s).text);
                    bool modelInSent = hasInSent ? vo.get("in_sentence").asBool(true) : !plainS.empty();
                    if (!modelInSent || plainS.empty() || isBareSingleWordEcho(plainS, refined.word)) {
                        stage1InSentence = false;
                        refined.sentence.clear();
                    } else {
                        stage1InSentence = true;
                        refined.sentence = s;
                    }
                } else {
                    logWarn("Unparseable stage-1 vision output: " +
                            formatUnparseableDiag(s1Res.assistantText, vParseErr, s1Res.usageSummary,
                                                  s1Res.finishReason, s1Res.truncated));
                }
            } else {
                stage1Err = std::move(s1Res.error);
                if (s1Res.visionRejected) logInfo("Split stage-1 model rejected vision input; continuing with OCR text");
            }
        }
        if (cancelFlag && cancelFlag->load()) return res;

        if (refined.word.empty() && refined.sentence.empty() && stage1ContextMeaning.empty()) {
            res.errorMessage = !stage1Err.empty() ? stage1Err : "No readable word at cursor";
            res.elapsedMs = elapsedMsSince(t0);
            return res;
        }

        const std::string plainRefinedSentence = trimAscii(parseHighlightMarkers(refined.sentence).text);
        const bool hasRealSentence = stage1InSentence && !plainRefinedSentence.empty() &&
                                     (stage1Succeeded ? !isBareSingleWordEcho(plainRefinedSentence, refined.word)
                                                      : textLooksLikeSentenceContext(plainRefinedSentence, refined.word, false));
        if (!hasRealSentence && stage1Succeeded && !stage1ContextMeaning.empty()) {
            res.ok = true;
            res.word = refined.word;
            res.typoOf = (initialDict && initialDict->found) ? std::string{} : stage1TypoOf;
            res.phonetic = stage1Phonetic;
            res.lemma = stage1Lemma;
            res.dictDef = stage1DictDef;
            res.contextMeaning = stage1ContextMeaning;
            res.providerLabel = formatProviderLabel(ep.sourceTag + " · " + ep.primaryModel,
                                                    imgPtr ? (ep.sourceTag + " VLM") : ep.sourceTag);
            res.elapsedMs = elapsedMsSince(t0);
            return res;
        }

        const bool useDedicatedMt = ep.isDedicatedMtTranslate(cfg, ep.transModel);
        const std::string splitLabel = formatProviderLabel(ep.sourceTag + " Split · " + ep.transModel, ep.sourceTag + " Split");
        auto fillStage1Gaps = [&]() {
            if (res.typoOf.empty() && !stage1TypoOf.empty()) res.typoOf = stage1TypoOf;
            if (res.contextMeaning.empty() && !stage1ContextMeaning.empty()) res.contextMeaning = stage1ContextMeaning;
            if (res.phonetic.empty() && !stage1Phonetic.empty()) res.phonetic = stage1Phonetic;
            if (res.lemma.empty() && !stage1Lemma.empty()) res.lemma = stage1Lemma;
            if (res.dictDef.empty() && !stage1DictDef.empty()) res.dictDef = stage1DictDef;
        };

        if (!hasRealSentence) {
            const std::string& callEp  = useDedicatedMt ? ep.primaryEp    : ep.transEp;
            const std::string& callMd  = useDedicatedMt ? ep.primaryModel : ep.transModel;
            const std::string& callKey = useDedicatedMt ? ep.primaryKey   : ep.transKey;
            const std::string ctxOnlySys = buildStandaloneContextSystemPrompt(targetLang, dictGapRule, hoverExamples);
            std::string ctxOnlyUser = "Target word: " + refined.word + "\nContext type: Standalone UI label / menu / icon (not in a sentence).\n" + dictGapHint;
            if (!screenContextBlock.empty()) ctxOnlyUser += "\n" + screenContextBlock;

            ChatCallResponse tRes = executeChatCompletion({
                callEp, callMd, callKey, ctxOnlySys, ctxOnlyUser, nullptr, 1024,
                remainingBudgetMs(), cancelFlag, AiJsonSchemaKind::HoverExplain, nullptr
            });
            if (tRes.ok) {
                std::string parseErr;
                auto st = parseAiExplainJsonDetailed(tRes.assistantText, refined, res, &parseErr, &rawAlignCount);
                if (st == LlmJsonParseStatus::Ok || st == LlmJsonParseStatus::OkSalvaged) {
                    fillStage1Gaps();
                    res.providerLabel = useDedicatedMt
                        ? formatProviderLabel(ep.sourceTag + " · " + callMd, ep.sourceTag) : splitLabel;
                } else if (st == LlmJsonParseStatus::EmptyResponse) {
                    res.errorMessage = "No readable word at cursor";
                } else {
                    logWarn("Unparseable context output: " +
                            formatUnparseableDiag(tRes.assistantText, parseErr, tRes.usageSummary,
                                                  tRes.finishReason, tRes.truncated));
                    res.errorMessage = tRes.truncated ? "Model response truncated before JSON completed"
                                                      : "Could not parse context JSON";
                }
            } else {
                res.errorMessage = std::move(tRes.error);
            }
        } else if (useDedicatedMt) {
            const std::string& hlSentWord = !stage1TypoOf.empty() ? stage1TypoOf : refined.word;
            if (stage1Succeeded && !stage1ContextMeaning.empty() &&
                sentenceMatchesTargetLanguage(plainRefinedSentence, targetLang)) {
                res.ok = true;
                res.word = refined.word;
                fillStage1Gaps();
                res.sentence = (refined.sentence.find("[[") != std::string::npos)
                    ? parseHighlightMarkers(refined.sentence)
                    : highlightWordInSentence(plainRefinedSentence, hlSentWord, ocrRelPos);
                if (res.sentence.highlights.empty()) {
                    res.sentence = highlightWordInSentence(plainRefinedSentence, hlSentWord, ocrRelPos);
                }
                res.providerLabel = formatProviderLabel(ep.sourceTag + " · " + ep.primaryModel,
                                                        imgPtr ? (ep.sourceTag + " VLM") : ep.sourceTag);
            } else {
                const std::string markedSrc = (refined.sentence.find("[[") != std::string::npos)
                    ? refined.sentence : wrapWordWithBrackets(plainRefinedSentence, hlSentWord, ocrRelPos);
                ChatCallResponse mtRes = executeChatCompletion({
                    ep.transEp, ep.transModel, ep.transKey, "",
                    buildDedicatedMtSentencePrompt(targetLang, markedSrc), nullptr, 1536,
                    remainingBudgetMs(), cancelFlag, AiJsonSchemaKind::None, nullptr
                });
                if (mtRes.ok) {
                    std::string cleanTrans = stripThinkBlocks(mtRes.assistantText);
                    if (cleanTrans.size() >= 2 && cleanTrans.front() == '"' && cleanTrans.back() == '"') {
                        cleanTrans = trimAscii(cleanTrans.substr(1, cleanTrans.size() - 2));
                    }
                    if (!cleanTrans.empty()) {
                        res.ok = true;
                        res.word = refined.word;
                        fillStage1Gaps();
                        res.sentence = (refined.sentence.find("[[") != std::string::npos)
                            ? parseHighlightMarkers(refined.sentence)
                            : highlightWordInSentence(plainRefinedSentence, hlSentWord, ocrRelPos);
                        if (res.sentence.highlights.empty()) {
                            res.sentence = highlightWordInSentence(plainRefinedSentence, hlSentWord, ocrRelPos);
                        }
                        res.translation = parseHighlightMarkers(cleanTrans);
                        const double srcRelPos = computeHighlightRelPos(res.sentence, ocrRelPos);
                        reconcileTranslationHighlight(res.translation, "", stage1ContextMeaning, refined.word, srcRelPos);
                        res.alignments = resolveWordAlignments(res.sentence, res.translation, {});
                        res.providerLabel = splitLabel;
                    } else {
                        res.errorMessage = "Empty translation from dedicated MT model";
                    }
                } else {
                    res.errorMessage = std::move(mtRes.error);
                }
            }
        } else {
            const bool usingRawOcrDraft = !stage1Succeeded && !ocrHit.sentenceLines.empty() &&
                                          refined.sentence == ocrHit.sentence;
            const std::string draftInput = usingRawOcrDraft ? ocrHit.sentenceLines : plainRefinedSentence;
            const std::string markedSrc = (refined.sentence.find("[[") != std::string::npos)
                ? refined.sentence : wrapWordWithBrackets(draftInput, refined.word, ocrRelPos);
            const std::string transSys = buildSplitTranslatorSystemPrompt(targetLang, dictGapRule, exampleJson);
            std::string transUser = "Target word: " + refined.word +
                "\nOCR excerpt (trim any attached non-sentence headings, metadata, UI chrome, or unrelated lines to isolate ONLY the true sentence):\n" +
                markedSrc + "\n" + dictGapHint;
            if (!screenContextBlock.empty()) transUser += "\n" + screenContextBlock;

            refined.sentence = plainRefinedSentence;
            const int transRemMs = remainingBudgetMs();
            auto outcome = executeExplainJsonWithRetry(
                { ep.transEp, ep.transModel, ep.transKey, transSys, transUser, nullptr,
                  ep.isCloud ? 4096 : 2048, transRemMs, cancelFlag, AiJsonSchemaKind::WordExplain, nullptr },
                ep.isCloud ? 8192 : 3072, refined, t0, transRemMs, "translator", res, rawAlignCount);
            if (outcome.status == LlmJsonParseStatus::Ok || outcome.status == LlmJsonParseStatus::OkSalvaged) {
                fillStage1Gaps();
                res.providerLabel = splitLabel;
            } else if (outcome.status == LlmJsonParseStatus::EmptyResponse) {
                res.errorMessage = "No readable word at cursor";
            }
        }
    } else {
        // ---- UNIFIED SINGLE-PASS MODE ----
        const std::vector<uint8_t>* activeImg = imgPtr;
        auto runSinglePass = [&](const std::vector<uint8_t>* useImg, bool& outVisRejected) -> bool {
            outVisRejected = false;
            std::string sysPrompt, userPrompt;
            if (useImg) {
                sysPrompt = !ep.isCloud
                    ? buildLocalHoverSystemPrompt(targetLang, true, sourceHintLine)
                    : buildCloudHoverSystemPrompt(targetLang, true, sourceHintLine, dictGapRule, hoverExamples, includeInlineAlign);
                const std::string lead = !ep.isCloud
                    ? ("Read the red-framed close-up and magnified strip FIRST, use top panel for scene context, and reply in " + targetLang + ".")
                    : ("Read the bottom-right red-framed close-up and bottom-left magnified strip FIRST, use the top panel for full scene context, and reply with JSON in " + targetLang + ".");
                userPrompt = buildVisionUserPrompt(lead, visionScreenContextBlock, ocrHit, ocrHasSafeSentence, dictGapHint);
            } else {
                sysPrompt = !ep.isCloud
                    ? buildLocalHoverSystemPrompt(targetLang, false, sourceHintLine)
                    : buildCloudHoverSystemPrompt(targetLang, false, sourceHintLine, dictGapRule, hoverExamples, includeInlineAlign);
                userPrompt = "Target word: " + ocrHit.word;
                if (ocrHasSafeSentence) {
                    const std::string markedBlock = buildMarkedOcrExcerptBlock(ocrHit, ocrRelPos);
                    const bool hasLineBreaks = (markedBlock.find('\n') != std::string::npos);
                    userPrompt += hasLineBreaks
                        ? "\nOCR excerpt (rough capture with screen line breaks; trim any attached headings, author/@handle/timestamp metadata, UI banners/buttons/counts, or adjacent unrelated sentences/lines to isolate ONLY the single true sentence):\n"
                        : "\nOCR excerpt (rough capture; trim any attached headings, author/@handle/timestamp metadata, UI banners/buttons/counts, or unrelated fragments to isolate ONLY the single true sentence):\n";
                    userPrompt += markedBlock;
                } else {
                    userPrompt += "\nContext type: Standalone UI label / menu / icon / heading (not in a sentence — set in_sentence=false and leave sentence/translation empty).";
                }
                userPrompt += "\n" + dictGapHint;
                if (!screenContextBlock.empty()) userPrompt += "\n" + screenContextBlock;
            }

            const bool smallGlyphBox = !ocrHit.wordRect.empty() && ocrHit.wordRect.height() <= 24;
            const bool needMediumDetail = ocrHit.word.empty() || ocrLowConfidence || smallGlyphBox ||
                                          !ocrHit.visualGlyphHint.empty();
            const char* imgDetail = (ep.isCloud && useImg && !needMediumDetail) ? "low" : nullptr;
            const AiJsonSchemaKind hoverSchema = (ep.isCloud && includeInlineAlign)
                ? AiJsonSchemaKind::HoverExplain : AiJsonSchemaKind::HoverExplainFast;
            const std::string provLabel = formatProviderLabel(
                ep.sourceTag + " · " + ep.primaryModel,
                ep.isCloud ? ep.sourceTag : (useImg ? (ep.sourceTag + " VLM") : ep.sourceTag));

            const int passBudgetMs = remainingBudgetMs();
            auto outcome = executeExplainJsonWithRetry(
                { ep.primaryEp, ep.primaryModel, ep.primaryKey, sysPrompt, userPrompt, useImg,
                  ep.isCloud ? 4096 : 640, passBudgetMs, cancelFlag, hoverSchema, imgDetail },
                ep.isCloud ? 8192 : 3072, ocrHit, t0, totalBudgetMs, "model", res, rawAlignCount,
                (ep.isCloud && deferAlignments) ? onPartialResult : nullptr, provLabel);
            usageSummary = std::move(outcome.usageSummary);
            outVisRejected = outcome.visionRejected;
            if (outcome.status == LlmJsonParseStatus::Ok || outcome.status == LlmJsonParseStatus::OkSalvaged) {
                res.providerLabel = provLabel;
                return true;
            }
            if (outcome.status == LlmJsonParseStatus::EmptyResponse) {
                if (ocrHit.word.empty()) {
                    logInfo("AI vision reported no readable word at cursor");
                    res.ok = true;
                    res.word.clear();
                    res.providerLabel = provLabel;
                    return true;
                }
                res.errorMessage = "No readable word at cursor";
            }
            return false;
        };

        bool visRejected = false;
        if (!runSinglePass(activeImg, visRejected) && visRejected && activeImg != nullptr && !ocrHit.word.empty() &&
            !(cancelFlag && cancelFlag->load())) {
            logInfo("AI model rejected vision input; retrying cleanly as text-only");
            activeImg = nullptr;
            res = AiExplainResult{};
            bool dummyRej = false;
            runSinglePass(nullptr, dummyRej);
        }
        usedVision = (activeImg != nullptr);
    }

    if (res.ok) {
        if (initialDict && initialDict->found) res.typoOf.clear();
        if (!res.sentence.text.empty() &&
            sentenceMatchesTargetLanguage(res.sentence.text, targetLang, res.translation.text)) {
            res.translation = HighlightedText{};
            res.alignments.clear();
        }
    }

    res.elapsedMs = elapsedMsSince(t0);
    if (res.ok) {
        logInfo("AI explain OK in " + std::to_string(static_cast<int>(res.elapsedMs)) + "ms (" +
                res.providerLabel + (usedVision ? ", vision" : ", text") +
                (usageSummary.empty() ? "" : (", " + usageSummary)) + ")" +
                formatExplainDiagSuffix(ocrHit, res, rawAlignCount));
    } else if (res.errorMessage != "Cancelled") {
        logWarn("AI explain failed in " + std::to_string(static_cast<int>(res.elapsedMs)) + "ms (" +
                res.errorMessage + ")");
    }
    return res;
}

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
            res.providerLabel = formatProviderLabel(ep.sourceTag + " MT · " + model, ep.sourceTag + " MT");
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
                res.providerLabel = formatProviderLabel(ep.sourceTag + " · " + model, fallbackTag);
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

bool AiClient::testConnection(const std::string& endpoint, const std::string& model,
                              const std::string& apiKey, std::string& outMessage,
                              const std::atomic<bool>* cancelFlag, int timeoutMs) {
    std::string cleanEp = trimAscii(endpoint), cleanMd = trimAscii(model);
    if (cleanEp.empty()) { outMessage = "Failed: Endpoint URL is empty"; return false; }
    if (cleanMd.empty()) { outMessage = "Failed: Please enter a model name"; return false; }
    const ParsedEndpointUrl parsed = parseEndpointUrl(cleanEp);
    const bool looksLocal = isLocalEndpointUrl(cleanEp) || parsed.port == 11434 || parsed.port == 1234;
    const int effTimeout = (timeoutMs > 0) ? timeoutMs : (looksLocal ? 30000 : 15000);

    auto t0 = std::chrono::steady_clock::now();
    ChatCallResponse pingRes = executeChatCompletion({
        cleanEp, cleanMd, apiKey, "Reply with JSON {\"ok\":true}.", "ping",
        nullptr, 128, effTimeout, cancelFlag, AiJsonSchemaKind::Ping, nullptr
    });
    int ms = static_cast<int>(elapsedMsSince(t0));
    outMessage = pingRes.ok ? ("Connected (" + std::to_string(ms) + " ms)") : ("Failed: " + pingRes.error);
    return pingRes.ok;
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

bool isAiEffectivelyConfigured(const AppConfig& cfg) {
    const AiProvider prov = cfg.ai.effectiveProvider();
    switch (prov) {
        case AiProvider::Off:
            return false;
        case AiProvider::BuiltinLocal: {
            if (!trimAscii(cfg.ai.managedLlama.modelPath).empty() || cfg.ai.managedLlama.autoStart) {
                return true;
            }
            const int port = (cfg.ai.managedLlama.port > 0) ? cfg.ai.managedLlama.port : 18080;
            return LocalRuntimeManager::isLocalPortListening(port);
        }
        case AiProvider::ExternalLocal:
            return !trimAscii(cfg.ai.externalEndpoint).empty() && !trimAscii(cfg.ai.externalModel).empty();
        case AiProvider::CloudApi:
            return !trimAscii(cfg.ai.cloudEndpoint).empty() && !trimAscii(cfg.ai.cloudModel).empty();
    }
    return false;
}

} // namespace hoverdict
