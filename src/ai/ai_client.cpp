#include "ai/ai_client.h"
#include "ai/ai_internal.h"
#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "ocr/sentence_extractor.h"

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
    const std::string dictGapHint = formatDictGapHintForPrompt(initialDict, ocrHit.word);
    const std::string sourceHintLine = buildSourceHintLine(cfg);
    const std::string screenContextBlock = formatScreenContextForPrompt(screenCtx, ocrHit.nearbyUiTexts);
    const bool ocrHasSafeSentence =
        ocrHit.hasSentenceContext && !ocrHit.sentence.empty() && !looksLikeGarbledOcrText(ocrHit.sentence);
    const double ocrRelPos = computeOcrWordRelPos(ocrHit);
    bool effectiveUseVision = ep.useVision;
    if (effectiveUseVision && ep.isExternal && !markedRoiJpeg.empty()) {
        probeOllamaModelCapabilities(ep.primaryEp, ep.primaryModel, ep.primaryKey, cancelFlag);
        effectiveUseVision = endpointModelSupportsVision(ep.primaryEp, ep.primaryModel);
    }
    const std::vector<uint8_t>* imgPtr = (effectiveUseVision && !markedRoiJpeg.empty()) ? &markedRoiJpeg : nullptr;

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
                "You analyze a screenshot for a visual hover dictionary. A red hollow ring marks the exact mouse cursor position. " +
                sourceHintLine + " "
                "Use EVERYTHING visible in the screenshot and screen metadata — game visuals/menus/HUDs, music/video players, desktop icons/taskbar, web UI/buttons/tabs, IDE/code, surrounding labels, and window title/process — not just the isolated word. "
                "Tasks: "
                "(1) Identify the exact word or compound term under the red ring in whatever language it is written (for CJK extract the natural 1-4 character word/term; for Latin/Turkish/Arabic/Cyrillic keep all diacritics/accents and exact surface form without reducing derived forms; in code/math extract only the meaningful identifier/word without operators/brackets; rejoin hyphenated line breaks; never mistake the red ring for 'O' or '0'; set \"word\" to \"\" if no readable word is at the red ring). "
                "(2) " + dictGapRule + " "
                "(3) Write a concise 1-line `context_meaning` in " + targetLang + " giving the exact domain-specific meaning right here (e.g., differentiate a game menu button vs music player button vs desktop app icon vs web action vs prose usage). "
                "(4) Set `in_sentence` to true ONLY if the hovered word is genuinely part of a complete prose sentence, dialogue line, tooltip sentence, or code/math statement (note: technical terms, acronyms, and gene/protein/vector codes inside a prose sentence STILL have `in_sentence`: true), and extract that complete sentence into `sentence` (wrapping the hovered occurrence in [[...]]). "
                "If the word is an isolated UI label, button, menu item, tab, desktop icon, app/game title, or HUD tag (NOT in a sentence), you MUST set `\"in_sentence\":false` and `\"sentence\":\"\"` — never echo the single word or glue adjacent menu buttons into a fake sentence. "
                "Output ONLY valid minified JSON with keys in this exact order: {\"word\":\"...\",\"phonetic\":\"...\",\"lemma\":\"...\",\"dict_def\":\"...\",\"context_meaning\":\"...\",\"in_sentence\":true/false,\"sentence\":\"...\"}";

            std::string visionUser = "Inspect the red ring AND the full visible UI/game/desktop scene. Return the exact hovered word, its pronunciation & any missing dictionary fields, a scene-accurate " + targetLang + " contextual meaning, and (only if inside a real sentence) the complete sentence.";
            if (!screenContextBlock.empty()) visionUser += "\n" + screenContextBlock;
            if (!ocrHit.word.empty()) {
                visionUser += "\nFast OCR hint (may be wrong, truncated, or missing diacritics — always trust the image pixels): word=\"" + ocrHit.word + "\"";
                if (ocrHasSafeSentence) visionUser += ", draft_sentence=\"" + ocrHit.sentence + "\"";
            }
            visionUser += "\n" + dictGapHint;

            std::string vOut, vErr;
            bool stage1VisRej = false;
            if (callChatCompletion(ep.primaryEp, ep.primaryModel, ep.primaryKey,
                                   visionSys, visionUser, imgPtr, 360,
                                   cfg.ai.timeoutMs, cancelFlag, vOut, vErr,
                                   true, nullptr, AiJsonSchemaKind::VisionStage1, nullptr, &stage1VisRej)) {
                std::string vj = extractJsonFromLlmOutput(vOut);
                JsonValue vo;
                if (!vj.empty() && JsonValue::parse(vj, vo) && vo.isObject()) {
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

            std::string tOut, tErr;
            if (callChatCompletion(callEp, callMd, callKey, ctxOnlySys, ctxOnlyUser, nullptr, 320,
                                   cfg.ai.timeoutMs, cancelFlag, tOut, tErr, true,
                                   nullptr, AiJsonSchemaKind::HoverExplain)) {
                if (parseAiExplainJson(tOut, refined, res)) {
                    if (res.phonetic.empty() && !stage1Phonetic.empty()) res.phonetic = stage1Phonetic;
                    if (res.lemma.empty() && !stage1Lemma.empty()) res.lemma = stage1Lemma;
                    if (res.dictDef.empty() && !stage1DictDef.empty()) res.dictDef = stage1DictDef;
                    res.providerLabel = useDedicatedMt
                        ? formatProviderLabel(ep.sourceTag + " · " + callMd, ep.sourceTag) : splitLabel;
                } else {
                    res.errorMessage = "Could not parse context JSON";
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
                                   "", mtUser, nullptr, 640, cfg.ai.timeoutMs, cancelFlag, tOut, tErr, false)) {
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
            const std::string markedSrc = (refined.sentence.find("[[") != std::string::npos)
                ? refined.sentence : wrapWordWithBrackets(plainRefinedSentence, refined.word, ocrRelPos);
            const std::string transSys =
                "You are a concise, ultra-accurate multilingual dictionary & translator. "
                "The source text may be in any language, mixed languages, or contain inline math equations or code identifiers. " +
                dictGapRule + " "
                "Give a concise 1-line `context_meaning` of the [[target word]] in " + targetLang + " considering both the sentence and any Screen/App context. "
                "Then translate the ENTIRE sentence into natural, idiomatic " + targetLang + " with ZERO untranslated common words (preserve only proper nouns, math expressions, code identifiers, or technical acronyms; if the sentence is already in " + targetLang + ", keep or lightly clarify it in " + targetLang + "). "
                "Inside `translation`, wrap ONLY the exact translated phrase for the [[target word]] (matching your `context_meaning`) in [[...]] — NEVER highlight a neighboring modifier, verb, or noun even when word order reverses between languages. "
                "Copy that exact translated substring (without brackets) into `highlight_in_translation`. " +
                buildAlignmentPromptRule(false) + "\n"
                "Example output: " + exampleJson + "\n"
                "Output ONLY valid minified JSON with keys in this exact order: word, phonetic, lemma, dict_def, context_meaning, sentence, translation, highlight_in_translation, alignments.";

            std::string transUser = "Target word: " + refined.word + "\nSentence: " + markedSrc + "\n" + dictGapHint;
            if (!screenContextBlock.empty()) transUser += "\n" + screenContextBlock;

            std::string tOut, tErr;
            if (callChatCompletion(ep.transEp, ep.transModel, ep.transKey,
                                   transSys, transUser, nullptr, 1100, cfg.ai.timeoutMs, cancelFlag, tOut, tErr, true,
                                   nullptr, AiJsonSchemaKind::WordExplain)) {
                refined.sentence = plainRefinedSentence;
                if (parseAiExplainJson(tOut, refined, res)) {
                    if (res.contextMeaning.empty() && !stage1ContextMeaning.empty()) {
                        res.contextMeaning = stage1ContextMeaning;
                    }
                    if (res.phonetic.empty() && !stage1Phonetic.empty()) res.phonetic = stage1Phonetic;
                    if (res.lemma.empty() && !stage1Lemma.empty()) res.lemma = stage1Lemma;
                    if (res.dictDef.empty() && !stage1DictDef.empty()) res.dictDef = stage1DictDef;
                    res.providerLabel = splitLabel;
                } else {
                    logWarn("Unparseable translator output: " + tOut.substr(0, 240));
                    res.errorMessage = "Could not parse translation JSON";
                }
            } else {
                res.errorMessage = tErr;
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
                sysPrompt =
                    "You are a fast, precise multilingual visual hover dictionary that understands the FULL screen context — "
                    "not just the hovered word, but everything visible on screen (game menus/HUDs/artwork, music/video players, "
                    "desktop icons/taskbar, web UI/buttons/tabs, IDEs/code, documents, and app window metadata).\n"
                    "A small red hollow ring with outer cross ticks on the screenshot marks the user's cursor. " +
                    sourceHintLine + "\n"
                    "Tasks:\n"
                    "1) Identify the exact word or compound term at the red ring in whatever language it is written (verify against pixels; preserve all diacritics/accents such as Turkish ç/ğ/ı/İ/ö/ş/ü; for Chinese/Japanese/Korean extract the natural 1-4 character word/term around the cursor; if surrounded by math equations or code, extract only the meaningful word/identifier at the red ring without surrounding operators/brackets; if split across a line break with a hyphen, join both halves; keep the exact surface word without reducing derived forms; never mistake the red ring itself for 'O' or '0'; if no readable word is at the red ring, set \"word\" to \"\").\n"
                    "2) " + dictGapRule + "\n"
                    "3) Give a concise 1-line `context_meaning` in " + targetLang + " grounded in EVERYTHING you can understand from the visual scene, icons, layout, surrounding controls, and Screen/App metadata — put the exact domain-specific equivalent for THIS scene first (never give generic dictionary lists when the game/app/web/desktop context clearly determines the exact meaning).\n"
                    "4) Decide whether the hovered word is genuinely inside a complete prose sentence, dialogue line, tooltip sentence, or code/math statement (`in_sentence`: true — note: technical terms, acronyms, and gene/protein/vector/code identifiers appearing inside a prose sentence STILL have `in_sentence`: true), OR is an isolated UI element — such as a button, menu item, tab, navigation label, desktop icon, app/game title, HUD stat label, or standalone heading (`in_sentence`: false).\n"
                    "5) ONLY when `in_sentence` is true: extract the COMPLETE source sentence into `sentence` wrapping the exact hovered word occurrence in [[...]], then translate the ENTIRE sentence naturally into " + targetLang + " with ZERO untranslated common words (preserve proper nouns, math formulas, code identifiers, or technical acronyms; if already in " + targetLang + ", keep or clarify naturally). Inside `translation`, wrap ONLY the exact translated phrase corresponding to [[word]] (consistent with your `context_meaning`) inside [[...]] — NEVER highlight an adjacent modifier, verb, or noun even when word order reverses between languages — and copy that exact translated substring (without brackets) into `highlight_in_translation`. " + buildAlignmentPromptRule(true) + "\n"
                    "6) When `in_sentence` is false (word is NOT inside a sentence): you MUST set `\"in_sentence\":false`, `\"sentence\":\"\"`, `\"translation\":\"\"`, `\"highlight_in_translation\":\"\"`, `\"alignments\":[]`. NEVER force a single word, short button label, or adjacent menu items into a fake sentence, and NEVER invent an example sentence that is not on screen.\n" +
                    hoverExamples + "\n"
                    "Output ONLY valid minified JSON with keys in this exact order: word, phonetic, lemma, dict_def, context_meaning, in_sentence, sentence, translation, highlight_in_translation, alignments.";

                userPrompt = "Look at the red ring AND the entire visible scene (game/app/web/desktop UI, icons, surrounding labels, and screen context). Identify the hovered word, fill its pronunciation & any missing dictionary fields, explain its exact meaning right here in " + targetLang + ", and ONLY extract/translate a sentence if the word is genuinely inside a sentence (otherwise set in_sentence=false and leave sentence/translation empty).";
                if (!screenContextBlock.empty()) userPrompt += "\n" + screenContextBlock;
                if (!ocrHit.word.empty()) {
                    userPrompt += "\nFast OCR hint (may be wrong, truncated, or missing diacritics — always trust the image pixels at the red ring): word=\"" + ocrHit.word + "\"";
                    if (ocrHasSafeSentence) userPrompt += ", draft_sentence=\"" + ocrHit.sentence + "\"";
                }
                userPrompt += "\n" + dictGapHint;
            } else {
                sysPrompt =
                    "You are a fast, precise multilingual hover dictionary that understands app, game, desktop, web UI, and prose context. "
                    "The input may be in any language, mixed languages, or contain inline math formulas or code identifiers. " +
                    dictGapRule + " "
                    "Use the Screen context (window title, process, desktop/fullscreen state), Nearby visible UI/screen text, and any containing sentence to give a concise 1-line `context_meaning` in " + targetLang + " with the exact domain-specific meaning for THIS context first. "
                    "If a real containing sentence is provided (`in_sentence`: true), keep the exact hovered word wrapped in [[...]] inside `sentence`, translate the ENTIRE sentence into natural, idiomatic " + targetLang + " with ZERO untranslated common words (preserve proper nouns, math formulas, code identifiers, or technical acronyms), wrap ONLY the exact translated phrase for [[word]] (consistent with your `context_meaning`) in [[...]] inside `translation` (never highlight a neighboring word even when word order reverses), and copy it into `highlight_in_translation`. " + buildAlignmentPromptRule(true) + " "
                    "If the word is NOT inside a sentence (standalone UI button, menu item, icon, tab, or heading), set `\"in_sentence\":false`, `\"sentence\":\"\"`, `\"translation\":\"\"`, `\"highlight_in_translation\":\"\"`, `\"alignments\":[]` — NEVER force or invent a sentence.\n" +
                    hoverExamples + "\n"
                    "Output ONLY valid minified JSON with keys in this exact order: word, phonetic, lemma, dict_def, context_meaning, in_sentence, sentence, translation, highlight_in_translation, alignments.";

                userPrompt = "Target word: " + ocrHit.word;
                if (ocrHasSafeSentence) userPrompt += "\nSentence: " + wrapWordWithBrackets(ocrHit.sentence, ocrHit.word, ocrRelPos);
                else userPrompt += "\nContext type: Standalone UI label / menu / icon / heading (not in a sentence — set in_sentence=false and leave sentence/translation empty).";
                userPrompt += "\n" + dictGapHint;
                if (!screenContextBlock.empty()) userPrompt += "\n" + screenContextBlock;
            }

            std::string llmText, err;
            usageSummary.clear();
            const char* imgDetail = (ep.isCloud && useImg && !ocrHit.word.empty() &&
                                     !ocrHit.isProvisionalCjkChar && !looksLikeMojibakeToken(ocrHit.word))
                ? "low" : nullptr;
            const int maxOutToks = ep.isCloud ? 1100 : 1200;
            if (callChatCompletion(ep.primaryEp, ep.primaryModel, ep.primaryKey,
                                   sysPrompt, userPrompt, useImg, maxOutToks, cfg.ai.timeoutMs,
                                   cancelFlag, llmText, err, true, imgDetail,
                                   AiJsonSchemaKind::HoverExplain, &usageSummary, &outVisRejected)) {
                if (parseAiExplainJson(llmText, ocrHit, res)) {
                    res.providerLabel = formatProviderLabel(
                        ep.sourceTag + " · " + ep.primaryModel,
                        ep.isCloud ? ep.sourceTag : (useImg ? (ep.sourceTag + " VLM") : ep.sourceTag));
                    return true;
                }
                logWarn("Unparseable model output: " + llmText.substr(0, 240));
                res.errorMessage = "Could not parse model JSON output";
                return false;
            }
            res.errorMessage = err;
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
                    (usageSummary.empty() ? "" : (", " + usageSummary)) + ")");
        } else if (res.errorMessage != "Cancelled") {
            logWarn("AI explain failed in " + std::to_string(static_cast<int>(res.elapsedMs)) + "ms (" +
                    res.errorMessage + ")");
        }
        return res;
    }

    res.elapsedMs = elapsedMsSince(t0);
    if (res.ok) {
        logInfo("AI explain OK in " + std::to_string(static_cast<int>(res.elapsedMs)) + "ms (" +
                res.providerLabel + (imgPtr ? ", vision" : ", text") + ")");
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
                               nullptr, 640, cfg.ai.timeoutMs, cancelFlag, llmText, err, false)) {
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
            sysPrompt =
                "You are a fast, high-accuracy multilingual translator. "
                "If the input is already in " + targetLang + ", translate it naturally into idiomatic " + altLang + ". "
                "Otherwise translate it into natural, idiomatic " + targetLang + " with ZERO untranslated common words (preserve proper nouns, math expressions, code identifiers, and technical acronyms). "
                "Also give a concise 1-line note in " + targetLang + " explaining any key idiom or nuance (or empty string if straightforward). "
                "Also populate `alignments`: an array of {\"s\":\"<exact verbatim word/phrase from source text>\",\"t\":\"<exact verbatim translation counterpart>\"} pairs in source order for an interactive word-by-word hover map covering ALL content words. "
                "Strongly prefer SINGLE-WORD pairs (split adjectives, nouns, and verbs separately when each maps cleanly); ONLY group 2 words for indivisible compounds/idioms/phrasal verbs. Never bundle 3+ words or clauses; exclude punctuation; copy exact verbatim substrings. "
                "Output ONLY valid minified JSON: {\"translation\":\"...\",\"context_meaning\":\"...\",\"alignments\":[{\"s\":\"...\",\"t\":\"...\"}]}";
            userPrompt = "Text: " + trimmed;
        } else {
            sysPrompt =
                "You are a concise, high-accuracy multilingual dictionary. "
                "The word may be in any language (English, Chinese, Turkish, Arabic, Japanese, Korean, French, German, etc.). " +
                buildDictGapPromptRule(effectiveDest) + " "
                "Give a crisp contextual explanation in " + effectiveDest + ", then ONE natural example sentence in the SAME language as the input word (wrapping the target word in [[...]]), "
                "plus a FULL natural " + effectiveDest + " translation of that example sentence (translate ALL common words into " + effectiveDest + "). "
                "Wrap ONLY the translated counterpart of the target word (matching your explanation) inside [[...]] and copy it to `highlight_in_translation`. " +
                buildAlignmentPromptRule(false) + "\n"
                "Example output: " + buildPromptExampleJson(effectiveDest) + "\n"
                "Output ONLY valid minified JSON with keys in this exact order: word, phonetic, lemma, dict_def, context_meaning, sentence, translation, highlight_in_translation, alignments.";
            userPrompt = "Word: " + trimmed + "\n" + formatDictGapHintForPrompt(initialDict, trimmed);
        }

        std::string llmText, err, usageSummary;
        const AiJsonSchemaKind textSchema = looksLikeSentence
            ? AiJsonSchemaKind::SentenceTranslate : AiJsonSchemaKind::WordExplain;
        if (callChatCompletion(endpoint, model, apiKey, sysPrompt, userPrompt,
                               nullptr, 1150, cfg.ai.timeoutMs, cancelFlag, llmText, err, true,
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
        req.maxTokens = 1400;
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

} // namespace hoverdict
