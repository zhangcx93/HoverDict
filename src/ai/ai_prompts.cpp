#include "ai/ai_internal.h"
#include "common/i18n.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "ocr/sentence_extractor.h"

#include <algorithm>

namespace hoverdict {

namespace {

struct PromptExampleRow {
    const char* orderVerb;
    const char* ex1Word;
    const char* ex1Phonetic;
    const char* ex1Lemma;
    const char* ex1DictDef;
    const char* ex1Meaning;
    const char* ex1Sent;
    const char* ex1Trans;
    const char* ex1Hl;
    const char* ex1Align;
    const char* ex2Word;
    const char* ex2Phonetic;
    const char* ex2Meaning;
    const char* ex3Word;
    const char* ex3Phonetic;
    const char* ex3Meaning;
};

const PromptExampleRow* matchPromptExampleRow(const std::string& targetLang) {
    static constexpr PromptExampleRow kZhHant{
        "reverses", "resilient", "rɪˈzɪliənt", "", "", "有韌性的；堅韌的（此處指面對挫折依然堅強）",
        "She remained [[resilient]] despite the setback.", "儘管遭遇挫折，她依然保持[[堅韌]]。", "堅韌",
        "[{\"s\":\"She\",\"t\":\"她\"},{\"s\":\"remained\",\"t\":\"依然保持\"},{\"s\":\"resilient\",\"t\":\"堅韌\"},{\"s\":\"despite\",\"t\":\"儘管遭遇\"},{\"s\":\"setback\",\"t\":\"挫折\"}]",
        "Play", "pleɪ", "開始遊戲（遊戲主選單中用於啟動遊戲的按鈕）",
        "Play", "pleɪ", "播放（音樂播放器中的播放控制按鈕）"
    };
    static constexpr PromptExampleRow kZhHans{
        "reverses", "resilient", "rɪˈzɪliənt", "", "", "有韧性的；坚韧的（此处指面对挫折依然坚强）",
        "She remained [[resilient]] despite the setback.", "尽管遭遇挫折，她依然保持[[坚韧]]。", "坚韧",
        "[{\"s\":\"She\",\"t\":\"她\"},{\"s\":\"remained\",\"t\":\"依然保持\"},{\"s\":\"resilient\",\"t\":\"坚韧\"},{\"s\":\"despite\",\"t\":\"尽管遭遇\"},{\"s\":\"setback\",\"t\":\"挫折\"}]",
        "Play", "pleɪ", "开始游戏（游戏主菜单中用于启动游戏的按钮）",
        "Play", "pleɪ", "播放（音乐播放器中的播放控制按钮）"
    };
    static constexpr PromptExampleRow kTr{
        "changes", "resilient", "rɪˈzɪliənt", "", "", "dirençli; zorluklara karşı dayanıklı",
        "She remained [[resilient]] despite the setback.", "Aksiliğe rağmen [[dirençli]] kaldı.", "dirençli",
        "[{\"s\":\"She remained\",\"t\":\"kaldı\"},{\"s\":\"resilient\",\"t\":\"dirençli\"},{\"s\":\"despite\",\"t\":\"rağmen\"},{\"s\":\"setback\",\"t\":\"Aksiliğe\"}]",
        "Play", "pleɪ", "Oyunu Başlat (oyun ana menüsündeki başlatma düğmesi)",
        "Play", "pleɪ", "Oynat (müzik çalardaki oynatma düğmesi)"
    };
    static constexpr PromptExampleRow kEn{
        "changes", "dayanıklı", "dajanɯkˈɫɯ", "", "adj. durable; resilient; sturdy", "resilient; able to withstand or recover quickly from difficulties",
        "Zorluklara rağmen oldukça [[dayanıklı]] kaldı.", "Despite the difficulties, she remained quite [[resilient]].", "resilient",
        "[{\"s\":\"Zorluklara\",\"t\":\"difficulties\"},{\"s\":\"rağmen\",\"t\":\"Despite\"},{\"s\":\"oldukça\",\"t\":\"quite\"},{\"s\":\"dayanıklı\",\"t\":\"resilient\"},{\"s\":\"kaldı\",\"t\":\"she remained\"}]",
        "Oyna", "ojˈna", "Start Game (main menu button to launch the game)",
        "Oynat", "ojˈnat", "Play (playback control button in a music/media player)"
    };

    std::string low = toLowerAscii(targetLang);
    if (low.find("traditional") != std::string::npos || low == "zh-hant" || low == "zh-tw") return &kZhHant;
    if (low.find("chinese") != std::string::npos || low == "zh" || low == "zh-hans" || low == "zh-cn") return &kZhHans;
    if (low.find("turkish") != std::string::npos || low == "tr") return &kTr;
    if (low.find("english") != std::string::npos || low == "en") return &kEn;
    return nullptr;
}

std::string formatExample1Json(const PromptExampleRow& r, bool withInSentence,
                               bool includePhonetic = true, bool includeAlign = true,
                               bool includeTypoOf = true) {
    const char* exLang = hasTurkishSpecificChars(r.ex1Word) ? "tr" : "en";
    std::string out = std::string("{\"word\":\"") + r.ex1Word +
        "\",\"lang\":\"" + exLang +
        (includeTypoOf ? "\",\"typo_of\":\"\"" : "\"") +
        ",\"phonetic\":\"" + (includePhonetic ? r.ex1Phonetic : "") +
        "\",\"lemma\":\"" + (includePhonetic ? r.ex1Lemma : "") +
        "\",\"dict_def\":\"" + (includePhonetic ? r.ex1DictDef : "") +
        "\",\"context_meaning\":\"" + r.ex1Meaning +
        (withInSentence ? "\",\"in_sentence\":true,\"sentence\":\"" : "\",\"sentence\":\"") +
        r.ex1Sent + "\",\"translation\":\"" + r.ex1Trans +
        "\",\"highlight_in_translation\":\"" + r.ex1Hl + "\"";
    if (includeAlign) out += std::string(",\"alignments\":") + r.ex1Align;
    out.push_back('}');
    return out;
}

std::string formatStandaloneExampleJson(const char* word, const char* phonetic, const char* meaning,
                                        bool includeAlign = true, bool includeTypoOf = true) {
    const char* exLang = (std::strcmp(word, "Oyna") == 0 || std::strcmp(word, "Oynat") == 0) ? "tr" : "en";
    return std::string("{\"word\":\"") + word + "\",\"lang\":\"" + exLang +
           (includeTypoOf ? "\",\"typo_of\":\"\",\"phonetic\":\"" : "\",\"phonetic\":\"") + phonetic +
           "\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"" + meaning +
           "\",\"in_sentence\":false,\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\"" +
           (includeAlign ? ",\"alignments\":[]" : "") + "}";
}

const char* kThreePanelLayout =
    "The screenshot has 3 panels: (1) the top panel shows surrounding screen/UI context with a hollow red ring + vertical ticks at the cursor, "
    "(2) the bottom-left panel is an unoccluded magnified close-up strip of the cursor line with top/bottom red arrows pointing to cursor X, and "
    "(3) the bottom-right red-framed square is a clean unoccluded close-up centered directly on the exact hovered character/word (with tiny border ticks pointing to the cursor). ";

const char* kVisionWordReadRule =
    "ALWAYS read exact characters directly from the bottom-right red-framed close-up and bottom-left magnified strip FIRST before consulting any Fast OCR hint. "
    "In unspaced CJK/Japanese lines where the close-up shows multiple characters, lock strictly onto the exact character aligned with the red border ticks, top/bottom red arrows, and hollow red ring center (expand to a multi-character compound ONLY when that exact cursor character belongs to that compound — NEVER pick an adjacent word to the left or right of the cursor markers). "
    "Trust unoccluded pixels and sentence sense over any Fast OCR hint, and correct `word` whenever pixels differ. "
    "If a Local pixel-stroke glyph match is provided and fits the close-up pixels and context, use that exact character (never substitute a more common look-alike). "
    "Extract the complete lexical word or natural compound at the cursor in its native script and capitalization — use the wider bottom-left strip so long words are never clipped, preserve all diacritics, detach only grammatical particles/clitics/punctuation when dictionaries index the stem without clipping root characters, ignore surrounding code/math operators, join hyphenated line-wraps, never mistake the red ring for 'O'/'0', and set `word`=\"\" if no readable word is at the cursor.";

const char* kHoverTypoFieldRule =
    "`typo_of`: leave \"\" by default; ONLY when the offline dictionary has NO entry AND the visible token is clearly a spelling typo of a standard dictionary word with no other valid explanation (e.g. \"recieve\"->\"receive\", even if capitalized; NEVER for real proper nouns, names, brands, slang, codes/acronyms, or OCR misreads), set `word` to the corrected spelling, set `typo_of` to the misspelled surface token, and write `phonetic`/`lemma`/`dict_def`/`context_meaning` purely for the corrected standard word as a normal lookup (keep the screen's verbatim token wrapped in [[...]] in `sentence`).";

const char* kSearchTypoFieldRule =
    "`typo_of`: leave \"\" by default; ONLY when the offline dictionary has NO entry AND the queried word is clearly a spelling typo of a standard dictionary word with no other valid explanation (e.g. \"recieve\"->\"receive\", even if capitalized; NEVER for real proper nouns, names, brands, slang, or technical codes), set `word` to the corrected standard spelling, set `typo_of` to the misspelled input, and generate ALL remaining fields (`phonetic`, `lemma`, `dict_def`, `context_meaning`, example `sentence` wrapping `[[corrected word]]`, `translation`, `alignments`) purely for the corrected word as a normal dictionary lookup — NEVER write the misspelled token in `sentence` or explain it as if it were a real word.";

} // namespace

std::string formatScreenContextForPrompt(const ScreenContext* screenCtx,
                                         const std::vector<std::string>& nearbyUiTexts) {
    std::string out;
    if (screenCtx && !screenCtx->empty()) {
        out += "Screen context: ";
        if (screenCtx->surfaceKind == "desktop") out += "Windows Desktop (explorer.exe)";
        else if (screenCtx->surfaceKind == "taskbar") out += "Windows Taskbar (explorer.exe)";
        else {
            out += (screenCtx->surfaceKind == "fullscreen") ? "Fullscreen app" : "App window";
            if (!screenCtx->windowTitle.empty()) out += " title=\"" + screenCtx->windowTitle + "\"";
            if (!screenCtx->processName.empty()) out += " (process: " + screenCtx->processName + ")";
        }
    }
    if (!nearbyUiTexts.empty()) {
        std::string joined;
        for (const auto& s : nearbyUiTexts) {
            std::string t = trimAscii(s);
            if (t.empty()) continue;
            if (!joined.empty()) joined += " | ";
            if (joined.size() + t.size() > 240) break;
            joined += t;
        }
        if (!joined.empty()) {
            if (!out.empty()) out += "\n";
            out += "Background screen text (for context_meaning ONLY — NOT part of the hovered sentence): " + joined;
        }
    }
    return out;
}

namespace ai_detail {

std::string buildPromptExamplesForHover(const std::string& targetLang, bool includeAlignments) {
    if (const auto* r = matchPromptExampleRow(targetLang)) {
        if (!includeAlignments) {
            return "Ex1 (sentence): " + formatExample1Json(*r, true, true, false) + "\n"
                   "Ex2 (UI button): " + formatStandaloneExampleJson(r->ex2Word, r->ex2Phonetic, r->ex2Meaning, false);
        }
        return std::string("Example 1 (word inside a sentence — note [[...]] highlights ONLY the target word's translation, even when word order ") +
               r->orderVerb + ", and `alignments` maps every meaningful word/minimal phrase 1-to-1):\n" +
               formatExample1Json(*r, true, true, true) + "\n"
               "Example 2 (game main menu button — NOT in a sentence):\n" +
               formatStandaloneExampleJson(r->ex2Word, r->ex2Phonetic, r->ex2Meaning, true) + "\n"
               "Example 3 (music/media app button — NOT in a sentence):\n" +
               formatStandaloneExampleJson(r->ex3Word, r->ex3Phonetic, r->ex3Meaning, true);
    }
    return "Example 1 (word inside a sentence):\n"
           "{\"word\":\"<exact source word>\",\"lang\":\"<2-letter ISO code of source word/sentence, e.g. en/ja/ko/zh/fr/de/es/tr/ru/ar>\",\"typo_of\":\"\",\"phonetic\":\"<tone-marked Pinyin / Kana+IPA / standard IPA>\",\"lemma\":\"<base form if inflected, else empty>\",\"dict_def\":\"<concise POS+def in " + targetLang + " only if offline dict missing, else empty>\",\"context_meaning\":\"<concise 1-line contextual meaning in " + targetLang + ">\",\"in_sentence\":true,"
           "\"sentence\":\"<complete source sentence with [[exact hovered word]]>\",\"translation\":\"<natural translation in " + targetLang + " with [[translated target phrase ONLY]], or empty if sentence is already in " + targetLang + ">\","
           "\"highlight_in_translation\":\"<verbatim translated target phrase without brackets, or empty if no translation>\"" +
           (includeAlignments ? ",\"alignments\":[{\"s\":\"<verbatim source word/minimal phrase>\",\"t\":\"<verbatim translated word/minimal phrase>\"}]" : "") + "}\n"
           "Example 2 (standalone UI/game/desktop label — NOT in a sentence):\n"
           "{\"word\":\"<exact source word>\",\"lang\":\"<2-letter ISO code>\",\"typo_of\":\"\",\"phonetic\":\"<pronunciation>\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"<domain-specific meaning in " + targetLang + " based on the visual scene and app UI>\",\"in_sentence\":false,"
           "\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\"" +
           (includeAlignments ? ",\"alignments\":[]" : "") + "}";
}

std::string buildPromptExampleJson(const std::string& targetLang) {
    if (const auto* r = matchPromptExampleRow(targetLang)) return formatExample1Json(*r, false);
    return "{\"word\":\"<exact source word>\",\"lang\":\"<2-letter ISO code>\",\"typo_of\":\"\",\"phonetic\":\"<tone-marked Pinyin / Kana+IPA / standard IPA>\",\"lemma\":\"<base form if inflected, else empty>\",\"dict_def\":\"<concise POS+def in " + targetLang + " only if offline dict missing, else empty>\",\"context_meaning\":\"<concise 1-line contextual meaning in " + targetLang + ">\","
           "\"sentence\":\"<complete source sentence with [[exact target word]]>\",\"translation\":\"<natural translation in " + targetLang + " with [[translated target phrase ONLY]]>\","
           "\"highlight_in_translation\":\"<verbatim translated target phrase without brackets>\","
           "\"alignments\":[{\"s\":\"<verbatim source word/minimal phrase>\",\"t\":\"<verbatim translated word/minimal phrase>\"}]}";
}

bool isDigitCorruptedOcrToken(const std::string& rawToken, const std::string& cleanWord) {
    if (rawToken.empty() || cleanWord.empty()) return false;
    size_t l = 0, r = rawToken.size();
    while (l < r && static_cast<unsigned char>(rawToken[l]) < 0x80 &&
           !isAsciiAlpha(rawToken[l]) && !(rawToken[l] >= '0' && rawToken[l] <= '9')) ++l;
    while (r > l && static_cast<unsigned char>(rawToken[r - 1]) < 0x80 &&
           !isAsciiAlpha(rawToken[r - 1]) && !(rawToken[r - 1] >= '0' && rawToken[r - 1] <= '9')) --r;
    if (r <= l) return false;
    const std::string core = rawToken.substr(l, r - l);
    if (core.size() > cleanWord.size()) {
        for (size_t i = 0; i < core.size(); ++i) {
            if (core[i] >= '0' && core[i] <= '9' &&
                i > 0 && isAsciiAlpha(core[i - 1]) &&
                i + 1 < core.size() && isAsciiAlpha(core[i + 1])) {
                return true;
            }
        }
    }
    return false;
}

bool shouldEnableTypoPrompt(const DictEntry* initialDict, const std::string& word,
                            const std::string& rawToken,
                            const std::string& sentenceContext) {
    // Offer spelling-typo correction on plain alphabetic Latin tokens when the offline dictionary missed
    // OR only matched an ALL-CAPS acronym for a lowercase surface word (e.g. lowercase "teh" -> "TEH", "adn" -> "ADN").
    const bool onlyAcronymCollision = initialDict && isLowercaseMatchedOnlyByAllCapsAcronym(word, *initialDict);
    if (!initialDict || (initialDict->found && !onlyAcronymCollision)) return false;
    const std::string clean = trimAscii(word);
    if (clean.empty() || isDigitCorruptedOcrToken(rawToken, clean)) return false;

    bool hasLower = false, hasInternalUpper = false;
    size_t cpIdx = 0;
    for (size_t pos = 0; pos < clean.size(); ++cpIdx) {
        uint32_t cp = decodeUtf8Codepoint(clean, pos);
        if ((cp >= '0' && cp <= '9') || cp == '-' || cp == '_' || cp == '/' || cp == '\\' || cp == '@') return false;
        if (cp >= 'a' && cp <= 'z') hasLower = true;
        if (cpIdx > 0 && cp >= 'A' && cp <= 'Z') hasInternalUpper = true;
    }
    if (hasLower && hasInternalUpper) return false;

    const ScriptCounts sc = countScriptsUtf8(clean);
    if (!(sc.latin >= 3 && sc.latin == sc.total())) return false;

    // Never prompt English spelling-typo repair when the token sits inside a non-English Latin-script sentence
    // (e.g. Spanish "espectacular" inside "Acabamos de lanzarlo hoy y la respuesta de la comunidad ha sido espectacular.").
    if (!sentenceContext.empty()) {
        const ScriptCounts ctxSc = countScriptsUtf8(sentenceContext);
        if (ctxSc.latin >= 24 && ctxSc.latin * 4 >= ctxSc.total() * 3 &&
            !sentenceMatchesTargetLanguage(sentenceContext, "English")) {
            return false;
        }
    }
    return true;
}

std::string buildLocalHoverSystemPrompt(const std::string& targetLang,
                                        bool hasImage,
                                        const std::string& sourceHintLine,
                                        bool enableTypoCheck,
                                        bool showPhoneticInExample) {
    const auto* r = matchPromptExampleRow(targetLang);
    PromptExampleRow localExRow{};
    if (r) {
        localExRow = *r;
        if (showPhoneticInExample && std::strlen(localExRow.ex1DictDef) == 0) {
            const std::string lowT = toLowerAscii(targetLang);
            if (lowT.find("traditional") != std::string::npos || lowT == "zh-hant" || lowT == "zh-tw") {
                localExRow.ex1DictDef = "adj. \xE6\x9C\x89\xE9\x9F\x8C\xE6\x80\xA7\xE7\x9A\x84\xEF\xBC\x9B\xE5\xA0\x85\xE9\x9F\x8C\xE7\x9A\x84";
            } else if (isChineseTargetLanguage(targetLang)) {
                localExRow.ex1DictDef = "adj. \xE6\x9C\x89\xE9\x9F\xA7\xE6\x80\xA7\xE7\x9A\x84\xEF\xBC\x9B\xE5\x9D\x9A\xE9\x9F\xA7\xE7\x9A\x84";
            } else if (lowT.find("turkish") != std::string::npos || lowT == "tr") {
                localExRow.ex1DictDef = "adj. diren\xC3\xA7li; dayan\xC4\xB1kl\xC4\xB1";
            } else {
                localExRow.ex1DictDef = "adj. durable; resilient";
            }
        }
    }
    std::string ex = r
        ? formatExample1Json(localExRow, true, showPhoneticInExample, /*includeAlign=*/false, enableTypoCheck)
        : (std::string("{\"word\":\"resilient\",\"lang\":\"en\"") + (enableTypoCheck ? ",\"typo_of\":\"\"" : "") +
           ",\"phonetic\":\"" + (showPhoneticInExample ? "r\xC9\xAA\xCB\x88z\xC9\xAAli\xC9\x99nt" : "") +
           "\",\"lemma\":\"\",\"dict_def\":\"" + (showPhoneticInExample ? ("<concise POS+def in " + targetLang + ">") : "") + "\","
           "\"context_meaning\":\"<concise meaning in " + targetLang + ">\",\"in_sentence\":true,"
           "\"sentence\":\"She remained [[resilient]] despite the setback.\","
           "\"translation\":\"<natural " + targetLang + " translation with [[target phrase ONLY]], or empty if already in " + targetLang + ">\",\"highlight_in_translation\":\"<target phrase>\"}");

    std::string exStandalone = r
        ? formatStandaloneExampleJson(r->ex2Word, showPhoneticInExample ? r->ex2Phonetic : "", r->ex2Meaning,
                                      /*includeAlign=*/false, enableTypoCheck)
        : (std::string("{\"word\":\"Play\",\"lang\":\"en\"") + (enableTypoCheck ? ",\"typo_of\":\"\"" : "") +
           ",\"phonetic\":\"\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"<domain-specific meaning in " +
           targetLang + ">\",\"in_sentence\":false,\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\"}");

    if (!hasImage && enableTypoCheck) {
        const bool zhTarget = isChineseTargetLanguage(targetLang);
        return "You are a fast, precise multilingual hover dictionary. "
               "Output ONLY valid minified JSON with keys in order: context_meaning, typo_of, word, lang, phonetic, lemma, dict_def, in_sentence, sentence, translation, highlight_in_translation.\n"
               "Rules:\n"
               "1) context_meaning: ultra-concise 1-line " + targetLang + " meaning of the hovered token in THIS exact scene/sentence (no filler).\n"
               "2) typo_of, word & lang: This token is missing from the offline dictionary. Based on your `context_meaning`, if it is a spelling typo, misspelling, or phonetic distortion of an orthographically close standard dictionary word (even if capitalized when shouted or at a clause start inside CJK/chat), set `typo_of` to the screen's misspelled token and set `word` to that corrected standard lowercase spelling; ONLY if it is genuinely a distinct proper noun, person/brand/project name, or foreign term, set `typo_of`=\"\" and keep `word` as-is. Set `lang` to the 2-letter ISO language code of `word` in context (e.g. \"en\", \"fr\", \"de\", \"es\", \"tr\").\n"
               "3) phonetic, lemma, dict_def: fill `phonetic` (Unicode tone-marked Pinyin for Chinese, standard IPA otherwise), `lemma` (base word ONLY if inflected, else \"\"), and 1 concise POS+meaning `dict_def` in " + targetLang + " for your final `word`.\n"
               "4) If the word at `[[...]]` on `[CUR]` is inside a real sentence: set in_sentence=true; `sentence` MUST come STRICTLY from the `[CUR]` block (NEVER borrow a sentence from Background screen text or unrelated blocks even if the same word appears there) and keep the EXACT ORIGINAL source-language sentence verbatim (NEVER translate `sentence`), trimming unrelated headings/UI noise and any leading chat/live-stream speaker nickname, username, badge, or timestamp (even when on the same line with NO colon, unless the hovered word itself is in the nickname), and wrapping ONLY the screen's hovered surface token in [[...]]. "
               "If `sentence` is already in " + targetLang + ", leave `translation`=\"\" and `highlight_in_translation`=\"\". "
               "Otherwise `translation` MUST be a complete, natural, non-empty " + targetLang + " translation of `sentence` (NEVER leave `translation` empty!) wrapping ONLY the target word's counterpart in [[...]], and `highlight_in_translation` is that exact translated substring without brackets.\n"
               "5) If standalone UI button/menu/tab/icon/heading/banner (NOT a sentence): set in_sentence=false, sentence=\"\", translation=\"\", highlight_in_translation=\"\".\n"
               "Example 1 (real proper noun / project / name -> `typo_of`=\"\", keep `word`): "
               "{\"context_meaning\":\"" + std::string(zhTarget ? "\xE7\xA7\x91\xE6\x8A\x80\xE9\xA1\xB9\xE7\x9B\xAE/\xE5\x93\x81\xE7\x89\x8C\xE5\x90\x8D\xE7\xA7\xB0" : "project or brand name") + "\","
               "\"typo_of\":\"\",\"word\":\"NovaTech\",\"lang\":\"en\",\"phonetic\":\"\",\"lemma\":\"\",\"dict_def\":\"\","
               "\"in_sentence\":true,\"sentence\":\"Built on open-source [[NovaTech]].\",\"translation\":\"" +
               std::string(zhTarget ? "\xE5\x9F\xBA\xE4\xBA\x8E\xE5\xBC\x80\xE6\xBA\x90\xE7\x9A\x84 [[NovaTech]]\xE3\x80\x82" : "") +
               "\",\"highlight_in_translation\":\"" + std::string(zhTarget ? "NovaTech" : "") + "\"}\n"
               "Example 2 (spelling typo in context -> `typo_of`=surface token, `word`=corrected standard word): "
               "{\"context_meaning\":\"" + std::string(zhTarget ? "\xE6\x94\xB6\xE5\x88\xB0" : "receive; get") + "\","
               "\"typo_of\":\"Recieve\",\"word\":\"receive\",\"lang\":\"en\",\"phonetic\":\"r\xC9\xAA\xCB\x88si\xCB\x90v\",\"lemma\":\"\","
               "\"dict_def\":\"" + std::string(zhTarget ? "v. \xE6\x94\xB6\xE5\x88\xB0\xEF\xBC\x9B\xE6\x8E\xA5\xE6\x94\xB6" : "v. get or be given") + "\","
               "\"in_sentence\":true,\"sentence\":\"Did you [[Recieve]] the file?\",\"translation\":\"" +
               std::string(zhTarget ? "\xE4\xBD\xA0[[\xE6\x94\xB6\xE5\x88\xB0]]\xE6\x96\x87\xE4\xBB\xB6\xE4\xBA\x86\xE5\x90\x97\xEF\xBC\x9F" : "") +
               "\",\"highlight_in_translation\":\"" + std::string(zhTarget ? "\xE6\x94\xB6\xE5\x88\xB0" : "") + "\"}";
    }

    const std::string keyOrder = enableTypoCheck
        ? "word, lang, typo_of, phonetic, lemma, dict_def, context_meaning, in_sentence, sentence, translation, highlight_in_translation."
        : "word, lang, phonetic, lemma, dict_def, context_meaning, in_sentence, sentence, translation, highlight_in_translation.";

    std::string p;
    if (hasImage) {
        p = "You are a fast, precise multilingual visual hover dictionary. "
            "The screenshot has 3 panels: top=screen context with hollow red ring at cursor, "
            "bottom-left=magnified cursor line with red border arrows, bottom-right=red-framed close-up of the hovered word/glyph. " +
            sourceHintLine + "\n"
            "Output ONLY valid minified JSON with keys in order: " + keyOrder + "\n"
            "Rules:\n";
        if (enableTypoCheck) {
            p += "1) word & typo_of: Read exact characters from the close-up and magnified line strip FIRST (trust pixels over any OCR hint; preserve diacritics and native capitalization; extract the complete lexical word/compound, detaching only grammatical particles/clitics when dictionaries index the stem; \"\" if blank). "
                 "Leave typo_of=\"\" by default; ONLY when the offline dictionary has NO entry AND the visible token is unmistakably a spelling typo in the SAME script (never proper nouns, slang, technical codes, or OCR misreads), set `word` to the corrected spelling and `typo_of` to the misspelled token.\n";
        } else {
            p += "1) word: Read exact characters from the close-up and magnified line strip FIRST (trust pixels over any OCR hint; preserve diacritics and native capitalization; extract the complete lexical word/compound around the cursor, detaching only grammatical particles/clitics when dictionaries index the stem without clipping root characters; \"\" if blank).\n";
        }
    } else {
        p = "You are a fast, precise multilingual hover dictionary. "
            "Output ONLY valid minified JSON with keys in order: " + keyOrder + "\n"
            "Rules:\n"
            "1) word: Exact lexical headword or natural compound at `[[...]]` in its native script and capitalization (expand partial unspaced spans to the full lexical compound; detach attached grammatical particles or elided proclitics when dictionaries index the stem; repair obvious OCR character/diacritic errors in context; NEVER downgrade capitalized nouns/proper nouns to lowercase or claim a valid word is a typo).\n";
    }
    const std::string sentScopeRule = hasImage
        ? "Use the wider top panel and Background screen text ONLY to understand `context_meaning`. Decide `in_sentence` and extract `sentence` STRICTLY from the visual text block physically at the red ring / bottom-left magnified strip — NEVER borrow a sentence from elsewhere in the top panel or Background screen text even if the same word appears there. "
        : "Extract ONLY the single complete sentence containing `[[...]]` on `[CUR]`, joining any wrapped `[above]`/`[below]` lines that belong to that same sentence from its grammatical start to its grammatical end while discarding adjacent sentences (even on `[CUR]`) — use Background screen text ONLY for `context_meaning`, and NEVER borrow a sentence from another block or paragraph even if the same word appears there. ";
    p += "2) lang, phonetic, lemma, dict_def: Set `lang` to the true 2-letter ISO-639-1 code of `word` in THIS sentence (e.g. \"tr\", \"fr\", \"de\", \"es\", \"ko\", \"th\", \"ru\", \"ar\", \"ja\" — NEVER default non-English Latin languages to \"en\"). "
         "Leave phonetic, lemma, and dict_def as \"\" ONLY if the offline dictionary already covers your exact final `word`; otherwise fill genuine `phonetic` (Unicode tone-marked Pinyin for Chinese, Hiragana/IPA for Japanese, standard IPA of `lang` without slashes for all others — NEVER echo raw spelling or use English IPA for non-English words), `lemma` (base form in the SAME script ONLY if inflected, else \"\"), and 1 concise lowercase-POS `dict_def` (`n.`, `v.`, `adj.`, `adv.`) whose definition is translated STRICTLY into " + targetLang + " (NEVER write the definition in the source language or repeat `word`).\n"
         "3) context_meaning: Ultra-concise 1-line meaning of `word` translated STRICTLY into " + targetLang + " grounded in THIS exact scene/sentence (NEVER write `context_meaning` in the source language).\n"
         "4) sentence & translation: " + sentScopeRule + "If the hovered text itself is inside a real sentence, set in_sentence=true. Keep ONLY that single complete source sentence VERBATIM in its original language — join ALL wrapped and unpunctuated continuation lines through its grammatical end, strip unrelated headings, social-media author/@handle/time headers, engagement stats, UI/translation links, and leading chat speaker handles (even with no colon), and wrap ONLY the hovered surface span in `[[...]]` WITHOUT deleting any attached particles/suffixes and WITHOUT adding spaces outside `[[...]]` (use `[[...]]`, never `[...]`). "
         "If `sentence` is already in " + targetLang + ", leave `translation`=\"\" and `highlight_in_translation`=\"\". "
         "Otherwise `translation` MUST be a 100% complete, natural " + targetLang + " translation with ZERO untranslated source words/grammar and ZERO stray English words (keep proper nouns/code/math verbatim), wrapping ONLY the exact counterpart of the hovered word (matching `context_meaning`) in `[[...]]`, and copy it without brackets to `highlight_in_translation`.\n"
         "5) If the hovered text at the cursor is a standalone graphic/banner, logo, title/heading, UI button, menu item, tab, or icon (NOT a sentence): set in_sentence=false, sentence=\"\", translation=\"\", highlight_in_translation=\"\".\n"
         "Ex1 (sentence): " + ex + "\n"
         "Ex2 (standalone): " + exStandalone;
    return p;
}

std::string buildSentenceCleanupPromptRule(bool hasImage) {
    if (hasImage) {
        return "Sentence boundary & cursor anchoring: use the wider top panel and Background screen text ONLY for `context_meaning`, and decide `in_sentence`/`sentence` STRICTLY from the visual text block physically at the red ring / bottom-left magnified strip (NEVER borrow a sentence from elsewhere on screen even if the same word repeats there). Isolate ONLY the single complete source sentence or spoken chat message containing that hovered `[[word]]` into `sentence`, joining wrapped continuation lines through their grammatical end while discarding adjacent headings, author/@handle/timestamp headers, engagement stats, UI/translation links, and leading chat/stream speaker handles/badges/timestamps (identified by visual styling or grammar, even with no colon) unless the cursor is on that handle. Keep all original words and attached particles verbatim without injecting extra spaces outside `[[...]]`.";
    }
    return "Sentence boundary & spatial anchoring: nearby lines around `[CUR]` (with `[[...]]` at the cursor) carry layout cues (`[above/below/same-row gap=...em, same-col/indented/outdented, small/large]`). "
           "Use Background screen text ONLY for `context_meaning`; isolate ONLY the single complete sentence containing `[[...]]` on `[CUR]`, joining wrapped `[above]`/`[below]` lines belonging to that same sentence from its grammatical start to its grammatical end (NEVER jump to another block even if the same word repeats there), discarding other sentences (even on `[CUR]`), headers, `@handles`, timestamps, engagement counts, UI/translation links, ruby/gloss lines (`small`), and leading chat/stream speaker handles (even with no colon) unless the cursor is on that handle. "
           "Judge whether `word` at `[CUR]` sits inside a real sentence/clause/spoken utterance (`in_sentence`: true) or a standalone graphic/banner, UI control, heading, or tag (`in_sentence`: false). Keep all original words and attached particles verbatim without deleting particles or injecting extra spaces outside `[[...]]`.";
}

std::string buildAlignmentPromptRule(bool withInSentence) {
    std::string rule =
        "Also populate `alignments`: an array of {\"s\":\"<exact verbatim content word/minimal compound from sentence>\",\"t\":\"<exact verbatim counterpart from translation>\"} pairs in left-to-right order of `sentence` covering EVERY meaningful content word (up to 60 pairs). "
        "Prefer single-word pairs (split modifiers, nouns, verbs separately); group 2-3 words ONLY for an indivisible compound/idiom and never bundle a clause. "
        "Skip omitted articles, copulas, and bare grammatical particles with no standalone counterpart, match each word by true meaning even when clauses reverse order, and never map a word to punctuation or whitespace. "
        "Emit a separate pair for EACH occurrence of a repeated word in left-to-right order. "
        "If one source word maps to a split/discontinuous frame in the translation, emit two pairs sharing `s`";
    if (withInSentence) rule += "; return [] when `in_sentence` is false";
    rule += ".";
    return rule;
}

std::string buildDictGapPromptRule(const std::string& targetLang) {
    return "Dictionary gap-fill fields: "
           "`phonetic`: exact pronunciation of `word` — for Chinese ALWAYS use Hanyu Pinyin with Unicode tone marks (e.g. \"shén jīng wǎng luò\", \"lǚ xíng\", NEVER tone numbers like shen2); "
           "for Japanese use Hiragana reading + IPA when kanji is present (e.g. \"にほんご /ɲihoŋɡo/\") or IPA for pure kana; "
           "for English and all other languages (Turkish, French, German, Spanish, Russian, Arabic, Korean, etc.) use standard IPA of `word` without outer slashes (e.g. \"rɪˈzɪliənt\", \"alɡoɾitmaˈlaɾɯ\", \"ʁe.zi.ljɑ̃\", \"k͈ot̚\" — NEVER plain Romanization); "
           "set \"\" ONLY for unpronounceable alphanumeric codes/IDs/symbols (e.g. \"iGluSnFR3\", \"pAAV9\", \"0xFF\"). "
           "`lemma`: base/dictionary form ONLY if `word` is an inflected or conjugated form (e.g. \"algoritmaları\"->\"algoritma\", \"running\"->\"run\", \"食べました\"->\"食べる\"), else \"\". "
           "`dict_def`: ONLY when the offline dictionary is missing definitions for `word` (or you corrected `word` to a different term), give 1-2 ultra-concise lexical definition lines in " + targetLang +
           " with standard English POS prefix(es) (`n.`, `v.`, `adj.`, `adv.`, `prep.`, `int.`, `phr.`) separated by \\n (e.g. \"n. 神经网络；人工神经网络\" or \"adj. durable; resilient\" — NEVER localized POS tags like \"[名词]\" or \"代词+名词：\"); otherwise set \"\" (also set \"\" for codes/proper nouns already fully explained by `context_meaning`).";
}

std::string formatDictGapHintForPrompt(const DictEntry* initialDict, const std::string& word,
                                       bool ocrLowConfidence, bool isStandaloneSearch,
                                       const std::string& rawToken) {
    if (!initialDict) {
        return "Dictionary fields: fill phonetic, lemma (only if inflected), and concise dict_def for the exact word you read.";
    }
    auto formatSugClause = [&]() -> std::string {
        if (!initialDict || initialDict->spellingSuggestions.empty()) return {};
        std::string s = " (orthographically close dictionary word(s): ";
        for (size_t i = 0; i < initialDict->spellingSuggestions.size(); ++i) {
            if (i > 0) s += ", ";
            s += "\"" + initialDict->spellingSuggestions[i] + "\"";
        }
        s += ")";
        return s;
    };
    if (!initialDict->found || (initialDict->senses.empty() && initialDict->rawFallback.empty())) {
        if (!shouldEnableTypoPrompt(initialDict, word, rawToken)) {
            return "Offline dictionary has no entry for this term — fill phonetic, lemma (only if inflected), and concise dict_def.";
        }
        const std::string sugClause = formatSugClause();
        if (isStandaloneSearch) {
            return "Offline dictionary status: missing entry" + sugClause + " — fill phonetic, lemma (if inflected), and concise dict_def. "
                   "ONLY if the queried word is clearly a spelling typo of a standard dictionary word with no other valid explanation (even if capitalized; never real proper nouns, names, brands, slang, or technical codes/acronyms), set \"word\" to the corrected standard spelling, set \"typo_of\" to the misspelled input, and write ALL remaining fields (phonetic, lemma, dict_def, context_meaning, example sentence wrapping [[corrected word]], translation, alignments) purely for the corrected word as a normal dictionary lookup — NEVER keep the misspelled token in the example sentence or pretend it is a real word; otherwise leave \"typo_of\":\"\".";
        }
        return "Offline dictionary status: missing entry for \"" + word + "\"" + sugClause + " — fill phonetic, lemma (base word ONLY if inflected, else \"\"), and concise dict_def. "
               "If \"" + word + "\" in this sentence refers to a close standard dictionary word (via typo, misspelling, or phonetic spelling, even if capitalized), you MUST set \"word\" to that standard dictionary spelling and \"typo_of\" to \"" + word + "\", and write phonetic/dict_def/context_meaning directly for that standard word (NEVER keep \"" + word + "\" in \"word\" while giving another word's IPA/definition or noting a spelling error in context_meaning; keep the screen's verbatim token wrapped in [[...]] in `sentence`); keep \"typo_of\":\"\" only when \"" + word + "\" is a genuine proper noun, person/brand/project name, foreign word, or code/acronym.";
    }
    const std::string hw = !word.empty() ? word : initialDict->headword;
    if (isLowercaseMatchedOnlyByAllCapsAcronym(word, *initialDict) &&
        shouldEnableTypoPrompt(initialDict, word, rawToken)) {
        return "Offline dictionary status: only has ALL-CAPS acronym entry \"" + initialDict->headword +
               "\" for lowercase \"" + word + "\"" + formatSugClause() + " — if \"" + word +
               "\" in this context is actually a spelling typo of a standard word, set \"word\" to the corrected standard spelling, set \"typo_of\" to \"" +
               word + "\", and fill phonetic/dict_def/context_meaning for the corrected word; if it genuinely refers to the acronym, keep \"typo_of\":\"\".";
    }
    if (ocrLowConfidence) {
        return "Offline dictionary status: has entry for OCR guess \"" + hw +
               "\" ONLY — if the image shows a different word or compound, set \"word\" to the true term and fill its phonetic and concise dict_def.";
    }
    if (isMissingOrStubPhonetic(initialDict->phonetic, hw)) {
        return "Offline dictionary status: has definitions for \"" + hw +
               "\" but missing phonetic — fill phonetic (and lemma if inflected; leave dict_def=\"\" unless you correct \"word\" to a different term).";
    }
    if (isChineseHeadwordDictSource(initialDict->source, initialDict->phonetic)) {
        return "Offline dictionary status: has Chinese entry for \"" + hw +
               "\" ONLY — if this text is actually Japanese/Korean (not Chinese) OR part of a longer compound, set \"word\" to the true term and fill its phonetic and concise dict_def; otherwise leave phonetic/dict_def=\"\".";
    }
    return "Offline dictionary status: already has definitions & phonetic for \"" + hw +
           "\" (leave dict_def=\"\" unless you correct \"word\" to a different term).";
}

std::string buildMarkedOcrExcerptBlock(const OcrHit& ocrHit, double ocrRelPos) {
    if (ocrHit.fromDirectText) {
        if (!ocrHit.spatialLinesContext.empty()) {
            return ocrHit.spatialLinesContext;
        }
        if (ocrHit.hasSentenceContext && !ocrHit.sentence.empty()) {
            return wrapWordWithBrackets(ocrHit.sentence, ocrHit.word, ocrRelPos);
        }
    }
    if (!ocrHit.spatialLinesContext.empty() && !looksLikeGarbledOcrText(ocrHit.spatialLinesContext)) {
        return ocrHit.spatialLinesContext;
    }
    const std::string& rawBlock = !ocrHit.paragraphContext.empty()
        ? ocrHit.paragraphContext
        : (!ocrHit.sentenceLines.empty() ? ocrHit.sentenceLines : ocrHit.sentence);
    double blockRelPos = ocrRelPos;
    if (!ocrHit.paragraphContext.empty() && !ocrHit.sentence.empty() &&
        ocrHit.wordOffsetInSentence < ocrHit.sentence.size()) {
        std::string flatBlock = collapseSpacesUtf8(rawBlock, true);
        std::string flatSent = collapseSpacesUtf8(ocrHit.sentence, true);
        size_t sub = flatBlock.find(flatSent);
        if (sub != std::string::npos && !flatBlock.empty()) {
            double approxOff = static_cast<double>(sub) + ocrRelPos * static_cast<double>(flatSent.size());
            blockRelPos = std::clamp(approxOff / static_cast<double>(flatBlock.size()), 0.0, 1.0);
        }
    }
    const std::string wrapped = wrapWordWithBrackets(rawBlock, ocrHit.word, blockRelPos);
    if (!ocrHit.fromDirectText && wrapped.find('\n') != std::string::npos && wrapped.find("[CUR] ") == std::string::npos) {
        std::vector<std::string> lines;
        int curIdx = -1;
        size_t pos = 0;
        while (pos <= wrapped.size()) {
            size_t nl = wrapped.find('\n', pos);
            std::string ln = trimAscii((nl == std::string::npos) ? wrapped.substr(pos) : wrapped.substr(pos, nl - pos));
            if (!ln.empty()) {
                if (curIdx < 0 && ln.find("[[") != std::string::npos) {
                    curIdx = static_cast<int>(lines.size());
                }
                lines.push_back(std::move(ln));
            }
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        if (curIdx >= 0 && lines.size() >= 2) {
            std::string tagged;
            for (size_t i = 0; i < lines.size(); ++i) {
                if (i > 0) tagged.push_back('\n');
                const int rel = static_cast<int>(i) - curIdx;
                tagged += (rel < 0) ? "[above] " : (rel > 0 ? "[below] " : "[CUR] ");
                tagged += lines[i];
            }
            return tagged;
        }
    }
    return wrapped;
}

std::string buildSourceHintLine(const AppConfig& cfg) {
    return "User commonly reads " + formatSourceLanguagesForPrompt(cfg.sourceLanguages) +
           " (soft hint only — the text at the red ring may be in ANY language such as English, Chinese, Japanese, Korean, Turkish, Arabic, etc., or mixed languages, or surrounded by code/math formulas).";
}

std::string buildVisionUserPrompt(const std::string& lead,
                                  const std::string& visionScreenContextBlock,
                                  const OcrHit& ocrHit,
                                  bool ocrHasSafeSentence,
                                  const std::string& dictGapHint,
                                  bool includeOcrTextHints) {
    std::string out = lead;
    if (!visionScreenContextBlock.empty()) out += "\n" + visionScreenContextBlock;
    if (!ocrHit.visualGlyphHint.empty()) out += "\n" + ocrHit.visualGlyphHint;
    if (includeOcrTextHints && !ocrHit.word.empty() && !ocrHit.ocrContradictedByGlyphMatch) {
        if (isDigitCorruptedOcrToken(ocrHit.rawToken, ocrHit.word)) {
            out += "\nFast OCR hint (TRUNCATED at a misread accent/diacritic — read the complete accented word directly from the close-up pixels): prefix=\"" +
                   ocrHit.word + "\"";
        } else {
            out += ocrHit.isProvisionalCjkChar
                ? "\nFast OCR hint (LOW CONFIDENCE single-char CJK guess — may be a visually similar misread or incomplete compound; verify independently from the red-framed close-up pixels): word=\""
                : "\nFast OCR hint (may be wrong, truncated, or missing diacritics — always trust the magnified close-up pixels): word=\"";
            out += ocrHit.word + "\"";
        }
        if (ocrHasSafeSentence) {
            if (!ocrHit.spatialLinesContext.empty() && !looksLikeGarbledOcrText(ocrHit.spatialLinesContext)) {
                out += "\nSpatial OCR neighborhood around cursor (`[CUR]`/`[[...]]` mark the cursor occurrence — verify against the red ring & bottom-left strip and isolate ONLY that sentence):\n" +
                       ocrHit.spatialLinesContext;
            } else if (hasSuspiciousOcrSentenceBoundary(ocrHit)) {
                if (!ocrHit.paragraphContext.empty()) {
                    out += "\nRough OCR paragraph excerpt (local sentence boundary looked incomplete — isolate the FULL complete sentence containing the hovered word directly from the red ring / bottom-left strip):\n" + ocrHit.paragraphContext;
                } else {
                    out += "\nNote: local OCR truncated the sentence boundary — read the FULL complete sentence containing the hovered word directly from the red ring / bottom-left strip.";
                }
            } else {
                const std::string& draftSrc = !ocrHit.paragraphContext.empty()
                    ? ocrHit.paragraphContext
                    : (!ocrHit.sentenceLines.empty() ? ocrHit.sentenceLines : ocrHit.sentence);
                out += "\nRough OCR draft excerpt at cursor (may include attached headings, metadata, UI chrome, or adjacent lines — trim to ONLY the real sentence at the cursor):\n" + draftSrc;
            }
        } else if (ocrHit.fromDirectText && ocrHit.sentence.empty()) {
            out += "\nAccessibility context: Standalone UI button/control label (NOT inside a sentence — set in_sentence=false and leave sentence/translation empty; NEVER invent an example sentence).";
        } else if (!ocrHit.isProvisionalCjkChar) {
            const bool hasCleanSpatial = !ocrHit.spatialLinesContext.empty() && !looksLikeGarbledOcrText(ocrHit.spatialLinesContext);
            const bool hasCleanLine = !ocrHit.sentence.empty() && !looksLikeGarbledOcrText(ocrHit.sentence);
            if (hasCleanSpatial || hasCleanLine) {
                const std::string cursorBlock = hasCleanSpatial
                    ? ocrHit.spatialLinesContext
                    : ("[CUR] " + wrapWordWithBrackets(ocrHit.sentence, ocrHit.word, computeOcrWordRelPos(ocrHit)));
                out += "\nCursor line OCR (local OCR saw a short/standalone label at the cursor — set in_sentence=true ONLY if the pixels physically at the red ring / bottom-left strip form a real sentence; NEVER borrow a sentence from elsewhere in the top panel or Background screen text):\n" +
                       cursorBlock;
            }
        }
    }
    out += "\n" + dictGapHint;
    return out;
}

std::string buildVisionStage1SystemPrompt(const std::string& targetLang,
                                          const std::string& sourceHintLine,
                                          const std::string& dictGapRule) {
    return std::string("You analyze a screenshot for a visual hover dictionary. ") + kThreePanelLayout +
        sourceHintLine + " "
        "Use EVERYTHING visible in the screenshot and screen metadata — game visuals/menus/HUDs, music/video players, desktop icons/taskbar, web UI/buttons/tabs, IDE/code, surrounding labels, and window title/process — not just the isolated word. "
        "Tasks: (1) " + kVisionWordReadRule + " "
        "(2) " + dictGapRule + " " + kHoverTypoFieldRule + " "
        "(3) Write a concise 1-line `context_meaning` in " + targetLang + " giving the exact domain-specific meaning right here (e.g., differentiate a game menu button vs music player button vs desktop app icon vs web action vs prose usage). "
        "(4) Set `in_sentence` to true ONLY if the hovered word is genuinely part of a complete prose sentence, dialogue/chat line, tooltip sentence, or code/math statement (note: technical terms, acronyms, and gene/protein/vector codes inside a prose sentence STILL have `in_sentence`: true), and extract ONLY that single complete sentence into `sentence` (wrapping the hovered occurrence in [[...]]). " +
        buildSentenceCleanupPromptRule(true) + " "
        "If the word is an isolated UI label, button, menu item, tab, desktop icon, app/game title, or HUD tag (NOT in a sentence), you MUST set `\"in_sentence\":false` and `\"sentence\":\"\"` — never echo the single word or glue adjacent menu buttons into a fake sentence. "
        "Set `lang` to the 2-letter ISO language code of `word` in context (e.g. \"ja\" for Japanese even when `word` is pure Kanji, \"zh\", \"ko\", \"en\", \"fr\", \"de\", \"es\", \"tr\", \"ru\", \"ar\"). "
        "Output ONLY valid minified JSON with keys in this exact order: {\"word\":\"...\",\"lang\":\"...\",\"typo_of\":\"...\",\"phonetic\":\"...\",\"lemma\":\"...\",\"dict_def\":\"...\",\"context_meaning\":\"...\",\"in_sentence\":true/false,\"sentence\":\"...\"}";
}

std::string buildCloudHoverSystemPrompt(const std::string& targetLang,
                                        bool hasImage,
                                        const std::string& sourceHintLine,
                                        const std::string& dictGapRule,
                                        const std::string& hoverExamples,
                                        bool includeAlignments,
                                        bool compactHelium) {
    if (compactHelium && !includeAlignments) {
        if (hasImage) {
            return "Visual hover dictionary to " + targetLang + ". 3-panel image: top=context with red ring, "
                   "bottom-left=magnified line with red arrows, bottom-right=red-framed close-up on exact hovered word/glyph.\n"
                   "Trust close-up pixels over any wrong/truncated OCR hint; preserve diacritics; expand CJK/Korean compounds to the full dictionary noun/stem while detaching trailing grammatical particles (e.g. Korean 에서/은/는, Japanese particles). "
                   "Set l to true ISO-639-1 code (\"ja\" for Japanese Kanji). " + sourceHintLine + "\n"
                   "Output ONLY single-line minified JSON (no markdown, omit empty keys): "
                   "{\"w\":\"<exact word>\",\"l\":\"<iso2>\",\"y\":\"<misspelled token ONLY if clear spelling typo & offline dict missing>\",\"p\":\"<tone Pinyin/Hiragana/IPA if dict missing>\",\"b\":\"<lemma if inflected>\",\"d\":\"<1-line " + targetLang + " POS+def ONLY if dict missing>\",\"m\":\"<concise " + targetLang + " sense here>\",\"s\":\"<complete sentence with [[w]] ONLY if in real sentence; omit for UI button/menu>\",\"t\":\"<natural " + targetLang + " translation with [[counterpart]]; omit if UI or already " + targetLang + ">\"}.";
        }
        return "Hover dictionary to " + targetLang + ". Determine exact word/compound at [[...]] on [CUR] (detach grammatical particles; repair OCR glitches; set l to true ISO-639-1 code).\n"
               "Output ONLY single-line minified JSON (no markdown, omit empty keys): "
               "{\"w\":\"<exact word>\",\"l\":\"<iso2>\",\"y\":\"<misspelled token ONLY if clear spelling typo & offline dict missing>\",\"p\":\"<tone Pinyin/Hiragana/IPA if dict missing>\",\"b\":\"<lemma if inflected>\",\"d\":\"<1-line " + targetLang + " POS+def ONLY if dict missing>\",\"m\":\"<concise " + targetLang + " sense here>\",\"s\":\"<cleaned single sentence with [[w]] ONLY if in real sentence; omit for UI button/menu>\",\"t\":\"<natural " + targetLang + " translation with [[counterpart]]; omit if UI or already " + targetLang + ">\"}.";
    }
    const std::string alignSuffix = includeAlignments ? (", `alignments`=[]") : "";
    const std::string alignRule = includeAlignments ? (" " + buildAlignmentPromptRule(true)) : "";
    const std::string keyOrder = includeAlignments
        ? "word, lang, typo_of, phonetic, lemma, dict_def, context_meaning, in_sentence, sentence, translation, highlight_in_translation, alignments."
        : "word, lang, typo_of, phonetic, lemma, dict_def, context_meaning, in_sentence, sentence, translation, highlight_in_translation.";
    if (hasImage && !includeAlignments) {
        return "You are a fast, precise multilingual visual hover dictionary. " + sourceHintLine + "\n"
               "3-panel image: (1) top=screen context with hollow red ring at cursor, "
               "(2) bottom-left=magnified cursor line with red arrows, "
               "(3) bottom-right=red-framed close-up centered on the exact hovered word/glyph.\n"
               "Rules:\n"
               "1) word & lang: " + kVisionWordReadRule + " Set `lang` to the true 2-letter ISO-639-1 code of `word` in context (never default non-English Latin languages to \"en\").\n"
               "2) typo_of: \"\" by default; ONLY when offline dict is missing AND visible text is unmistakably a spelling typo of a standard word (never proper nouns, slang, codes, or OCR misreads), set `word` to the corrected spelling and `typo_of` to the misspelled token.\n"
               "3) Dict gap-fill: genuine `phonetic` of `word` (Unicode tone-marked Pinyin for Chinese, Hiragana/IPA for Japanese, standard IPA of `lang` without slashes for all others — NEVER echo raw spelling; \"\" for codes/IDs), `lemma` (base form if inflected, else \"\"), `dict_def` (1-2 concise lines STRICTLY in " + targetLang + " with lowercase standard POS prefix `n./v./adj./adv./prep./int./phr.`, ONLY if offline dict missing or word corrected, else \"\").\n"
               "4) context_meaning: concise 1-line meaning STRICTLY in " + targetLang + " grounded in THIS exact visual scene/app.\n"
               "5) Sentence & translation: Set `in_sentence`=true ONLY if hovered word sits inside a real prose/chat/code/math sentence (isolated UI buttons, menus, tabs, icons, or headings MUST set `in_sentence`=false with empty `sentence`/`translation`/`highlight_in_translation`). " +
               buildSentenceCleanupPromptRule(true) + " "
               "If `sentence` is already in " + targetLang + ", leave `translation`=\"\" and `highlight_in_translation`=\"\"; otherwise translate 100% completely and naturally into " + targetLang + " (zero untranslated common words/slang or stray English words; preserve proper nouns/math/code), wrap ONLY the exact counterpart of `[[word]]` (matching `context_meaning`; never highlight an adjacent word when word order shifts) in `[[...]]`, and copy it without brackets to `highlight_in_translation`.\n" +
               hoverExamples + "\n"
               "Output ONLY valid minified JSON with keys in exact order: " + keyOrder;
    }
    if (!hasImage && !includeAlignments) {
        return "You are a fast, precise multilingual hover dictionary that understands app, game, desktop, web UI, and prose context.\n"
               "Rules:\n"
               "1) word, lang & typo_of: Determine the true lexical word or natural compound at `[[...]]` on `[CUR]` in its native script and capitalization (expand partial unspaced spans to the full compound; detach grammatical particles or elided proclitics when dictionaries index the stem; repair obvious OCR character/diacritic errors while leaving `typo_of`=\"\"; preserve native noun capitalization). Set `lang` to the true 2-letter ISO-639-1 code of `word` in THIS sentence (never default non-English Latin languages to \"en\"). Leave `typo_of`=\"\" by default (ONLY when unmistakably a spelling typo in context with no other valid explanation, set `word` to the corrected spelling and `typo_of` to the misspelled token).\n"
               "2) Dict gap-fill: genuine `phonetic` of `word` (Unicode tone-marked Pinyin for Chinese, Hiragana/IPA for Japanese, standard IPA of `lang` without slashes for all others — NEVER echo raw spelling; \"\" for codes/IDs), `lemma` (base form if inflected, else \"\"), `dict_def` (1-2 concise lines STRICTLY in " + targetLang + " with lowercase standard POS prefix `n./v./adj./adv./prep./int./phr.`, ONLY if offline dict missing or word corrected, else \"\").\n"
               "3) context_meaning: concise 1-line meaning STRICTLY in " + targetLang + " specific to THIS exact sentence/app/domain.\n"
               "4) Sentence & translation: " + buildSentenceCleanupPromptRule(false) + " "
               "When `in_sentence` is true, keep all original words/particles verbatim and wrap ONLY the hovered surface span in `[[...]]` inside `sentence`. If `sentence` is already in " + targetLang + ", leave `translation`=\"\" and `highlight_in_translation`=\"\"; otherwise translate 100% completely and naturally into " + targetLang + " (zero untranslated source words/slang or stray English words; preserve proper nouns/math/code), wrap ONLY the exact counterpart of `[[word]]` (matching `context_meaning`) in `[[...]]`, and copy it without brackets to `highlight_in_translation`. "
               "If standalone UI button/menu/tab/icon/heading (NOT in a sentence), set `in_sentence`=false with empty `sentence`/`translation`/`highlight_in_translation`.\n" +
               hoverExamples + "\n"
               "Output ONLY valid minified JSON with keys in exact order: " + keyOrder;
    }
    if (hasImage) {
        return std::string(
            "You are a fast, precise multilingual visual hover dictionary that understands the FULL screen context — "
            "not just the hovered word, but everything visible on screen (game menus/HUDs/artwork, chat apps, music/video players, "
            "desktop icons/taskbar, web UI/buttons/tabs, IDEs/code, documents, and app window metadata).\n") +
            kThreePanelLayout + sourceHintLine + "\n"
            "Tasks:\n"
            "1) " + kVisionWordReadRule + "\n"
            "2) Set `lang` to the 2-letter ISO language code of `word` in context (e.g. \"ja\" even for pure-Kanji Japanese, \"zh\", \"ko\", \"en\", \"fr\", \"de\", \"es\", \"tr\"). " + dictGapRule + " " + kHoverTypoFieldRule + "\n"
            "3) Give a concise 1-line `context_meaning` in " + targetLang + " grounded in EVERYTHING you can understand from the visual scene, icons, layout, surrounding controls, and Screen/App metadata — put the exact domain-specific equivalent for THIS scene first (never give generic dictionary lists when the game/app/web/desktop context clearly determines the exact meaning).\n"
            "4) Decide whether the hovered word physically at the red ring / bottom-left strip is genuinely inside a complete prose sentence, dialogue/chat line, tooltip sentence, or code/math statement (`in_sentence`: true — note: technical terms, acronyms, and gene/protein/vector/code identifiers appearing inside a prose sentence STILL have `in_sentence`: true), OR is an isolated graphic/banner, logo, button, menu item, tab, navigation label, desktop icon, app/game title, HUD stat label, or standalone heading (`in_sentence`: false — NEVER borrow a sentence from elsewhere in the top panel or Background screen text).\n"
            "5) ONLY when `in_sentence` is true: " + buildSentenceCleanupPromptRule(true) + " Wrap the exact hovered surface word occurrence in [[...]] inside `sentence`. If `sentence` is already in " + targetLang + ", keep `sentence` as-is and leave `translation`=\"\", `highlight_in_translation`=\"\"" + alignSuffix + ". Otherwise translate ONLY that cleaned sentence naturally into " + targetLang + " with ZERO untranslated common words (preserve proper nouns, math formulas, code identifiers, or technical acronyms). Inside `translation`, wrap ONLY the exact translated phrase corresponding to [[word]] (consistent with your `context_meaning`) inside [[...]] — NEVER highlight an adjacent modifier, verb, or noun even when word order reverses between languages — and copy that exact translated substring (without brackets) into `highlight_in_translation`." + alignRule + "\n"
            "6) When `in_sentence` is false (word is NOT inside a sentence): you MUST set `\"in_sentence\":false`, `\"sentence\":\"\"`, `\"translation\":\"\"`, `\"highlight_in_translation\":\"\"`" + (includeAlignments ? ", `\"alignments\":[]`" : "") + ". NEVER force a single word, short button label, or adjacent menu items into a fake sentence, and NEVER invent an example sentence that is not on screen.\n" +
            hoverExamples + "\n"
            "Output ONLY valid minified JSON with keys in this exact order: " + keyOrder;
    }
    return "You are a fast, precise multilingual hover dictionary that understands app, game, desktop, web UI, and prose context. "
           "The input may be in any language, mixed languages, or contain inline math formulas or code identifiers. "
           "Set `lang` to the 2-letter ISO language code of `word` in context (e.g. \"ja\" even for pure-Kanji Japanese, \"zh\", \"ko\", \"en\", \"fr\", \"de\", \"es\", \"tr\"). " +
           dictGapRule + " "
           "Use the Screen context (window title, process, desktop/fullscreen state), Background screen text, and any OCR excerpt to give a concise 1-line `context_meaning` in " + targetLang + " with the exact domain-specific meaning for THIS context first. " +
           buildSentenceCleanupPromptRule(false) + " "
           "When `in_sentence` is true, wrap the exact hovered surface word in [[...]] inside the cleaned `sentence`. If `sentence` is already in " + targetLang + ", keep `sentence` as-is and leave `translation`=\"\", `highlight_in_translation`=\"\"" + alignSuffix + ". Otherwise translate ONLY that cleaned sentence into natural, idiomatic " + targetLang + " with ZERO untranslated common words (preserve proper nouns, math formulas, code identifiers, or technical acronyms), wrap ONLY the exact translated phrase for [[word]] (consistent with your `context_meaning`) in [[...]] inside `translation` (never highlight a neighboring word even when word order reverses), and copy it into `highlight_in_translation`." + alignRule + " " +
           kHoverTypoFieldRule + " "
           "If the word is NOT inside a real sentence (standalone UI button, menu item, icon, tab, metadata, or heading), set `\"in_sentence\":false`, `\"sentence\":\"\"`, `\"translation\":\"\"`, `\"highlight_in_translation\":\"\"`" + (includeAlignments ? ", `\"alignments\":[]`" : "") + " — NEVER force or invent a sentence.\n" +
           hoverExamples + "\n"
           "Output ONLY valid minified JSON with keys in this exact order: " + keyOrder;
}

std::string buildStandaloneContextSystemPrompt(const std::string& targetLang,
                                               const std::string& dictGapRule,
                                               const std::string& hoverExamples) {
    return "You are a concise, ultra-accurate multilingual contextual dictionary. "
           "The user hovered over a standalone UI label, button, menu item, icon, or heading (NOT inside a sentence). "
           "Use the Screen context (window title, app process, desktop/fullscreen state) and Background screen text to infer the exact domain-specific meaning of the hovered word right here in " + targetLang + ". " +
           dictGapRule + " " + kHoverTypoFieldRule + " "
           "Do NOT invent or force a sentence or sentence translation: keep `in_sentence` false, `sentence`/`translation`/`highlight_in_translation` empty, and `alignments` as []. Set `lang` to the 2-letter ISO language code of `word` in context.\n" +
           hoverExamples + "\n"
           "Output ONLY valid minified JSON with keys in this exact order: word, lang, typo_of, phonetic, lemma, dict_def, context_meaning, in_sentence, sentence, translation, highlight_in_translation, alignments.";
}

std::string buildSplitTranslatorSystemPrompt(const std::string& targetLang,
                                             const std::string& dictGapRule,
                                             const std::string& exampleJson) {
    return "You are a concise, ultra-accurate multilingual dictionary & translator. "
           "The source text may be in any language, mixed languages, or contain inline math equations or code identifiers. " +
           dictGapRule + " " +
           buildSentenceCleanupPromptRule(false) + " "
           "Set `lang` to the 2-letter ISO language code of the source word/sentence (e.g. \"ja\", \"ko\", \"zh\", \"en\", \"fr\", \"de\", \"es\", \"tr\"). "
           "Give a concise 1-line `context_meaning` of the [[target word]] in " + targetLang + " considering both the cleaned sentence and any Screen/App context. "
           "If the cleaned `sentence` is already in " + targetLang + ", keep `sentence` as-is and leave `translation`=\"\", `highlight_in_translation`=\"\", `alignments`=[]. "
           "Otherwise translate ONLY the cleaned `sentence` into natural, idiomatic " + targetLang + " with ZERO untranslated common words (preserve only proper nouns, math expressions, code identifiers, or technical acronyms). "
           "Inside `translation`, wrap ONLY the exact translated phrase for the [[target word]] (matching your `context_meaning`) in [[...]] — NEVER highlight a neighboring modifier, verb, or noun even when word order reverses between languages. "
           "Copy that exact translated substring (without brackets) into `highlight_in_translation`. " +
           buildAlignmentPromptRule(false) + "\n"
           "Example output: " + exampleJson + "\n"
           "Output ONLY valid minified JSON with keys in this exact order: word, lang, typo_of, phonetic, lemma, dict_def, context_meaning, sentence, translation, highlight_in_translation, alignments.";
}

std::string buildDedicatedMtSentencePrompt(const std::string& targetLang,
                                           const std::string& markedSrc) {
    return "Translate the following sentence 100% completely and naturally into " + targetLang + ".\n"
           "Preserve proper nouns, inline math symbols, and code identifiers, while translating every common word, clause, verb, and grammatical particle completely into " + targetLang + " with zero untranslated source-language grammar or stray foreign words. "
           "Retain `[[...]]` around ONLY the exact translated counterpart of the `[[...]]` target word in the source (never shift `[[...]]` onto an adjacent word when word order changes). "
           "Output ONLY the translation without explanation:\n\n" + markedSrc;
}

void buildTextLookupPrompts(bool isCloud,
                            bool looksLikeSentence,
                            const std::string& targetLang,
                            const std::string& altLang,
                            const std::string& effectiveDest,
                            const std::string& trimmed,
                            const DictEntry* initialDict,
                            std::string& outSys,
                            std::string& outUser) {
    if (looksLikeSentence) {
        outSys = !isCloud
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
        outUser = "Text: " + trimmed;
        return;
    }

    const bool allowSearchTypo = shouldEnableTypoPrompt(initialDict, trimmed);
    outSys = !isCloud
        ? (std::string("You are a fast, concise multilingual dictionary. ") +
           (allowSearchTypo
                ? "Leave typo_of=\"\" by default; ONLY when the offline dictionary has NO entry AND the queried word is unmistakably a spelling typo of a standard word with NO other valid explanation, set word to the corrected standard spelling, set typo_of to the misspelled input, and write ALL other fields (including example sentence wrapping [[corrected word]]) purely for the corrected word as a normal lookup. "
                : "Leave typo_of=\"\" and treat valid foreign words and proper nouns normally (never claim a valid word is a typo). ") +
           "Leave phonetic, lemma, and dict_def as \"\" if offline dictionary already covers them (else fill IPA/tone-marked Pinyin, base lemma if inflected, and 1 concise POS+def line in " + effectiveDest + "). "
           "Set `lang` to the 2-letter ISO language code of `word` (e.g. \"en\", \"ja\", \"ko\", \"zh\", \"fr\", \"de\", \"es\", \"tr\"). "
           "Give a brief explanation in " + effectiveDest + ", ONE short natural example sentence in the SAME language as `word` (wrapping `word` in [[...]]), "
           "its natural " + effectiveDest + " translation (wrapping ONLY the target word's counterpart in [[...]] and copying it to `highlight_in_translation`), and up to 5 key content-word pairs in `alignments`.\n"
           "Example: " + buildPromptExampleJson(effectiveDest) + "\n"
           "Output ONLY valid minified JSON with keys in order: word, lang, typo_of, phonetic, lemma, dict_def, context_meaning, sentence, translation, highlight_in_translation, alignments.")
        : ("You are a concise, high-accuracy multilingual dictionary. "
           "The word may be in any language (English, Chinese, Turkish, Arabic, Japanese, Korean, French, German, etc.). "
           "Set `lang` to the 2-letter ISO language code of `word` (e.g. \"en\", \"ja\", \"ko\", \"zh\", \"fr\", \"de\", \"es\", \"tr\"). " +
           buildDictGapPromptRule(effectiveDest) + " " + kSearchTypoFieldRule + " "
           "Give a crisp contextual explanation of `word` in " + effectiveDest + ", then ONE natural example sentence in the SAME language as `word` (wrapping `word` in [[...]]), "
           "plus a FULL natural " + effectiveDest + " translation of that example sentence (translate ALL common words into " + effectiveDest + "). "
           "Wrap ONLY the translated counterpart of `word` (matching your explanation) inside [[...]] and copy it to `highlight_in_translation`. " +
           buildAlignmentPromptRule(false) + "\n"
           "Example output: " + buildPromptExampleJson(effectiveDest) + "\n"
           "Output ONLY valid minified JSON with keys in this exact order: word, lang, typo_of, phonetic, lemma, dict_def, context_meaning, sentence, translation, highlight_in_translation, alignments.");
    outUser = "Word: " + trimmed + "\n" + formatDictGapHintForPrompt(initialDict, trimmed, false, /*isStandaloneSearch=*/true);
}

const std::string& getAlignSystemPrompt() {
    static const std::string kAlignSys =
        "Align ONLY meaningful content words or minimal compounds in S to their EXACT verbatim substring in T (left-to-right order of S).\n"
        "Rules: (1) Output ONLY minified JSON: {\"a\":[{\"s\":\"...\",\"t\":\"...\"}]}. "
        "(2) Prefer single-word pairs (split modifiers, nouns, verbs separately); group 2-3 words ONLY for an indivisible compound/idiom, never bundle a clause. "
        "(3) SKIP articles, copulas, and bare grammatical particles with no standalone counterpart; match each word by TRUE meaning even when clauses reverse order in T. "
        "(4) If a word repeats in S, emit a pair for EACH occurrence in left-to-right order. "
        "(5) If one word maps to a split/discontinuous frame in T, emit two pairs sharing `s`.\n"
        "Example 1:\n"
        "S: The ephemeral beauty of cherry blossoms feels remarkably resilient amidst the bustle of spring.\n"
        "T: 樱花转瞬即逝的美，在春日喧嚣中显得格外坚韧。\n"
        "{\"a\":[{\"s\":\"ephemeral\",\"t\":\"转瞬即逝\"},{\"s\":\"beauty\",\"t\":\"美\"},{\"s\":\"cherry blossoms\",\"t\":\"樱花\"},{\"s\":\"feels\",\"t\":\"显得\"},{\"s\":\"remarkably\",\"t\":\"格外\"},{\"s\":\"resilient\",\"t\":\"坚韧\"},{\"s\":\"amidst\",\"t\":\"在\"},{\"s\":\"amidst\",\"t\":\"中\"},{\"s\":\"bustle\",\"t\":\"喧嚣\"},{\"s\":\"spring\",\"t\":\"春日\"}]}\n"
        "Example 2:\n"
        "S: The engineer removed a faulty sensor from the prototype he planned to test.\n"
        "T: 工程师从他计划测试的原型机中拆除了一个故障传感器。\n"
        "{\"a\":[{\"s\":\"engineer\",\"t\":\"工程师\"},{\"s\":\"removed\",\"t\":\"拆除了\"},{\"s\":\"faulty\",\"t\":\"故障\"},{\"s\":\"sensor\",\"t\":\"传感器\"},{\"s\":\"from\",\"t\":\"从\"},{\"s\":\"prototype\",\"t\":\"原型机\"},{\"s\":\"he\",\"t\":\"他\"},{\"s\":\"planned\",\"t\":\"计划\"},{\"s\":\"test\",\"t\":\"测试\"}]}";
    return kAlignSys;
}

void buildParagraphPrompts(bool asVision,
                           bool useDedicatedMt,
                           const AppConfig& cfg,
                           const std::string& targetLang,
                           const std::string& altLang,
                           const std::string& trimmedOcr,
                           const std::string& ctxMeta,
                           std::string& outSys,
                           std::string& outUser) {
    if (asVision) {
        outSys =
            "You are a fast, high-accuracy visual paragraph translator. " +
            buildSourceHintLine(cfg) + " "
            "Read all readable text inside the cropped screenshot region in natural reading order "
            "(rejoin wrapped lines and hyphenated line breaks, preserve paragraph breaks if multiple paragraphs exist, "
            "and preserve inline code identifiers, math formulas, and proper nouns). "
            "If the region shows chat or live-stream messages where each line begins with a colored/bold speaker nickname or badge before the message (even without a colon), keep speaker handles separated as `Nickname: <translated message>` (never merge or translate a viewer's nickname into the sentence grammar). "
            "Translate the entire paragraph naturally and completely into idiomatic " + targetLang +
            " with ZERO untranslated common words. "
            "If the text inside the box is already in " + targetLang + ", translate it naturally into idiomatic " + altLang + ". "
            "Output ONLY the translated paragraph text — NEVER echo or repeat the original source text, "
            "and NEVER add headings, prefixes, labels, quotes, notes, or markdown code fences. "
            "If there is no readable text inside the image, output an empty response.";
        if (!ctxMeta.empty()) {
            outSys += "\nDomain hint (for accurate terminology only, do not translate this line): " + ctxMeta;
        }
        outUser = "Translate all text in this selected box into " + targetLang + ". Output ONLY the translation.";
        return;
    }

    const std::string effectiveDest = inputProbablyMatchesTargetLang(trimmedOcr, targetLang) ? altLang : targetLang;
    if (useDedicatedMt) {
        outSys.clear();
        outUser =
            "Translate the following text into " + effectiveDest +
            ". Preserve paragraph breaks, inline math symbols, and code identifiers naturally. "
            "Output ONLY the translated result without the original text or any additional explanation:\n\n" +
            trimmedOcr;
    } else {
        outSys =
            "You are a fast, high-accuracy multilingual paragraph translator. "
            "Translate the user's text completely and naturally into idiomatic " + effectiveDest +
            " with ZERO untranslated common words (preserve paragraph breaks, proper nouns, math expressions, and code identifiers). "
            "Output ONLY the translated paragraph text — NEVER repeat the original source text, "
            "and NEVER add headings, labels, notes, quotes, or markdown fences.";
        if (!ctxMeta.empty()) {
            outSys += "\nDomain hint (for accurate terminology only, do not translate this line): " + ctxMeta;
        }
        outUser = trimmedOcr;
    }
}

} // namespace ai_detail
} // namespace hoverdict
