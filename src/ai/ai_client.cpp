#include "ai/ai_client.h"
#include "ai/ai_internal.h"
#include "ai/ai_pipeline.h"
#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "audio/tts_lang.h"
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
    if (ctx.surfaceKind == "fullscreen" || ctx.surfaceKind == "desktop" || ctx.surfaceKind == "taskbar") {
        return true;
    }
    if (hit.fromDirectText) {
        return !hit.hasSentenceContext || hit.sentence.empty();
    }
    if (hit.isProvisionalCjkChar) return true;
    if (!offlineDictFound) return true;
    if (!hit.hasSentenceContext || hit.sentence.empty()) return true;
    if (looksLikeMojibakeToken(hit.word) || looksLikeMojibakeToken(hit.rawToken) ||
        ai_detail::isDigitCorruptedOcrToken(hit.rawToken, hit.word)) return true;

    const size_t wordCps = countUtf8Codepoints(hit.word);
    if (wordCps == 1 && hit.word != "a" && hit.word != "A" && hit.word != "I") return true;
    if (hit.word.size() <= 3 && !hit.lineWords.empty()) {
        bool allAsciiWord = true;
        for (unsigned char c : hit.word) {
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) { allAsciiWord = false; break; }
        }
        if (allAsciiWord) {
            bool lineHasGroundedLatin = false;
            for (const auto& lw : hit.lineWords) {
                int alphaLen = 0;
                bool hasVowel = false, nonLatin = false;
                for (size_t pos = 0; pos < lw.text.size(); ) {
                    const uint32_t cp = decodeUtf8Codepoint(lw.text, pos);
                    if (isLatinLetterCp(cp)) {
                        ++alphaLen;
                        if (cp >= 0x80) hasVowel = true;
                        else {
                            const char lc = static_cast<char>(cp | 0x20);
                            if (lc == 'a' || lc == 'e' || lc == 'i' || lc == 'o' || lc == 'u' || lc == 'y') hasVowel = true;
                        }
                    } else if (isUnicodeLetterCp(cp) || (cp >= '0' && cp <= '9')) {
                        nonLatin = true;
                    }
                }
                if (!nonLatin && alphaLen >= 4 && hasVowel && !looksLikeMojibakeToken(lw.text)) {
                    lineHasGroundedLatin = true;
                    break;
                }
            }
            if (!lineHasGroundedLatin) return true;
        }
    }
    // Guard against OCR slicing a short accidental dictionary fragment (e.g. "ene" out of "3eneHcbKMii")
    // from a digit-glued or suspicious non-code raw token.
    if (!hit.rawToken.empty() && hit.rawToken != hit.word && hit.word.size() * 2 <= hit.rawToken.size()) {
        bool hasCodeDelim = false, hasDigit = false, hasMixedCase = false, hasUpper = false, hasLower = false;
        for (unsigned char c : hit.rawToken) {
            if (c == '_' || c == '(' || c == ')' || c == ':' || c == '/' || c == '<' || c == '>') hasCodeDelim = true;
            else if (c >= '0' && c <= '9') hasDigit = true;
            else if (c >= 'A' && c <= 'Z') hasUpper = true;
            else if (c >= 'a' && c <= 'z') hasLower = true;
        }
        hasMixedCase = hasUpper && hasLower;
        if (!hasCodeDelim && hasDigit && hasMixedCase) return true;
    }
    if (looksLikeGarbledOcrText(hit.sentence) ||
        (!hit.paragraphContext.empty() && looksLikeGarbledOcrText(hit.paragraphContext)) ||
        hasSuspiciousOcrSentenceBoundary(hit)) return true;

    // Language-agnostic statistical grounding check: if the hovered image line has low dictionary
    // word coverage (e.g. non-English diacritic loss or cross-script OCR misreads), attach Vision.
    if (hit.lineSubstantiveWords >= 3 && hit.lineKnownWords * 5 < hit.lineSubstantiveWords * 3) {
        return true;
    }
    const ScriptCounts sentSc = countScriptsUtf8(hit.sentence);
    if (sentSc.cjk >= 4 && sentSc.kana == 0) {
        static constexpr const char* kCjkPunct[] = {
            "\xE3\x80\x82", "\xEF\xBC\x8C", "\xEF\xBC\x9F", "\xEF\xBC\x81",
            "\xEF\xBC\x9B", "\xEF\xBC\x9A", "\xE3\x80\x81"
        };
        bool hasCjkPunct = false;
        for (const char* p : kCjkPunct) {
            if (hit.sentence.find(p) != std::string::npos) { hasCjkPunct = true; break; }
        }
        if (!hasCjkPunct && (hit.lineSubstantiveWords == 0 || hit.lineKnownWords < hit.lineSubstantiveWords)) {
            return true;
        }
    }
    if (hit.hasUninstalledRequestedScript && !isConfidentInstalledScriptProse(hit)) {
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
        (isHanDominantUtf8(hit.word) || (dictLookup && !dictLookup(hit.word).found && hit.word.size() <= 6 &&
         countScriptsUtf8(hit.word).hangul == 0 && countScriptsUtf8(hit.word).kana == 0));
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

    bool hasJaOrKoSource = (countScriptsUtf8(hit.sentence).kana > 0 || countScriptsUtf8(hit.sentence).hangul > 0);
    for (const auto& raw : cfg.sourceLanguages) {
        const std::string code = normalizeSourceLanguageCode(raw);
        if (code == "ja" || code == "ko") { hasJaOrKoSource = true; break; }
    }
    DictEntry matchDict = dictLookup ? dictLookup(outMatch.topCharUtf8) : DictEntry{};
    const bool suppressZhDictHint = hasJaOrKoSource && !outMatch.outlinedText && matchDict.found &&
                                    isChineseHeadwordDictSource(matchDict.source, matchDict.phonetic);
    hit.visualGlyphHint = CjkGlyphMatcher::formatVisualHint(
        outMatch, (matchDict.found && !suppressZhDictHint) ? &matchDict : nullptr);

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
    const bool ocrSentGarbled = !ocrHit.fromDirectText &&
                                (looksLikeGarbledOcrText(ocrHit.sentence) ||
                                 (!ocrHit.paragraphContext.empty() && looksLikeGarbledOcrText(ocrHit.paragraphContext)));
    const bool ocrLowConfidence = ocrHit.isProvisionalCjkChar ||
                                  (!ocrHit.fromDirectText &&
                                   (ocrHit.ocrContradictedByGlyphMatch || (initialDict && !initialDict->found) ||
                                    looksLikeMojibakeToken(ocrHit.word) || ocrSentGarbled));
    const DictEntry* promptDict = ocrHit.ocrContradictedByGlyphMatch ? nullptr : initialDict;
    const std::string promptDictWord = ocrHit.ocrContradictedByGlyphMatch ? std::string{} : ocrHit.word;
    const std::string promptRawToken = ocrHit.ocrContradictedByGlyphMatch ? std::string{} : ocrHit.rawToken;
    const std::vector<uint8_t>* imgPtr =
        ep.resolveEffectiveVision(!markedRoiJpeg.empty(), cancelFlag) ? &markedRoiJpeg : nullptr;
    const bool ocrLineLowGrounding = !ocrHit.fromDirectText &&
        ocrHit.lineSubstantiveWords >= 3 && ocrHit.lineKnownWords * 5 < ocrHit.lineSubstantiveWords * 3;
    const bool visionOcrGrounded = !ocrHit.word.empty() && !ocrLowConfidence && !ocrLineLowGrounding &&
        promptDict && promptDict->found &&
        !isDigitCorruptedOcrToken(ocrHit.rawToken, ocrHit.word);
    // Keep Fast OCR text hints visible to the VLM on clean, well-grounded lines even when the hovered word itself
    // is out-of-dictionary (e.g. "gguf", "iGluSnFR3", proper nouns, or technical terms) so the VLM stays anchored
    // on the cursor word instead of drifting to a nearby familiar dictionary word.
    const bool includeVisionOcrHint = visionOcrGrounded ||
        (!ocrHit.word.empty() && !ocrHit.ocrContradictedByGlyphMatch &&
         !looksLikeMojibakeToken(ocrHit.word) && !ocrSentGarbled && !ocrLineLowGrounding &&
         !isDigitCorruptedOcrToken(ocrHit.rawToken, ocrHit.word) &&
         (ocrHit.fromDirectText || ocrHit.lineKnownWords >= 2));
    const DictEntry* effectivePromptDict = (imgPtr && !visionOcrGrounded) ? nullptr : promptDict;
    const std::string effectivePromptWord = (imgPtr && !includeVisionOcrHint) ? std::string{} : promptDictWord;
    const std::string effectivePromptRaw = (imgPtr && !includeVisionOcrHint) ? std::string{} : promptRawToken;
    const bool enableTypoCheck = shouldEnableTypoPrompt(
        effectivePromptDict, effectivePromptWord, effectivePromptRaw,
        !ocrHit.sentence.empty() ? ocrHit.sentence : ocrHit.paragraphContext);
    const bool dictHasPhonetic = effectivePromptDict && effectivePromptDict->found &&
        !isMissingOrStubPhonetic(effectivePromptDict->phonetic,
                                 !effectivePromptWord.empty() ? effectivePromptWord : effectivePromptDict->headword);
    const std::string dictGapHint = formatDictGapHintForPrompt(
        effectivePromptDict, effectivePromptWord, ocrLowConfidence, false, effectivePromptRaw);
    const std::string sourceHintLine = buildSourceHintLine(cfg);
    const std::string screenContextBlock = formatScreenContextForPrompt(screenCtx, ocrHit.nearbyUiTexts);
    // For Vision prompts, avoid echoing the unverified cursor line as ground-truth "Nearby visible UI/screen text"
    // (and omit adjacent-line text altogether when cursor-line OCR is withheld so zero-thinking VLMs read the
    // close-up pixels directly rather than latching onto an adjacent line's text).
    std::vector<std::string> visionNearbyTexts;
    if (includeVisionOcrHint && !ocrHit.isProvisionalCjkChar && !ocrHit.nearbyUiTexts.empty()) {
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
    const bool ocrHasCleanEvidence =
        !ocrSentGarbled && (!ocrHit.spatialLinesContext.empty() || !ocrHit.paragraphContext.empty() || !ocrHit.sentence.empty());
    const double ocrRelPos = computeOcrWordRelPos(ocrHit);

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
        std::string stage1ContextMeaning, stage1Phonetic, stage1Lemma, stage1DictDef, stage1TypoOf, stage1Lang, stage1Err;
        bool stage1InSentence = ocrHasSafeSentence;
        bool stage1Succeeded = false;

        if (imgPtr) {
            const std::string visionSys = buildVisionStage1SystemPrompt(targetLang, sourceHintLine, dictGapRule);
            const std::string visionUser = buildVisionUserPrompt(
                "Inspect the bottom-right red-framed close-up and bottom-left magnified strip FIRST for exact characters, AND use the top panel for full UI/game/chat/video/document context. Return the exact hovered word, its pronunciation & any missing dictionary fields, a scene-accurate " + targetLang + " contextual meaning, and (only if inside a real sentence) the cleaned complete sentence.",
                visionScreenContextBlock, ocrHit, ocrHasSafeSentence, dictGapHint, includeVisionOcrHint);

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
                    if (vo.get("lang").isString()) {
                        stage1Lang = normalizeLanguageHintTag(vo.get("lang").asString());
                    }
                    if (vo.get("typo_of").isString()) {
                        stage1TypoOf = sanitizeAiWord(vo.get("typo_of").asString());
                        if (!stage1TypoOf.empty() && !refined.word.empty()) {
                            const ScriptCounts wSc = countScriptsUtf8(refined.word);
                            const ScriptCounts tSc = countScriptsUtf8(stage1TypoOf);
                            const bool sameScript =
                                (wSc.latin > 0 && tSc.latin > 0 && wSc.total() == wSc.latin && tSc.total() == tSc.latin) ||
                                (wSc.cyrillic > 0 && tSc.cyrillic > 0) || (wSc.arabic > 0 && tSc.arabic > 0) ||
                                (wSc.hangul > 0 && tSc.hangul > 0) || ((wSc.cjk + wSc.kana) > 0 && (tSc.cjk + tSc.kana) > 0);
                            if (!sameScript) stage1TypoOf.clear();
                        }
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
                    const HighlightedText s1Cand = (s.find("[[") != std::string::npos)
                        ? parseHighlightMarkers(s) : highlightWordInSentence(plainS, refined.word);
                    if (!modelInSent || plainS.empty() || isBareSingleWordEcho(plainS, refined.word) ||
                        !isSentenceGroundedToHoveredLine(ocrHit, s1Cand, refined.word)) {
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
            res.sourceLang = !stage1Lang.empty()
                ? stage1Lang
                : inferContextualSourceLanguage(refined.word, ocrHit.sentence, stage1Phonetic, cfg.sourceLanguages);
            const bool keepTypo = !(initialDict && initialDict->found &&
                                    !isLowercaseMatchedOnlyByAllCapsAcronym(ocrHit.word, *initialDict));
            res.typoOf = keepTypo ? stage1TypoOf : std::string{};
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
            if (res.sourceLang.empty() && !stage1Lang.empty()) res.sourceLang = stage1Lang;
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
            const bool compactHelium = ep.isCloud && isGeminiHeliumModel(ep.primaryModel);
            const bool zeroCoTTypoPass = !useImg && enableTypoCheck && !includeInlineAlign &&
                (!ep.isCloud || detectCloudConnector(ep.primaryEp) == CloudConnectorKind::Bailian);
            if (useImg) {
                sysPrompt = !ep.isCloud
                    ? buildLocalHoverSystemPrompt(targetLang, true, sourceHintLine, enableTypoCheck, true)
                    : buildCloudHoverSystemPrompt(targetLang, true, sourceHintLine, dictGapRule, hoverExamples, includeInlineAlign, compactHelium);
                const std::string lead = !ep.isCloud
                    ? ("Read the red-framed close-up and magnified strip FIRST, use top panel for scene context, and reply in " + targetLang + ".")
                    : ("Read the bottom-right red-framed close-up and bottom-left magnified strip FIRST, use the top panel for full scene context, and reply with JSON in " + targetLang + ".");
                userPrompt = buildVisionUserPrompt(lead, visionScreenContextBlock, ocrHit, ocrHasSafeSentence,
                                                   dictGapHint, includeVisionOcrHint);
            } else {
                sysPrompt = (!ep.isCloud || zeroCoTTypoPass)
                    ? buildLocalHoverSystemPrompt(targetLang, false, sourceHintLine, enableTypoCheck, !dictHasPhonetic || ocrLowConfidence)
                    : buildCloudHoverSystemPrompt(targetLang, false, sourceHintLine, dictGapRule, hoverExamples, includeInlineAlign, compactHelium);
                if (enableTypoCheck && promptDict && !promptDict->spellingSuggestions.empty()) {
                    std::string sugs;
                    for (size_t i = 0; i < promptDict->spellingSuggestions.size(); ++i) {
                        if (i > 0) sugs += ", ";
                        sugs += "\"" + promptDict->spellingSuggestions[i] + "\"";
                    }
                    userPrompt = "Hovered surface token: \"" + ocrHit.word +
                                 "\" (not in offline dictionary; orthographically close dictionary word(s): " + sugs + ")";
                } else if (enableTypoCheck) {
                    userPrompt = "Hovered surface token: \"" + ocrHit.word + "\" (not in offline dictionary)";
                } else {
                    const ScriptCounts wSc = countScriptsUtf8(ocrHit.word);
                    if (ocrHit.isProvisionalCjkChar || (wSc.unspaced() + wSc.hangul) > 0) {
                        userPrompt = "Provisional hovered span: \"" + ocrHit.word +
                                     "\" (set `word` to the clean lexical headword/compound around `[[...]]`, detaching grammatical particles/clitics without deleting them from `sentence`)";
                    } else {
                        userPrompt = "Target word: " + ocrHit.word;
                    }
                }
                if (ocrHasCleanEvidence) {
                    const std::string markedBlock = buildMarkedOcrExcerptBlock(ocrHit, ocrRelPos);
                    const bool hasSpatialTags = (markedBlock.find("[CUR] ") != std::string::npos);
                    const bool hasMultiLine = (markedBlock.find('\n') != std::string::npos);
                    if (ocrHit.fromDirectText) {
                        userPrompt += hasMultiLine
                            ? "\nExact multi-line text around cursor (join ALL wrapped `[above]`/`[below]` lines of the single complete sentence containing `[[...]]` from grammatical start to end; strip other sentences, headers, @handles, timestamps, UI/translation links, and leading chat speaker handles):\n"
                            : "\nExact selectable text excerpt (strip any attached headers, @handles, timestamps, UI chrome, or unrelated fragments to isolate ONLY the single true sentence):\n";
                    } else if (ocrHasSafeSentence) {
                        userPrompt += hasSpatialTags
                            ? "\nSpatial OCR lines around cursor (`[CUR]` marks hovered line and `[[...]]` marks hovered word; join wrapped `[above]`/`[below]` lines of that single complete sentence from grammatical start to end, and discard other sentences, headings, @handles, timestamps, UI links/counts, and speaker handles):\n"
                            : "\nMulti-line OCR excerpt (isolate ONLY the single grammatically complete sentence containing `[[...]]`, discarding other sentences, headings, @handles, timestamps, UI links/counts, and unrelated fragments):\n";
                    } else {
                        userPrompt += "\nSpatial OCR lines around cursor (short or unpunctuated capture — judge from `[CUR]`, layout tags, and Screen context whether this is a real sentence/utterance -> `in_sentence=true`, or a standalone UI control/heading -> `in_sentence=false`):\n";
                    }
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
            const AiJsonSchemaKind hoverSchema = zeroCoTTypoPass
                ? AiJsonSchemaKind::HoverExplainLocalTypo
                : (ep.isCloud
                    ? (includeInlineAlign ? AiJsonSchemaKind::HoverExplain : AiJsonSchemaKind::HoverExplainFast)
                    : (enableTypoCheck
                        ? (useImg ? AiJsonSchemaKind::HoverExplainFast : AiJsonSchemaKind::HoverExplainLocalTypo)
                        : AiJsonSchemaKind::HoverExplainFastNoTypo));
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
        if (res.sourceLang.empty()) {
            res.sourceLang = inferContextualSourceLanguage(
                res.word, !res.sentence.text.empty() ? res.sentence.text : ocrHit.sentence,
                res.phonetic, cfg.sourceLanguages);
        }
        if (initialDict && initialDict->found &&
            !isLowercaseMatchedOnlyByAllCapsAcronym(ocrHit.word, *initialDict)) {
            res.typoOf.clear();
        }
        if (!res.dictDef.empty() && textLeaksSourceScriptInsteadOfTarget(res.dictDef, targetLang)) {
            res.dictDef.clear();
        }
        if (!res.contextMeaning.empty() && textLeaksSourceScriptInsteadOfTarget(res.contextMeaning, targetLang)) {
            res.contextMeaning.clear();
            backfillTranslationHighlightFromAlignments(res.sentence, res.translation, res.alignments, &res.contextMeaning);
        }
        if (!res.sentence.text.empty() &&
            sentenceMatchesTargetLanguage(res.sentence.text, targetLang, res.translation.text)) {
            res.translation = HighlightedText{};
            res.alignments.clear();
            res.hasLlmAlignments = false;
        } else if (!res.sentence.text.empty()) {
            // If a model echoed untranslated source text or leaked code-switched source script/grammar into `translation`,
            // attempt a focused text-only MT recovery pass, while keeping any non-echo target-script translation as fail-safe backup.
            HighlightedText backupTrans;
            std::vector<WordAlignment> backupAligns;
            bool backupHasLlmAlign = false;
            if (!res.translation.text.empty() &&
                (translationHasUntranslatedSourceLeak(res.sentence.text, res.translation.text, targetLang) ||
                 looksLikeIncompleteSentenceTranslation(res.sentence.text, res.translation.text, !res.translation.highlights.empty()))) {
                logInfo("Detected leaked or incomplete source translation; running clean MT recovery pass");
                if (!isTranslationRawSourceEcho(res.sentence.text, res.translation.text, targetLang)) {
                    backupTrans = std::move(res.translation);
                    backupAligns = std::move(res.alignments);
                    backupHasLlmAlign = res.hasLlmAlignments;
                }
                res.translation = HighlightedText{};
                res.alignments.clear();
                res.hasLlmAlignments = false;
            }
            if (res.translation.text.empty() &&
                !(cancelFlag && cancelFlag->load(std::memory_order_acquire)) &&
                elapsedMsSince(t0) + 1200.0 < totalBudgetMs) {
                const std::string& hlWord = !res.typoOf.empty() ? res.typoOf : res.word;
                const double srcRel = computeHighlightRelPos(res.sentence, ocrRelPos);
                const std::string markedSrc = wrapWordWithBrackets(res.sentence.text, hlWord, srcRel);
                const std::string& trEp  = ep.hasSplitTranslator() ? ep.transEp    : ep.primaryEp;
                const std::string& trMd  = ep.hasSplitTranslator() ? ep.transModel : ep.primaryModel;
                const std::string& trKey = ep.hasSplitTranslator() ? ep.transKey   : ep.primaryKey;
                const bool dedMt = ep.isDedicatedMtTranslate(cfg, trMd);
                const std::string recSys = dedMt ? std::string{} :
                    ("You are a precise multilingual translator. Output ONLY the complete, natural " + targetLang +
                     " translation — translate EVERY common word, clause, verb, and grammatical particle 100% into " + targetLang +
                     " with ZERO untranslated source grammar or stray foreign words.");

                auto tryRecoverMt = [&](const std::string& promptBody) -> bool {
                    ChatCallResponse recRes = executeChatCompletion({
                        trEp, trMd, trKey, recSys, promptBody, nullptr, 1024,
                        remainingBudgetMs(), cancelFlag, AiJsonSchemaKind::None, nullptr
                    });
                    if (!recRes.ok) return false;
                    std::string cleanTr = stripThinkBlocks(recRes.assistantText);
                    if (cleanTr.size() >= 2 && cleanTr.front() == '"' && cleanTr.back() == '"') {
                        cleanTr = trimAscii(cleanTr.substr(1, cleanTr.size() - 2));
                    }
                    if (cleanTr.empty()) return false;
                    HighlightedText candTr = parseHighlightMarkers(cleanTr);
                    if (candTr.text.empty() ||
                        sentenceMatchesTargetLanguage(res.sentence.text, targetLang, candTr.text) ||
                        translationHasUntranslatedSourceLeak(res.sentence.text, candTr.text, targetLang)) {
                        return false;
                    }
                    res.translation = std::move(candTr);
                    reconcileTranslationHighlight(res.translation, "", res.contextMeaning, res.word, srcRel);
                    res.alignments = resolveWordAlignments(res.sentence, res.translation, {});
                    res.hasLlmAlignments = false;
                    logInfo("Recovered clean sentence translation via fast text pass");
                    return true;
                };

                if (!tryRecoverMt(buildDedicatedMtSentencePrompt(targetLang, markedSrc)) &&
                    !(cancelFlag && cancelFlag->load(std::memory_order_acquire)) &&
                    elapsedMsSince(t0) + 1200.0 < totalBudgetMs) {
                    const std::string plainPrompt =
                        "Translate the following sentence 100% into natural " + targetLang +
                        " (zero untranslated source words or stray foreign words; output ONLY the translation):\n\n" +
                        res.sentence.text;
                    (void)tryRecoverMt(plainPrompt);
                }
            }
            if (res.translation.text.empty() && !backupTrans.text.empty()) {
                res.translation = std::move(backupTrans);
                res.alignments = std::move(backupAligns);
                res.hasLlmAlignments = backupHasLlmAlign;
            }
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
            if (cfg.ai.isExplicitOfficialCloudMode() && trimAscii(cfg.ai.cloudApiKey).empty()) {
                return false;
            }
            return !trimAscii(cfg.ai.cloudEndpoint).empty() && !trimAscii(cfg.ai.cloudModel).empty();
    }
    return false;
}

} // namespace hoverdict
