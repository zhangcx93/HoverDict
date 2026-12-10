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

} // namespace

bool shouldAttachVisionForCloudLookup(const OcrHit& hit,
                                      bool offlineDictFound,
                                      const ScreenContext& ctx) {
    if (!hit.found || hit.word.empty()) return true;
    if (hit.isProvisionalCjkChar) return true;
    if (!offlineDictFound) return true;
    if (!hit.hasSentenceContext || hit.sentence.empty()) return true;
    if (looksLikeMojibakeToken(hit.word) || looksLikeMojibakeToken(hit.rawToken)) return true;
    if (looksLikeGarbledOcrText(hit.sentence)) return true;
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

bool isSingleCjkIdeographUtf8(const std::string& s) {
    if (s.empty()) return false;
    size_t pos = 0;
    const uint32_t cp = decodeUtf8Codepoint(s, pos);
    return pos == s.size() && isCjkIdeographCp(cp);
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
        if (textLooksLikeSentenceContext(fixedSent, lockedHit.word, false)) {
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
                                              const DictEntry* initialDict) {
    auto t0 = std::chrono::steady_clock::now();
    AiExplainResult res;

    const auto ep = resolveAiEndpoints(cfg);
    if (ep.provider == AiProvider::Off) { res.errorMessage = "AI disabled"; return res; }
    if (ep.primaryEp.empty() || ep.primaryModel.empty()) {
        res.errorMessage = "AI endpoint/model not configured";
        return res;
    }

    const std::string targetLang = cfg.targetLanguage.empty() ? "Simplified Chinese" : cfg.targetLanguage;
    const std::string hoverExamples = buildPromptExamplesForHover(targetLang);
    const std::string exampleJson = buildPromptExampleJson(targetLang);
    const std::string dictGapRule = buildDictGapPromptRule(targetLang);
    const bool ocrLowConfidence = ocrHit.isProvisionalCjkChar ||
                                  ocrHit.ocrContradictedByGlyphMatch ||
                                  (initialDict && !initialDict->found) ||
                                  looksLikeMojibakeToken(ocrHit.word);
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
        ocrHit.hasSentenceContext && !ocrHit.sentence.empty() && !looksLikeGarbledOcrText(ocrHit.sentence);
    const double ocrRelPos = computeOcrWordRelPos(ocrHit);
    bool effectiveUseVision = ep.useVision;
    if (effectiveUseVision && ep.isExternal && !markedRoiJpeg.empty()) {
        probeOllamaModelCapabilities(ep.primaryEp, ep.primaryModel, ep.primaryKey, cancelFlag);
        effectiveUseVision = endpointModelSupportsVision(ep.primaryEp, ep.primaryModel);
    }
    const std::vector<uint8_t>* imgPtr = (effectiveUseVision && !markedRoiJpeg.empty()) ? &markedRoiJpeg : nullptr;

    size_t rawAlignCount = 0;
    if (ep.isSplit && !ep.transEp.empty() && !ep.transModel.empty()) {
        // ---- TWO-STAGE LOCAL PIPELINE ----
        OcrHit refined = ocrHit;
        if (!ocrHasSafeSentence) refined.sentence.clear();
        std::string stage1ContextMeaning;
        std::string stage1Phonetic;
        std::string stage1Lemma;
        std::string stage1DictDef;
        std::string stage1Err;
        bool stage1InSentence = ocrHasSafeSentence;
        bool stage1Succeeded = false;

        if (imgPtr) {
            const std::string visionSys =
                "You analyze a screenshot for a visual hover dictionary. The image has 3 panels: (1) the top panel shows surrounding screen/UI context with a hollow red ring at the cursor, (2) the bottom-left panel is an unoccluded magnified close-up strip of the cursor line with top/bottom red arrows pointing to cursor X, and (3) the bottom-right red-framed square is a clean unoccluded close-up centered directly on the exact hovered character/word (with tiny border ticks pointing to the cursor). " +
                sourceHintLine + " "
                "Use EVERYTHING visible in the screenshot and screen metadata — game visuals/menus/HUDs, music/video players, desktop icons/taskbar, web UI/buttons/tabs, IDE/code, surrounding labels, and window title/process — not just the isolated word. "
                "Tasks: "
                "(1) ALWAYS read the exact characters directly from the bottom-right red-framed close-up and bottom-left magnified line strip FIRST before looking at any Fast OCR hint. Fast OCR frequently misreads visually similar characters (especially CJK look-alikes like 闻/闫, 臭/皇, 己/已, or rare/classical/dialect characters) — trust the unoccluded magnified pixels and contextual sense over any Fast OCR hint. When a Local pixel-stroke glyph match is provided, it comes from a font-independent stroke-geometry matcher on the exact cursor glyph (zero frequency bias): if its strokes match the red-framed close-up AND its meaning fits the scene, ALWAYS use that exact character (or the natural compound containing it) — NEVER replace a rare/classical/dialect character with a more common look-alike. Identify the exact word or compound term at the cursor in whatever language it is written (for CJK extract the natural 1-4 character word/term; for Latin/Turkish/Arabic/Cyrillic keep all diacritics/accents and exact surface form without reducing derived forms; in code/math extract only the meaningful identifier/word without operators/brackets; rejoin hyphenated line breaks; never mistake the red ring for 'O' or '0'; set \"word\" to \"\" if no readable word is at the cursor). "
                "(2) " + dictGapRule + " "
                "(3) Write a concise 1-line `context_meaning` in " + targetLang + " giving the exact domain-specific meaning right here (e.g., differentiate a game menu button vs music player button vs desktop app icon vs web action vs prose usage). "
                "(4) Set `in_sentence` to true ONLY if the hovered word is genuinely part of a complete prose sentence, dialogue/chat line, tooltip sentence, or code/math statement (note: technical terms, acronyms, and gene/protein/vector codes inside a prose sentence STILL have `in_sentence`: true), and extract ONLY that single complete sentence into `sentence` (wrapping the hovered occurrence in [[...]]). " +
                buildSentenceCleanupPromptRule(true) + " "
                "If the word is an isolated UI label, button, menu item, tab, desktop icon, app/game title, or HUD tag (NOT in a sentence), you MUST set `\"in_sentence\":false` and `\"sentence\":\"\"` — never echo the single word or glue adjacent menu buttons into a fake sentence. "
                "Output ONLY valid minified JSON with keys in this exact order: {\"word\":\"...\",\"phonetic\":\"...\",\"lemma\":\"...\",\"dict_def\":\"...\",\"context_meaning\":\"...\",\"in_sentence\":true/false,\"sentence\":\"...\"}";

            std::string visionUser = "Inspect the bottom-right red-framed close-up and bottom-left magnified strip FIRST for exact characters, AND use the top panel for full UI/game/chat/video/document context. Return the exact hovered word, its pronunciation & any missing dictionary fields, a scene-accurate " + targetLang + " contextual meaning, and (only if inside a real sentence) the cleaned complete sentence.";
            if (!visionScreenContextBlock.empty()) visionUser += "\n" + visionScreenContextBlock;
            if (!ocrHit.visualGlyphHint.empty()) visionUser += "\n" + ocrHit.visualGlyphHint;
            if (!ocrHit.word.empty() && !ocrHit.ocrContradictedByGlyphMatch) {
                visionUser += ocrHit.isProvisionalCjkChar
                    ? "\nFast OCR hint (LOW CONFIDENCE single-char CJK guess — may be a visually similar misread or incomplete compound; verify independently from the red-framed close-up pixels): word=\""
                    : "\nFast OCR hint (may be wrong, truncated, or missing diacritics — always trust the magnified close-up pixels): word=\"";
                visionUser += ocrHit.word + "\"";
                if (ocrHasSafeSentence) {
                    const std::string& draftSrc = !ocrHit.sentenceLines.empty() ? ocrHit.sentenceLines : ocrHit.sentence;
                    visionUser += "\nRough OCR draft excerpt (may include attached headings, metadata, UI chrome, or adjacent lines — trim to ONLY the real sentence):\n" + draftSrc;
                }
            }
            visionUser += "\n" + dictGapHint;

            std::string vOut, vErr, vUsage, vFinish;
            bool stage1VisRej = false, vTrunc = false;
            const int stage1MaxTok = ep.isCloud ? 2048 : 1024;
            if (callChatCompletion(ep.primaryEp, ep.primaryModel, ep.primaryKey,
                                   visionSys, visionUser, imgPtr, stage1MaxTok,
                                   cfg.ai.timeoutMs, cancelFlag, vOut, vErr,
                                   true, nullptr, AiJsonSchemaKind::VisionStage1,
                                   &vUsage, &stage1VisRej, &vTrunc, &vFinish)) {
                JsonValue vo;
                std::string vParseErr;
                if (parseLlmJsonObject(vOut, vo, &vParseErr) && vo.isObject()) {
                    stage1Succeeded = true;
                    bool hasW = vo.has("word") && vo.get("word").isString();
                    std::string rawW = hasW ? vo.get("word").asString() : "";
                    std::string w = sanitizeAiWord(rawW);
                    std::string s = vo.get("sentence").isString() ? trimAscii(vo.get("sentence").asString()) : "";
                    stage1ContextMeaning = trimAscii(vo.get("context_meaning").asString());
                    if (!w.empty()) refined.word = w;
                    else if (hasW && trimAscii(rawW).empty() && ocrHit.word.empty()) refined.word.clear();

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
                    if (!modelInSent || plainS.empty() || !textLooksLikeSentenceContext(plainS, refined.word, false)) {
                        stage1InSentence = false;
                        refined.sentence.clear();
                    } else {
                        stage1InSentence = true;
                        refined.sentence = s;
                    }
                } else {
                    logWarn("Unparseable stage-1 vision output: " +
                            formatUnparseableDiag(vOut, vParseErr, vUsage, vFinish, vTrunc));
                }
            } else {
                stage1Err = std::move(vErr);
                if (stage1VisRej) logInfo("Split stage-1 model rejected vision input; continuing with OCR text");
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
                                     textLooksLikeSentenceContext(plainRefinedSentence, refined.word, false);
        if (!hasRealSentence && stage1Succeeded && !stage1ContextMeaning.empty()) {
            res.ok = true;
            res.word = refined.word;
            res.phonetic = stage1Phonetic;
            res.lemma = stage1Lemma;
            res.dictDef = stage1DictDef;
            res.contextMeaning = stage1ContextMeaning;
            res.providerLabel = formatProviderLabel(ep.sourceTag + " · " + ep.primaryModel,
                                                    imgPtr ? (ep.sourceTag + " VLM") : ep.sourceTag);
            res.elapsedMs = elapsedMsSince(t0);
            return res;
        }

        const bool useDedicatedMt = (!ep.isExternal && cfg.ai.translateIsDedicatedMt) || isDedicatedMtModelName(ep.transModel);
        const std::string splitLabel = formatProviderLabel(ep.sourceTag + " Split · " + ep.transModel, ep.sourceTag + " Split");

        if (!hasRealSentence) {
            const std::string& callEp  = useDedicatedMt ? ep.primaryEp    : ep.transEp;
            const std::string& callMd  = useDedicatedMt ? ep.primaryModel : ep.transModel;
            const std::string& callKey = useDedicatedMt ? ep.primaryKey   : ep.transKey;
            const std::string ctxOnlySys =
                "You are a concise, ultra-accurate multilingual contextual dictionary. "
                "The user hovered over a standalone UI label, button, menu item, icon, or heading (NOT inside a sentence). "
                "Use the Screen context (window title, app process, desktop/fullscreen state) and Nearby visible UI/screen text to infer the exact domain-specific meaning of the hovered word right here in " + targetLang + ". " +
                dictGapRule + " "
                "Do NOT invent or force a sentence or sentence translation: keep `in_sentence` false, `sentence`/`translation`/`highlight_in_translation` empty, and `alignments` as [].\n" +
                hoverExamples + "\n"
                "Output ONLY valid minified JSON with keys in this exact order: word, phonetic, lemma, dict_def, context_meaning, in_sentence, sentence, translation, highlight_in_translation, alignments.";

            std::string ctxOnlyUser = "Target word: " + refined.word + "\nContext type: Standalone UI label / menu / icon (not in a sentence).\n" + dictGapHint;
            if (!screenContextBlock.empty()) ctxOnlyUser += "\n" + screenContextBlock;

            std::string tOut, tErr, tUsage, tFinish;
            bool tTrunc = false;
            if (callChatCompletion(callEp, callMd, callKey, ctxOnlySys, ctxOnlyUser, nullptr, 1024,
                                   cfg.ai.timeoutMs, cancelFlag, tOut, tErr, true,
                                   nullptr, AiJsonSchemaKind::HoverExplain, &tUsage, nullptr, &tTrunc, &tFinish)) {
                std::string parseErr;
                auto st = parseAiExplainJsonDetailed(tOut, refined, res, &parseErr, &rawAlignCount);
                if (st == LlmJsonParseStatus::Ok || st == LlmJsonParseStatus::OkSalvaged) {
                    if (res.phonetic.empty() && !stage1Phonetic.empty()) res.phonetic = stage1Phonetic;
                    if (res.lemma.empty() && !stage1Lemma.empty()) res.lemma = stage1Lemma;
                    if (res.dictDef.empty() && !stage1DictDef.empty()) res.dictDef = stage1DictDef;
                    res.providerLabel = useDedicatedMt
                        ? formatProviderLabel(ep.sourceTag + " · " + callMd, ep.sourceTag) : splitLabel;
                } else if (st == LlmJsonParseStatus::EmptyResponse) {
                    res.errorMessage = "No readable word at cursor";
                } else {
                    logWarn("Unparseable context output: " +
                            formatUnparseableDiag(tOut, parseErr, tUsage, tFinish, tTrunc));
                    res.errorMessage = tTrunc ? "Model response truncated before JSON completed"
                                              : "Could not parse context JSON";
                }
            } else {
                res.errorMessage = tErr;
            }
        } else if (useDedicatedMt) {
            const std::string markedSrc = (refined.sentence.find("[[") != std::string::npos)
                ? refined.sentence : wrapWordWithBrackets(plainRefinedSentence, refined.word, ocrRelPos);
            std::string mtUser =
                "Please accurately translate the following text into " + targetLang + ".\n"
                "The text may be in any language, mixed languages, or contain inline math formulas or code identifiers (keep math symbols/code syntax intact while translating prose naturally). "
                "You must retain the exact same [[...]] delimiters around ONLY the exact translated word or phrase corresponding to the [[...]] target word in the source (never shift [[...]] onto an adjacent word even when word order changes). "
                "Translate naturally and completely with zero untranslated common words (preserve only proper nouns, code symbols, or acronyms). "
                "Output ONLY the translated result without any additional explanation:\n\n" + markedSrc;

            std::string tOut, tErr;
            if (callChatCompletion(ep.transEp, ep.transModel, ep.transKey,
                                   "", mtUser, nullptr, 1536, cfg.ai.timeoutMs, cancelFlag, tOut, tErr, false)) {
                std::string cleanTrans = stripThinkBlocks(tOut);
                if (cleanTrans.size() >= 2 && cleanTrans.front() == '"' && cleanTrans.back() == '"') {
                    cleanTrans = trimAscii(cleanTrans.substr(1, cleanTrans.size() - 2));
                }
                if (!cleanTrans.empty()) {
                    res.ok = true;
                    res.word = refined.word;
                    res.phonetic = stage1Phonetic;
                    res.lemma = stage1Lemma;
                    res.dictDef = stage1DictDef;
                    res.sentence = (refined.sentence.find("[[") != std::string::npos)
                        ? parseHighlightMarkers(refined.sentence)
                        : highlightWordInSentence(plainRefinedSentence, refined.word, ocrRelPos);
                    if (res.sentence.highlights.empty()) {
                        res.sentence = highlightWordInSentence(plainRefinedSentence, refined.word, ocrRelPos);
                    }
                    res.translation = parseHighlightMarkers(cleanTrans);
                    res.contextMeaning = stage1ContextMeaning;
                    double srcRelPos = ocrRelPos;
                    if (!res.sentence.text.empty() && !res.sentence.highlights.empty()) {
                        const auto& sp = res.sentence.highlights[0];
                        srcRelPos = (static_cast<double>(sp.start) + sp.length * 0.5) /
                                    static_cast<double>(res.sentence.text.size());
                    }
                    reconcileTranslationHighlight(res.translation, "", stage1ContextMeaning, refined.word, srcRelPos);
                    res.alignments = resolveWordAlignments(res.sentence, res.translation, {});
                    res.providerLabel = splitLabel;
                } else {
                    res.errorMessage = "Empty translation from dedicated MT model";
                }
            } else {
                res.errorMessage = tErr;
            }
        } else {
            const bool usingRawOcrDraft = !stage1Succeeded && !ocrHit.sentenceLines.empty() &&
                                          refined.sentence == ocrHit.sentence;
            const std::string draftInput = usingRawOcrDraft ? ocrHit.sentenceLines : plainRefinedSentence;
            const std::string markedSrc = (refined.sentence.find("[[") != std::string::npos)
                ? refined.sentence : wrapWordWithBrackets(draftInput, refined.word, ocrRelPos);
            const std::string transSys =
                "You are a concise, ultra-accurate multilingual dictionary & translator. "
                "The source text may be in any language, mixed languages, or contain inline math equations or code identifiers. " +
                dictGapRule + " " +
                buildSentenceCleanupPromptRule(false) + " "
                "Give a concise 1-line `context_meaning` of the [[target word]] in " + targetLang + " considering both the cleaned sentence and any Screen/App context. "
                "Then translate ONLY the cleaned `sentence` into natural, idiomatic " + targetLang + " with ZERO untranslated common words (preserve only proper nouns, math expressions, code identifiers, or technical acronyms; if the sentence is already in " + targetLang + ", keep or lightly clarify it in " + targetLang + "). "
                "Inside `translation`, wrap ONLY the exact translated phrase for the [[target word]] (matching your `context_meaning`) in [[...]] — NEVER highlight a neighboring modifier, verb, or noun even when word order reverses between languages. "
                "Copy that exact translated substring (without brackets) into `highlight_in_translation`. " +
                buildAlignmentPromptRule(false) + "\n"
                "Example output: " + exampleJson + "\n"
                "Output ONLY valid minified JSON with keys in this exact order: word, phonetic, lemma, dict_def, context_meaning, sentence, translation, highlight_in_translation, alignments.";

            std::string transUser = "Target word: " + refined.word +
                "\nOCR excerpt (trim any attached non-sentence headings, metadata, UI chrome, or unrelated lines to isolate ONLY the true sentence):\n" +
                markedSrc + "\n" + dictGapHint;
            if (!screenContextBlock.empty()) transUser += "\n" + screenContextBlock;

            std::string tOut, tErr, tUsage, tFinish;
            bool tTrunc = false;
            int transMaxTok = ep.isCloud ? 4096 : 2048;
            for (int tryIdx = 0; tryIdx < 2; ++tryIdx) {
                tOut.clear(); tErr.clear(); tUsage.clear(); tFinish.clear(); tTrunc = false;
                if (!callChatCompletion(ep.transEp, ep.transModel, ep.transKey,
                                        transSys, transUser, nullptr, transMaxTok, cfg.ai.timeoutMs, cancelFlag,
                                        tOut, tErr, true, nullptr, AiJsonSchemaKind::WordExplain,
                                        &tUsage, nullptr, &tTrunc, &tFinish)) {
                    res.errorMessage = tErr;
                    break;
                }
                refined.sentence = plainRefinedSentence;
                std::string parseErr;
                auto st = parseAiExplainJsonDetailed(tOut, refined, res, &parseErr, &rawAlignCount);
                if (st == LlmJsonParseStatus::Ok || st == LlmJsonParseStatus::OkSalvaged) {
                    if (st == LlmJsonParseStatus::OkSalvaged) {
                        logInfo("Recovered truncated/partial translator JSON (" +
                                (tFinish.empty() ? "partial" : ("finish=" + tFinish)) +
                                (tUsage.empty() ? "" : (", " + tUsage)) + ")");
                    }
                    if (res.contextMeaning.empty() && !stage1ContextMeaning.empty()) {
                        res.contextMeaning = stage1ContextMeaning;
                    }
                    if (res.phonetic.empty() && !stage1Phonetic.empty()) res.phonetic = stage1Phonetic;
                    if (res.lemma.empty() && !stage1Lemma.empty()) res.lemma = stage1Lemma;
                    if (res.dictDef.empty() && !stage1DictDef.empty()) res.dictDef = stage1DictDef;
                    res.providerLabel = splitLabel;
                    break;
                }
                if (st == LlmJsonParseStatus::InvalidJson && tTrunc && tryIdx == 0 &&
                    !(cancelFlag && cancelFlag->load()) && elapsedMsSince(t0) + 2500.0 < cfg.ai.timeoutMs) {
                    logInfo("Translator JSON truncated (" + tFinish + "); retrying once with larger token limit");
                    transMaxTok = ep.isCloud ? 8192 : 3072;
                    res = AiExplainResult{};
                    continue;
                }
                logWarn("Unparseable translator output: " +
                        formatUnparseableDiag(tOut, parseErr, tUsage, tFinish, tTrunc));
                res.errorMessage = tTrunc ? "Model response truncated before JSON completed"
                                          : "Could not parse translation JSON";
                break;
            }
        }
    } else {
        // ---- UNIFIED SINGLE-PASS MODE ----
        std::string usageSummary;
        const std::vector<uint8_t>* activeImg = imgPtr;
        auto runSinglePass = [&](const std::vector<uint8_t>* useImg, bool& outVisRejected) -> bool {
            outVisRejected = false;
            std::string sysPrompt, userPrompt;
            if (useImg) {
                sysPrompt = !ep.isCloud
                    ? buildLocalHoverSystemPrompt(targetLang, true, sourceHintLine)
                    : (
                    "You are a fast, precise multilingual visual hover dictionary that understands the FULL screen context — "
                    "not just the hovered word, but everything visible on screen (game menus/HUDs/artwork, chat apps, music/video players, "
                    "desktop icons/taskbar, web UI/buttons/tabs, IDEs/code, documents, and app window metadata).\n"
                    "The screenshot has 3 panels: (1) the top panel shows the surrounding screen/UI scene with a hollow red ring + vertical ticks at the cursor, "
                    "(2) the bottom-left panel is an unoccluded magnified close-up strip of the cursor line with top/bottom red arrows pointing to cursor X, and "
                    "(3) the bottom-right red-framed square is a clean unoccluded close-up centered directly on the exact hovered character/word (with tiny border ticks pointing to the cursor). " +
                    sourceHintLine + "\n"
                    "Tasks:\n"
                    "1) ALWAYS read the exact characters directly from the bottom-right red-framed close-up and bottom-left magnified strip FIRST before consulting any Fast OCR hint. Fast OCR frequently misreads visually similar characters (especially CJK look-alikes such as 闻/闫, 臭/皇, 己/已, rare/classical/dialect characters, or clipped Latin letters/diacritics) — trust the unoccluded magnified pixels and contextual sense over any Fast OCR hint, and correct \"word\" whenever the pixels differ. When a Local pixel-stroke glyph match is provided, it comes from a font-independent pixel-stroke geometry matcher on the exact hovered glyph (zero character-frequency bias): if its strokes match the red-framed close-up AND its meaning/context fits the scene, ALWAYS use that exact character (or the natural multi-character term containing it) — NEVER replace a rare/classical/dialect character with a more common look-alike. Identify the exact word or compound term at the cursor in whatever language it is written (preserve all diacritics/accents such as Turkish ç/ğ/ı/İ/ö/ş/ü; for Chinese/Japanese/Korean extract the natural 1-4 character word/term around the cursor; if surrounded by math equations or code, extract only the meaningful word/identifier at the cursor without surrounding operators/brackets; if split across a line break with a hyphen, join both halves; keep the exact surface word without reducing derived forms; never mistake the red ring itself for 'O' or '0'; if no readable word is at the cursor, set \"word\" to \"\").\n"
                    "2) " + dictGapRule + "\n"
                    "3) Give a concise 1-line `context_meaning` in " + targetLang + " grounded in EVERYTHING you can understand from the visual scene, icons, layout, surrounding controls, and Screen/App metadata — put the exact domain-specific equivalent for THIS scene first (never give generic dictionary lists when the game/app/web/desktop context clearly determines the exact meaning).\n"
                    "4) Decide whether the hovered word is genuinely inside a complete prose sentence, dialogue/chat line, tooltip sentence, or code/math statement (`in_sentence`: true — note: technical terms, acronyms, and gene/protein/vector/code identifiers appearing inside a prose sentence STILL have `in_sentence`: true), OR is an isolated UI element — such as a button, menu item, tab, navigation label, desktop icon, app/game title, HUD stat label, or standalone heading (`in_sentence`: false).\n"
                    "5) ONLY when `in_sentence` is true: " + buildSentenceCleanupPromptRule(true) + " Wrap the exact hovered word occurrence in [[...]] inside `sentence`, then translate ONLY that cleaned sentence naturally into " + targetLang + " with ZERO untranslated common words (preserve proper nouns, math formulas, code identifiers, or technical acronyms; if already in " + targetLang + ", keep or clarify naturally). Inside `translation`, wrap ONLY the exact translated phrase corresponding to [[word]] (consistent with your `context_meaning`) inside [[...]] — NEVER highlight an adjacent modifier, verb, or noun even when word order reverses between languages — and copy that exact translated substring (without brackets) into `highlight_in_translation`. " + buildAlignmentPromptRule(true) + "\n"
                    "6) When `in_sentence` is false (word is NOT inside a sentence): you MUST set `\"in_sentence\":false`, `\"sentence\":\"\"`, `\"translation\":\"\"`, `\"highlight_in_translation\":\"\"`, `\"alignments\":[]`. NEVER force a single word, short button label, or adjacent menu items into a fake sentence, and NEVER invent an example sentence that is not on screen.\n" +
                    hoverExamples + "\n"
                    "Output ONLY valid minified JSON with keys in this exact order: word, phonetic, lemma, dict_def, context_meaning, in_sentence, sentence, translation, highlight_in_translation, alignments.");

                userPrompt = !ep.isCloud
                    ? ("Read the red-framed close-up and magnified strip FIRST, use top panel for scene context, and reply in " + targetLang + ".")
                    : ("Inspect the bottom-right red-framed close-up and bottom-left magnified strip FIRST to read the exact characters at the cursor, AND use the top panel for full scene context (game/app/chat/video/web/desktop UI, icons, surrounding labels, and screen context). Identify the hovered word, fill its pronunciation & any missing dictionary fields, explain its exact meaning right here in " + targetLang + ", and ONLY extract/translate the cleaned containing sentence if the word is genuinely inside a sentence (otherwise set in_sentence=false and leave sentence/translation empty).");
                if (!visionScreenContextBlock.empty()) userPrompt += "\n" + visionScreenContextBlock;
                if (!ocrHit.visualGlyphHint.empty()) userPrompt += "\n" + ocrHit.visualGlyphHint;
                if (!ocrHit.word.empty() && !ocrHit.ocrContradictedByGlyphMatch) {
                    userPrompt += ocrHit.isProvisionalCjkChar
                        ? "\nFast OCR hint (LOW CONFIDENCE single-char CJK guess — may be a visually similar misread or incomplete compound; verify independently from the red-framed close-up pixels): word=\""
                        : "\nFast OCR hint (may be wrong, truncated, or missing diacritics — always trust the magnified close-up pixels): word=\"";
                    userPrompt += ocrHit.word + "\"";
                    if (ocrHasSafeSentence) {
                        const std::string& draftSrc = !ocrHit.sentenceLines.empty() ? ocrHit.sentenceLines : ocrHit.sentence;
                        userPrompt += "\nRough OCR draft excerpt (may include attached headings, metadata, UI chrome, or adjacent lines — trim to ONLY the real sentence):\n" + draftSrc;
                    }
                }
                userPrompt += "\n" + dictGapHint;
            } else {
                sysPrompt = !ep.isCloud
                    ? buildLocalHoverSystemPrompt(targetLang, false, sourceHintLine)
                    : (
                    "You are a fast, precise multilingual hover dictionary that understands app, game, desktop, web UI, and prose context. "
                    "The input may be in any language, mixed languages, or contain inline math formulas or code identifiers. " +
                    dictGapRule + " "
                    "Use the Screen context (window title, process, desktop/fullscreen state), Nearby visible UI/screen text, and any OCR excerpt to give a concise 1-line `context_meaning` in " + targetLang + " with the exact domain-specific meaning for THIS context first. " +
                    buildSentenceCleanupPromptRule(false) + " "
                    "When `in_sentence` is true, wrap the exact hovered word in [[...]] inside the cleaned `sentence`, translate ONLY that cleaned sentence into natural, idiomatic " + targetLang + " with ZERO untranslated common words (preserve proper nouns, math formulas, code identifiers, or technical acronyms), wrap ONLY the exact translated phrase for [[word]] (consistent with your `context_meaning`) in [[...]] inside `translation` (never highlight a neighboring word even when word order reverses), and copy it into `highlight_in_translation`. " + buildAlignmentPromptRule(true) + " "
                    "If the word is NOT inside a real sentence (standalone UI button, menu item, icon, tab, metadata, or heading), set `\"in_sentence\":false`, `\"sentence\":\"\"`, `\"translation\":\"\"`, `\"highlight_in_translation\":\"\"`, `\"alignments\":[]` — NEVER force or invent a sentence.\n" +
                    hoverExamples + "\n"
                    "Output ONLY valid minified JSON with keys in this exact order: word, phonetic, lemma, dict_def, context_meaning, in_sentence, sentence, translation, highlight_in_translation, alignments.");

                userPrompt = "Target word: " + ocrHit.word;
                if (ocrHasSafeSentence) {
                    const bool hasLineBreaks = !ocrHit.sentenceLines.empty();
                    const std::string& draftSrc = hasLineBreaks ? ocrHit.sentenceLines : ocrHit.sentence;
                    userPrompt += hasLineBreaks
                        ? "\nOCR excerpt (rough capture with screen line breaks; trim any attached headings, author/@handle/timestamp metadata, UI chrome/counts, or unrelated lines to isolate ONLY the true sentence):\n"
                        : "\nOCR excerpt (rough capture; trim any attached headings, author/@handle/timestamp metadata, UI chrome/counts, or unrelated fragments to isolate ONLY the true sentence):\n";
                    userPrompt += wrapWordWithBrackets(draftSrc, ocrHit.word, ocrRelPos);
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
            const AiJsonSchemaKind hoverSchema = ep.isCloud
                ? AiJsonSchemaKind::HoverExplain : AiJsonSchemaKind::HoverExplainFast;
            int maxOutToks = ep.isCloud ? 4096 : 640;
            for (int tryIdx = 0; tryIdx < 2; ++tryIdx) {
                std::string llmText, err, finishReason;
                bool truncated = false;
                usageSummary.clear();
                if (!callChatCompletion(ep.primaryEp, ep.primaryModel, ep.primaryKey,
                                        sysPrompt, userPrompt, useImg, maxOutToks, cfg.ai.timeoutMs,
                                        cancelFlag, llmText, err, true, imgDetail,
                                        hoverSchema, &usageSummary, &outVisRejected,
                                        &truncated, &finishReason)) {
                    res.errorMessage = err;
                    return false;
                }
                std::string parseErr;
                auto st = parseAiExplainJsonDetailed(llmText, ocrHit, res, &parseErr, &rawAlignCount);
                if (st == LlmJsonParseStatus::Ok || st == LlmJsonParseStatus::OkSalvaged) {
                    if (st == LlmJsonParseStatus::OkSalvaged) {
                        logInfo("Recovered truncated/partial model JSON (" +
                                (finishReason.empty() ? "partial" : ("finish=" + finishReason)) +
                                (usageSummary.empty() ? "" : (", " + usageSummary)) + ")");
                    }
                    res.providerLabel = formatProviderLabel(
                        ep.sourceTag + " · " + ep.primaryModel,
                        ep.isCloud ? ep.sourceTag : (useImg ? (ep.sourceTag + " VLM") : ep.sourceTag));
                    return true;
                }
                if (st == LlmJsonParseStatus::EmptyResponse) {
                    if (ocrHit.word.empty()) {
                        logInfo("AI vision reported no readable word at cursor");
                        res.ok = true;
                        res.word.clear();
                        res.providerLabel = formatProviderLabel(
                            ep.sourceTag + " · " + ep.primaryModel,
                            ep.isCloud ? ep.sourceTag : (useImg ? (ep.sourceTag + " VLM") : ep.sourceTag));
                        return true;
                    }
                    res.errorMessage = "No readable word at cursor";
                    return false;
                }
                if (truncated && tryIdx == 0 && !(cancelFlag && cancelFlag->load()) &&
                    elapsedMsSince(t0) + 2500.0 < cfg.ai.timeoutMs) {
                    logInfo("AI JSON truncated (" +
                            (finishReason.empty() ? "length" : finishReason) +
                            (usageSummary.empty() ? "" : (", " + usageSummary)) +
                            "); retrying once with larger token limit");
                    maxOutToks = ep.isCloud ? 8192 : 3072;
                    res = AiExplainResult{};
                    continue;
                }
                logWarn("Unparseable model output: " +
                        formatUnparseableDiag(llmText, parseErr, usageSummary, finishReason, truncated));
                res.errorMessage = truncated ? "Model response truncated before JSON completed"
                                             : "Could not parse model JSON output";
                return false;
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
        res.elapsedMs = elapsedMsSince(t0);
        if (res.ok) {
            logInfo("AI explain OK in " + std::to_string(static_cast<int>(res.elapsedMs)) + "ms (" +
                    res.providerLabel + (activeImg ? ", vision" : ", text") +
                    (usageSummary.empty() ? "" : (", " + usageSummary)) + ")" +
                    formatExplainDiagSuffix(ocrHit, res, rawAlignCount));
        } else if (res.errorMessage != "Cancelled") {
            logWarn("AI explain failed in " + std::to_string(static_cast<int>(res.elapsedMs)) + "ms (" +
                    res.errorMessage + ")");
        }
        return res;
    }

    res.elapsedMs = elapsedMsSince(t0);
    if (res.ok) {
        logInfo("AI explain OK in " + std::to_string(static_cast<int>(res.elapsedMs)) + "ms (" +
                res.providerLabel + (imgPtr ? ", vision" : ", text") + ")" +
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

    std::string endpoint = (ep.isSplit && !ep.transEp.empty()) ? ep.transEp : ep.primaryEp;
    std::string model    = (ep.isSplit && !ep.transModel.empty()) ? ep.transModel : ep.primaryModel;
    std::string apiKey   = ep.isSplit ? ep.transKey : ep.primaryKey;
    if (endpoint.empty() || model.empty()) {
        res.errorMessage = "AI endpoint/model not configured";
        return res;
    }

    const bool looksLikeSentence = inputLooksLikeSentence(trimmed);
    bool useDedicatedMt = (!ep.isCloud && ep.isSplit &&
                           ((!ep.isExternal && cfg.ai.translateIsDedicatedMt) || isDedicatedMtModelName(model)));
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
        std::string llmText, err;
        if (callChatCompletion(endpoint, model, apiKey, "", mtPrompt,
                               nullptr, 1536, cfg.ai.timeoutMs, cancelFlag, llmText, err, false)) {
            res.ok = true;
            res.sentence.text = trimmed;
            res.translation.text = stripThinkBlocks(llmText);
            res.providerLabel = formatProviderLabel(ep.sourceTag + " MT · " + model, ep.sourceTag + " MT");
        } else {
            res.errorMessage = err;
        }
    } else {
        std::string sysPrompt, userPrompt;
        if (looksLikeSentence) {
            sysPrompt = !ep.isCloud
                ? ("You are a fast, high-accuracy multilingual translator. "
                   "Translate naturally into " + effectiveDest + " with ZERO untranslated common words (preserve proper nouns, math, code). "
                   "Optionally add a brief 1-line nuance note in " + targetLang + " (or \"\"). "
                   "Map up to 6 key content-word pairs in `alignments`. "
                   "Output ONLY valid minified JSON: {\"translation\":\"...\",\"context_meaning\":\"...\",\"alignments\":[{\"s\":\"...\",\"t\":\"...\"}]}")
                : ("You are a fast, high-accuracy multilingual translator. "
                   "If the input is already in " + targetLang + ", translate it naturally into idiomatic " + altLang + ". "
                   "Otherwise translate it into natural, idiomatic " + targetLang + " with ZERO untranslated common words (preserve proper nouns, math expressions, code identifiers, and technical acronyms). "
                   "Also give a concise 1-line note in " + targetLang + " explaining any key idiom or nuance (or empty string if straightforward). " +
                   buildAlignmentPromptRule(false) + " "
                   "Output ONLY valid minified JSON: {\"translation\":\"...\",\"context_meaning\":\"...\",\"alignments\":[{\"s\":\"...\",\"t\":\"...\"}]}");
            userPrompt = "Text: " + trimmed;
        } else {
            sysPrompt = !ep.isCloud
                ? ("You are a fast, concise multilingual dictionary. "
                   "Leave phonetic, lemma, and dict_def as \"\" if offline dictionary already covers them (else fill IPA/tone-marked Pinyin, base lemma if inflected, and 1 concise POS+def line in " + effectiveDest + "). "
                   "Give a brief explanation in " + effectiveDest + ", ONE short natural example sentence in the SAME language as the input word (wrapping the target word in [[...]]), "
                   "its natural " + effectiveDest + " translation (wrapping ONLY the target word's counterpart in [[...]] and copying it to `highlight_in_translation`), and up to 5 key content-word pairs in `alignments`.\n"
                   "Example: " + buildPromptExampleJson(effectiveDest) + "\n"
                   "Output ONLY valid minified JSON with keys in order: word, phonetic, lemma, dict_def, context_meaning, sentence, translation, highlight_in_translation, alignments.")
                : ("You are a concise, high-accuracy multilingual dictionary. "
                   "The word may be in any language (English, Chinese, Turkish, Arabic, Japanese, Korean, French, German, etc.). " +
                   buildDictGapPromptRule(effectiveDest) + " "
                   "Give a crisp contextual explanation in " + effectiveDest + ", then ONE natural example sentence in the SAME language as the input word (wrapping the target word in [[...]]), "
                   "plus a FULL natural " + effectiveDest + " translation of that example sentence (translate ALL common words into " + effectiveDest + "). "
                   "Wrap ONLY the translated counterpart of the target word (matching your explanation) inside [[...]] and copy it to `highlight_in_translation`. " +
                   buildAlignmentPromptRule(false) + "\n"
                   "Example output: " + buildPromptExampleJson(effectiveDest) + "\n"
                   "Output ONLY valid minified JSON with keys in this exact order: word, phonetic, lemma, dict_def, context_meaning, sentence, translation, highlight_in_translation, alignments.");
            userPrompt = "Word: " + trimmed + "\n" + formatDictGapHintForPrompt(initialDict, trimmed);
        }

        std::string llmText, err, usageSummary;
        const AiJsonSchemaKind textSchema = looksLikeSentence
            ? AiJsonSchemaKind::SentenceTranslate : AiJsonSchemaKind::WordExplain;
        const int textMaxTok = ep.isCloud ? 4096 : 768;
        if (callChatCompletion(endpoint, model, apiKey, sysPrompt, userPrompt,
                               nullptr, textMaxTok, cfg.ai.timeoutMs, cancelFlag, llmText, err, true,
                               nullptr, textSchema, &usageSummary)) {
            OcrHit synthetic;
            synthetic.word = looksLikeSentence ? "" : trimmed;
            synthetic.sentence = trimmed;
            const std::string fallbackTag = ep.sourceTag;
            if (parseAiExplainJson(llmText, synthetic, res)) {
                if (looksLikeSentence) {
                    res.sentence.text = trimmed;
                    res.sentence.highlights.clear();
                    res.translation.highlights.clear();
                }
                res.providerLabel = formatProviderLabel(ep.sourceTag + " · " + model, fallbackTag);
            } else {
                res.ok = true;
                res.sentence.text = trimmed;
                res.translation.text = stripThinkBlocks(llmText);
                res.providerLabel = fallbackTag;
            }
        } else {
            res.errorMessage = err;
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
                                 const std::atomic<bool>* cancelFlag) {
    outAlignments.clear();
    if (sentence.text.empty() || translation.text.empty()) return false;
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return false;

    const auto ep = resolveAiEndpoints(cfg);
    if (ep.provider == AiProvider::Off) return false;

    std::string endpoint = ep.primaryEp;
    std::string model = ep.primaryModel;
    std::string apiKey = ep.primaryKey;
    if (ep.isSplit && !ep.transEp.empty() && !ep.transModel.empty()) {
        const bool isMt = (!ep.isExternal && cfg.ai.translateIsDedicatedMt) || isDedicatedMtModelName(ep.transModel);
        if (!isMt) {
            endpoint = ep.transEp;
            model = ep.transModel;
            apiKey = ep.transKey;
        }
    }
    if (endpoint.empty() || model.empty()) return false;

    static const std::string kAlignSys =
        "Align every meaningful word or minimal compound in S to its EXACT verbatim substring in T (in left-to-right order of S).\n"
        "Rules:\n"
        "1) Output ONLY valid minified JSON: {\"a\":[{\"s\":\"...\",\"t\":\"...\"}]}.\n"
        "2) Prefer single-word pairs (split modifiers, nouns, verbs separately), EXCEPT indivisible 2-word compounds/idioms (e.g. \"cherry blossoms\"->\"樱花\", \"machine learning\"->\"机器学习\").\n"
        "3) Skip omitted articles/particles (a/an/the/of) when they have no real counterpart — NEVER map an article to a noun or a content word to a lone particle like 的/那/这.\n"
        "4) NEVER map a single word to an entire multi-word clause. For split prepositions like Chinese 在...中, emit two pairs sharing `s`: {\"s\":\"amidst\",\"t\":\"在\"},{\"s\":\"amidst\",\"t\":\"中\"}.\n"
        "Example 1:\n"
        "S: The ephemeral beauty of cherry blossoms feels remarkably resilient amidst the bustle of spring.\n"
        "T: 樱花转瞬即逝的美，在春日喧嚣中显得格外坚韧。\n"
        "{\"a\":[{\"s\":\"ephemeral\",\"t\":\"转瞬即逝\"},{\"s\":\"beauty\",\"t\":\"美\"},{\"s\":\"cherry blossoms\",\"t\":\"樱花\"},{\"s\":\"feels\",\"t\":\"显得\"},{\"s\":\"remarkably\",\"t\":\"格外\"},{\"s\":\"resilient\",\"t\":\"坚韧\"},{\"s\":\"amidst\",\"t\":\"在\"},{\"s\":\"amidst\",\"t\":\"中\"},{\"s\":\"bustle\",\"t\":\"喧嚣\"},{\"s\":\"spring\",\"t\":\"春日\"}]}\n"
        "Example 2:\n"
        "S: She remained resilient despite the setback.\n"
        "T: 尽管遭遇挫折，她依然保持坚韧。\n"
        "{\"a\":[{\"s\":\"She\",\"t\":\"她\"},{\"s\":\"remained\",\"t\":\"依然保持\"},{\"s\":\"resilient\",\"t\":\"坚韧\"},{\"s\":\"despite\",\"t\":\"尽管遭遇\"},{\"s\":\"setback\",\"t\":\"挫折\"}]}";

    std::string userMsg = "S: " + sentence.text + "\nT: " + translation.text;
    auto t0 = std::chrono::steady_clock::now();
    std::string llmText, err, usageSummary;
    const int alignTimeout = std::min(std::max(cfg.ai.timeoutMs, 10000), 20000);
    if (!callChatCompletion(endpoint, model, apiKey, kAlignSys, userMsg,
                            nullptr, 640, alignTimeout, cancelFlag,
                            llmText, err, true, nullptr, AiJsonSchemaKind::WordAlign, &usageSummary)) {
        return false;
    }
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return false;

    JsonValue root;
    if (!parseLlmJsonObject(llmText, root) || !root.isObject()) return false;

    const JsonValue* arrVal = nullptr;
    if (root.has("a") && root.get("a").isArray()) arrVal = &root.get("a");
    else if (root.has("alignments") && root.get("alignments").isArray()) arrVal = &root.get("alignments");
    if (!arrVal) return false;

    std::vector<std::pair<std::string, std::string>> rawPairs;
    rawPairs.reserve(arrVal->asArray().size());
    for (const auto& item : arrVal->asArray()) {
        if (item.isObject()) {
            std::string s = item.has("s") ? item.get("s").asString()
                          : (item.has("src") ? item.get("src").asString() : item.get("source").asString());
            std::string t = item.has("t") ? item.get("t").asString()
                          : (item.has("tgt") ? item.get("tgt").asString() : item.get("target").asString());
            if (!s.empty() && !t.empty()) rawPairs.emplace_back(std::move(s), std::move(t));
        } else if (item.isArray() && item.asArray().size() >= 2) {
            std::string s = item.asArray()[0].asString();
            std::string t = item.asArray()[1].asString();
            if (!s.empty() && !t.empty()) rawPairs.emplace_back(std::move(s), std::move(t));
        }
    }

    // Prefer high-confidence offline dictionary matches first so small local models cannot
    // overwrite exact lexical pairs (e.g. "feels"<->"显得") with nearby adverbs ("依然"),
    // then merge Phase-2 LLM pairs for all remaining idiomatic/grammatical/non-dictionary spans.
    std::vector<WordAlignment> llmResolved = resolveWordAlignments(sentence, translation, rawPairs);
    if (dictLookup) {
        std::vector<WordAlignment> dictFirst = resolveWordAlignments(sentence, translation, {});
        augmentWordAlignmentsWithDict(sentence, translation, dictLookup, dictFirst);

        std::vector<uint8_t> srcUsed(sentence.text.size(), 0);
        std::vector<uint8_t> tgtUsed(translation.text.size(), 0);
        auto markAll = [](std::vector<uint8_t>& mask, const std::vector<TextSpan>& spans) {
            for (const auto& sp : spans) {
                for (size_t i = sp.start; i < sp.start + sp.length && i < mask.size(); ++i) mask[i] = 1;
            }
        };
        auto anyUsed = [](const std::vector<uint8_t>& mask, const std::vector<TextSpan>& spans) {
            for (const auto& sp : spans) {
                for (size_t i = sp.start; i < sp.start + sp.length && i < mask.size(); ++i) {
                    if (mask[i]) return true;
                }
            }
            return false;
        };
        for (const auto& a : dictFirst) {
            markAll(srcUsed, a.sourceSpans);
            markAll(tgtUsed, a.translationSpans);
        }
        for (const auto& a : llmResolved) {
            if (!anyUsed(srcUsed, a.sourceSpans) && !anyUsed(tgtUsed, a.translationSpans)) {
                markAll(srcUsed, a.sourceSpans);
                markAll(tgtUsed, a.translationSpans);
                dictFirst.push_back(a);
            }
        }
        std::sort(dictFirst.begin(), dictFirst.end(), [](const WordAlignment& a, const WordAlignment& b) {
            size_t sa = a.sourceSpans.empty() ? 0 : a.sourceSpans[0].start;
            size_t sb = b.sourceSpans.empty() ? 0 : b.sourceSpans[0].start;
            return sa < sb;
        });
        outAlignments = std::move(dictFirst);
    } else {
        outAlignments = std::move(llmResolved);
    }
    logInfo("AI alignment refined in " + std::to_string(static_cast<int>(elapsedMsSince(t0))) +
            "ms (align=" + std::to_string(outAlignments.size()) + "/" + std::to_string(rawPairs.size()) +
            (usageSummary.empty() ? "" : (", " + usageSummary)) + ")");
    return !outAlignments.empty();
}

bool AiClient::testConnection(const std::string& endpoint,
                              const std::string& model,
                              const std::string& apiKey,
                              std::string& outMessage,
                              const std::atomic<bool>* cancelFlag,
                              int timeoutMs) {
    std::string cleanEp = trimAscii(endpoint);
    std::string cleanMd = trimAscii(model);
    if (cleanEp.empty()) {
        outMessage = "Failed: Endpoint URL is empty";
        return false;
    }
    if (cleanMd.empty()) {
        outMessage = "Failed: Please enter a model name";
        return false;
    }
    std::string lowEp = toLowerAscii(cleanEp);
    const bool looksLocal = lowEp.find("127.0.0.1") != std::string::npos ||
                            lowEp.find("localhost") != std::string::npos ||
                            lowEp.find("[::1]") != std::string::npos ||
                            lowEp.find("0.0.0.0") != std::string::npos ||
                            lowEp.find(":11434") != std::string::npos ||
                            lowEp.find(":1234") != std::string::npos;
    const int effTimeout = (timeoutMs > 0) ? timeoutMs : (looksLocal ? 30000 : 15000);

    auto t0 = std::chrono::steady_clock::now();
    std::string out, err;
    bool ok = callChatCompletion(cleanEp, cleanMd, apiKey,
                                 "Reply with JSON {\"ok\":true}.", "ping",
                                 nullptr, 128, effTimeout, cancelFlag, out, err, true,
                                 nullptr, AiJsonSchemaKind::Ping);
    int ms = static_cast<int>(elapsedMsSince(t0));
    outMessage = ok ? ("Connected (" + std::to_string(ms) + " ms)") : ("Failed: " + err);
    return ok;
}

std::string AiClient::describeParagraphProvider(const AppConfig& cfg, bool useSplitTranslator) {
    const auto ep = resolveAiEndpoints(cfg);
    if (ep.provider == AiProvider::Off) return "Offline";
    if (useSplitTranslator && ep.isSplit && !ep.transModel.empty()) {
        return formatProviderLabel(ep.sourceTag + " \xC2\xB7 " + ep.transModel, ep.sourceTag + " Split");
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
    bool effectiveUseVision = ep.useVision;
    if (effectiveUseVision && ep.isExternal && !regionJpeg.empty()) {
        probeOllamaModelCapabilities(ep.primaryEp, ep.primaryModel, ep.primaryKey, cancelFlag);
        effectiveUseVision = endpointModelSupportsVision(ep.primaryEp, ep.primaryModel);
    }
    const bool canUseVision = effectiveUseVision && !regionJpeg.empty();

    // Choose route:
    // 1) Split mode with dedicated translator + clean OCR -> stream directly through fast translator model.
    // 2) Vision-capable provider + cropped region JPEG -> stream directly from VLM (handles any script/font/game/PDF!).
    // 3) Text-only fallback -> stream from primary LLM using OCR text.
    const bool useSplitTextRoute = (ep.isSplit && !ep.transEp.empty() && !ep.transModel.empty() && hasCleanOcr);
    bool useVisionRoute = (!useSplitTextRoute && canUseVision);

    const std::string& endpoint = useSplitTextRoute ? ep.transEp    : ep.primaryEp;
    const std::string& model    = useSplitTextRoute ? ep.transModel : ep.primaryModel;
    const std::string& apiKey   = useSplitTextRoute ? ep.transKey   : ep.primaryKey;
    if (endpoint.empty() || model.empty()) {
        res.errorMessage = "AI endpoint/model not configured";
        return res;
    }

    res.providerLabel = describeParagraphProvider(cfg, useSplitTextRoute);

    const std::string ctxMeta = formatScreenContextForPrompt(screenCtx, {});

    auto buildParagraphReq = [&](bool asVision) -> ChatCallRequest {
        ChatCallRequest req;
        req.endpoint = endpoint;
        req.model = model;
        req.apiKey = apiKey;
        req.maxTokens = ep.isCloud ? 4096 : 2048;
        req.timeoutMs = std::max(cfg.ai.timeoutMs, 25000);
        req.cancelFlag = cancelFlag;
        req.schema = AiJsonSchemaKind::None;
        if (asVision) {
            req.jpegImage = &regionJpeg;
            req.imageDetail = highDetailImage ? "high" : nullptr;
            req.systemPrompt =
                "You are a fast, high-accuracy visual paragraph translator. " +
                buildSourceHintLine(cfg) + " "
                "Read all readable text inside the cropped screenshot region in natural reading order "
                "(rejoin wrapped lines and hyphenated line breaks, preserve paragraph breaks if multiple paragraphs exist, "
                "and preserve inline code identifiers, math formulas, and proper nouns). "
                "Translate the entire paragraph naturally and completely into idiomatic " + targetLang +
                " with ZERO untranslated common words. "
                "If the text inside the box is already in " + targetLang + ", translate it naturally into idiomatic " + altLang + ". "
                "Output ONLY the translated paragraph text — NEVER echo or repeat the original source text, "
                "and NEVER add headings, prefixes, labels, quotes, notes, or markdown code fences. "
                "If there is no readable text inside the image, output an empty response.";
            if (!ctxMeta.empty()) {
                req.systemPrompt += "\nDomain hint (for accurate terminology only, do not translate this line): " + ctxMeta;
            }
            req.userText = "Translate all text in this selected box into " + targetLang + ". Output ONLY the translation.";
        } else {
            const std::string effectiveDest = inputProbablyMatchesTargetLang(trimmedOcr, targetLang) ? altLang : targetLang;
            const bool useDedicatedMt = (!ep.isCloud && useSplitTextRoute &&
                ((!ep.isExternal && cfg.ai.translateIsDedicatedMt) || isDedicatedMtModelName(model)));
            if (useDedicatedMt) {
                req.userText =
                    "Translate the following text into " + effectiveDest +
                    ". Preserve paragraph breaks, inline math symbols, and code identifiers naturally. "
                    "Output ONLY the translated result without the original text or any additional explanation:\n\n" +
                    trimmedOcr;
            } else {
                req.systemPrompt =
                    "You are a fast, high-accuracy multilingual paragraph translator. "
                    "Translate the user's text completely and naturally into idiomatic " + effectiveDest +
                    " with ZERO untranslated common words (preserve paragraph breaks, proper nouns, math expressions, and code identifiers). "
                    "Output ONLY the translated paragraph text — NEVER repeat the original source text, "
                    "and NEVER add headings, labels, notes, quotes, or markdown fences.";
                if (!ctxMeta.empty()) {
                    req.systemPrompt += "\nDomain hint (for accurate terminology only, do not translate this line): " + ctxMeta;
                }
                req.userText = trimmedOcr;
            }
        }
        return req;
    };

    if (!useVisionRoute && trimmedOcr.empty()) {
        res.ok = true;
        res.elapsedMs = elapsedMsSince(t0);
        return res;
    }

    ChatCallRequest req = buildParagraphReq(useVisionRoute);
    ChatCallResponse streamRes = executeChatCompletionStream(req, onDelta);

    // If a local/Ollama model rejected the vision image before emitting any text, automatically retry
    // as a text-only stream whenever OCR fallback text is available (or flag visionRejected for caller).
    if (!streamRes.ok && streamRes.visionRejected && useVisionRoute) {
        if (!trimmedOcr.empty() && !(cancelFlag && cancelFlag->load())) {
            logInfo("Paragraph stream model rejected vision input; retrying cleanly with OCR text");
            useVisionRoute = false;
            ChatCallRequest textReq = buildParagraphReq(false);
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
