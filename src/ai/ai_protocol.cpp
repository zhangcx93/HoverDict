#include "ai/ai_internal.h"
#include "common/i18n.h"
#include "common/json_lite.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "ocr/sentence_extractor.h"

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

std::string formatExample1Json(const PromptExampleRow& r, bool withInSentence) {
    return std::string("{\"word\":\"") + r.ex1Word +
           "\",\"phonetic\":\"" + r.ex1Phonetic +
           "\",\"lemma\":\"" + r.ex1Lemma +
           "\",\"dict_def\":\"" + r.ex1DictDef +
           "\",\"context_meaning\":\"" + r.ex1Meaning +
           (withInSentence ? "\",\"in_sentence\":true,\"sentence\":\"" : "\",\"sentence\":\"") +
           r.ex1Sent + "\",\"translation\":\"" + r.ex1Trans +
           "\",\"highlight_in_translation\":\"" + r.ex1Hl +
           "\",\"alignments\":" + r.ex1Align + "}";
}

} // namespace

namespace ai_detail {

std::string stripThinkBlocks(std::string s) {
    while (true) {
        size_t t0 = s.find("<think>");
        if (t0 == std::string::npos) break;
        size_t t1 = s.find("</think>", t0);
        if (t1 == std::string::npos) { s.erase(t0); break; }
        s.erase(t0, (t1 + 8) - t0);
    }
    return trimAscii(s);
}

double computeOcrWordRelPos(const OcrHit& hit) {
    if (hit.sentence.empty() || hit.wordOffsetInSentence == std::string::npos ||
        hit.wordOffsetInSentence >= hit.sentence.size()) {
        return -1.0;
    }
    return (static_cast<double>(hit.wordOffsetInSentence) + hit.wordLenInSentence * 0.5) /
           static_cast<double>(hit.sentence.size());
}

std::string buildPromptExamplesForHover(const std::string& targetLang) {
    if (const auto* r = matchPromptExampleRow(targetLang)) {
        return std::string("Example 1 (word inside a sentence — note [[...]] highlights ONLY the target word's translation, even when word order ") +
               r->orderVerb + ", and `alignments` maps every meaningful word/minimal phrase 1-to-1):\n" + formatExample1Json(*r, true) + "\n"
               "Example 2 (game main menu button — NOT in a sentence):\n"
               "{\"word\":\"" + r->ex2Word + "\",\"phonetic\":\"" + r->ex2Phonetic +
               "\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"" + r->ex2Meaning +
               "\",\"in_sentence\":false,\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\",\"alignments\":[]}\n"
               "Example 3 (music/media app button — NOT in a sentence):\n"
               "{\"word\":\"" + r->ex3Word + "\",\"phonetic\":\"" + r->ex3Phonetic +
               "\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"" + r->ex3Meaning +
               "\",\"in_sentence\":false,\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\",\"alignments\":[]}";
    }
    return "Example 1 (word inside a sentence):\n"
           "{\"word\":\"<exact source word>\",\"phonetic\":\"<tone-marked Pinyin / Kana+IPA / standard IPA>\",\"lemma\":\"<base form if inflected, else empty>\",\"dict_def\":\"<concise POS+def in " + targetLang + " only if offline dict missing, else empty>\",\"context_meaning\":\"<concise 1-line contextual meaning in " + targetLang + ">\",\"in_sentence\":true,"
           "\"sentence\":\"<complete source sentence with [[exact hovered word]]>\",\"translation\":\"<natural translation in " + targetLang + " with [[translated target phrase ONLY]]>\","
           "\"highlight_in_translation\":\"<verbatim translated target phrase without brackets>\","
           "\"alignments\":[{\"s\":\"<verbatim source word/minimal phrase>\",\"t\":\"<verbatim translated word/minimal phrase>\"}]}\n"
           "Example 2 (standalone UI/game/desktop label — NOT in a sentence):\n"
           "{\"word\":\"<exact source word>\",\"phonetic\":\"<pronunciation>\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"<domain-specific meaning in " + targetLang + " based on the visual scene and app UI>\",\"in_sentence\":false,"
           "\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\",\"alignments\":[]}";
}

std::string buildPromptExampleJson(const std::string& targetLang) {
    if (const auto* r = matchPromptExampleRow(targetLang)) return formatExample1Json(*r, false);
    return "{\"word\":\"<exact source word>\",\"phonetic\":\"<tone-marked Pinyin / Kana+IPA / standard IPA>\",\"lemma\":\"<base form if inflected, else empty>\",\"dict_def\":\"<concise POS+def in " + targetLang + " only if offline dict missing, else empty>\",\"context_meaning\":\"<concise 1-line contextual meaning in " + targetLang + ">\","
           "\"sentence\":\"<complete source sentence with [[exact target word]]>\",\"translation\":\"<natural translation in " + targetLang + " with [[translated target phrase ONLY]]>\","
           "\"highlight_in_translation\":\"<verbatim translated target phrase without brackets>\","
           "\"alignments\":[{\"s\":\"<verbatim source word/minimal phrase>\",\"t\":\"<verbatim translated word/minimal phrase>\"}]}";
}

std::string buildLocalHoverSystemPrompt(const std::string& targetLang,
                                        bool hasImage,
                                        const std::string& sourceHintLine) {
    std::string ex;
    if (const auto* r = matchPromptExampleRow(targetLang)) {
        ex = std::string("{\"word\":\"") + r->ex1Word +
             "\",\"phonetic\":\"\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"" + r->ex1Meaning +
             "\",\"in_sentence\":true,\"sentence\":\"" + r->ex1Sent +
             "\",\"translation\":\"" + r->ex1Trans +
             "\",\"highlight_in_translation\":\"" + r->ex1Hl + "\"}";
    } else {
        ex = "{\"word\":\"resilient\",\"phonetic\":\"\",\"lemma\":\"\",\"dict_def\":\"\","
             "\"context_meaning\":\"<concise meaning in " + targetLang + ">\",\"in_sentence\":true,"
             "\"sentence\":\"She remained [[resilient]] despite the setback.\","
             "\"translation\":\"<natural " + targetLang + " translation with [[target phrase ONLY]]>\",\"highlight_in_translation\":\"<target phrase>\"}";
    }

    std::string p;
    if (hasImage) {
        p = "You are a fast, precise multilingual visual hover dictionary. "
            "The screenshot has 3 panels: top=screen context with hollow red ring at cursor, "
            "bottom-left=magnified cursor line with red border arrows, bottom-right=red-framed close-up of the exact hovered word/glyph. " +
            sourceHintLine + "\n"
            "Output ONLY valid minified JSON with keys in order: "
            "word, phonetic, lemma, dict_def, context_meaning, in_sentence, sentence, translation, highlight_in_translation.\n"
            "Rules:\n"
            "1) word: read exact characters from the bottom-right red-framed close-up and bottom-left magnified strip FIRST (trust pixels over any OCR hint; preserve diacritics/surface form; for CJK extract natural 1-4 char term; set \"\" if no readable word at cursor).\n";
    } else {
        p = "You are a fast, precise multilingual hover dictionary. "
            "Output ONLY valid minified JSON with keys in order: "
            "word, phonetic, lemma, dict_def, context_meaning, in_sentence, sentence, translation, highlight_in_translation.\n"
            "Rules:\n"
            "1) word: exact hovered source word.\n";
    }
    p += "2) Leave phonetic, lemma, and dict_def as \"\" if offline dictionary already covers them "
         "(otherwise fill IPA or Unicode tone-marked Pinyin, base lemma if inflected, and 1 concise POS+meaning line in " + targetLang + ").\n"
         "3) context_meaning: ultra-concise 1-line " + targetLang + " meaning specific to THIS exact scene/context (no filler).\n"
         "4) If the word is inside a real sentence: set in_sentence=true; `sentence` MUST keep the EXACT ORIGINAL source-language sentence verbatim (NEVER translate `sentence`), trimming unrelated headings/UI noise and wrapping ONLY the hovered word in [[...]]; "
         "`translation` is a natural, complete " + targetLang + " translation of `sentence` wrapping ONLY the target word's counterpart in [[...]]; "
         "`highlight_in_translation` is that exact translated substring without brackets.\n"
         "5) If standalone UI button/menu/tab/icon/heading (NOT a sentence): set in_sentence=false, sentence=\"\", translation=\"\", highlight_in_translation=\"\".\n"
         "Example: " + ex;
    return p;
}

std::string buildSentenceCleanupPromptRule(bool hasImage) {
    if (hasImage) {
        return "Sentence boundary cleanup: any OCR draft excerpt is a rough automated capture and often attaches extra leading/trailing text from adjacent headings/titles, author names, @handles, timestamps, engagement counts, UI buttons/links/badges (e.g. \"Show more\", \"Translate post\"), bullet prefixes, or neighboring unrelated lines/paragraphs. "
               "Use BOTH the screenshot's visual layout (spacing, font size/weight, cards, borders) AND linguistic sense to isolate ONLY the single true complete sentence (or self-contained clause/message) containing [[word]] into `sentence` — join wrapped prose lines into one clean line, keep the exact wording of the real sentence without inventing text, and discard ALL attached UI chrome, metadata, headings, or unrelated adjacent lines/sentences.";
    }
    return "Sentence boundary cleanup: the OCR excerpt is a rough automated capture and frequently attaches extra leading/trailing text from adjacent headings/titles, author names, @handles, timestamps, engagement counts, UI buttons/links/badges (e.g. \"Show more\", \"Translate post\"), breadcrumbs, bullet markers, or neighboring unrelated lines/paragraphs/sentences. "
           "FIRST determine whether `word` genuinely sits inside a real sentence/clause/statement (`in_sentence`: true) or only inside a standalone UI label, heading, tag, or metadata (`in_sentence`: false). "
           "When `in_sentence` is true, trim/isolate ONLY the single true complete sentence (or self-contained clause/message) containing [[word]] into `sentence` — join wrapped prose lines cleanly with spaces, preserve the real sentence's exact wording without inventing text, and discard ALL attached non-sentence noise, headings, metadata, UI chrome, or unrelated adjacent lines/sentences. "
           "Translate ONLY that cleaned `sentence` into `translation`.";
}

std::string buildAlignmentPromptRule(bool withInSentence) {
    std::string rule =
        "Also populate `alignments`: an array of {\"s\":\"<exact verbatim word/phrase from sentence>\",\"t\":\"<exact verbatim translation counterpart>\"} pairs in left-to-right source-sentence order for an interactive bidirectional word-by-word hover map covering EVERY word/unit in `sentence` that has an identifiable counterpart in `translation` (including the target word, nouns, verbs, adjectives, adverbs, pronouns, prepositions, conjunctions, modals, negation, quantifiers, numbers, proper nouns, and preserved acronyms/identifiers; up to 60 pairs). "
        "Skip ONLY pure grammatical glue with no counterpart in the other language (e.g. an omitted English article a/the or an absorbed structural particle). "
        "If the same word appears multiple times in `sentence`, emit a separate pair for EACH occurrence in left-to-right order. "
        "Check BOTH directions so no meaningful word/segment in `translation` with a clear source counterpart is left unmapped. "
        "Strongly prefer SINGLE-WORD pairs (always split modifiers, adjectives, nouns, prepositions, and verbs separately when each maps cleanly, e.g. {\"s\":\"modern\",\"t\":\"现代\"}, {\"s\":\"high-speed\",\"t\":\"高速\"}, {\"s\":\"fiber\",\"t\":\"光纤\"}, {\"s\":\"networks\",\"t\":\"网络\"}); "
        "ONLY group 2 words for an indivisible idiom, phrasal verb, or compound with no word-by-word split. "
        "NEVER bundle 3+ words or clauses; exclude punctuation; copy exact verbatim substrings from `sentence` and `translation` without [[...]] brackets or `...` ellipses (if one word maps to two separated pieces like Chinese `在...中`, emit two pairs sharing the same `s`: {\"s\":\"in\",\"t\":\"在\"}, {\"s\":\"in\",\"t\":\"中\"})";
    if (withInSentence) rule += "; return [] when `in_sentence` is false";
    rule += ".";
    return rule;
}

std::string buildDictGapPromptRule(const std::string& targetLang) {
    return "Dictionary gap-fill fields: "
           "`phonetic`: exact pronunciation of `word` — for Chinese ALWAYS use Hanyu Pinyin with Unicode tone marks (e.g. \"shén jīng wǎng luò\", \"lǚ xíng\", NEVER tone numbers like shen2); "
           "for Japanese use Hiragana reading + IPA when kanji is present (e.g. \"にほんご /ɲihoŋɡo/\") or IPA for pure kana; "
           "for English and all other languages (Turkish, French, German, Spanish, Russian, Arabic, Korean, etc.) use standard IPA without outer slashes (e.g. \"rɪˈzɪliənt\", \"alɡoɾitmaˈlaɾɯ\", \"ʁe.zi.ljɑ̃\"); "
           "set \"\" ONLY for unpronounceable alphanumeric codes/IDs/symbols (e.g. \"iGluSnFR3\", \"pAAV9\", \"0xFF\"). "
           "`lemma`: base/dictionary form ONLY if `word` is an inflected or conjugated form (e.g. \"algoritmaları\"->\"algoritma\", \"running\"->\"run\", \"食べました\"->\"食べる\"), else \"\". "
           "`dict_def`: ONLY when the offline dictionary is missing definitions for `word` (or you corrected `word` to a different term), give 1-2 ultra-concise lexical definition lines in " + targetLang +
           " with standard POS prefix(es) separated by \\n (e.g. \"n. 神经网络；人工神经网络\" or \"adj. durable; resilient\"); otherwise set \"\" (also set \"\" for codes/proper nouns already fully explained by `context_meaning`).";
}

std::string formatDictGapHintForPrompt(const DictEntry* initialDict, const std::string& word,
                                       bool ocrLowConfidence) {
    if (!initialDict || !initialDict->found || (initialDict->senses.empty() && initialDict->rawFallback.empty())) {
        return "Offline dictionary status: missing entry — fill phonetic, lemma (if inflected), and concise dict_def.";
    }
    const std::string hw = !word.empty() ? word : initialDict->headword;
    if (ocrLowConfidence) {
        return "Offline dictionary status: has entry for OCR guess \"" + hw +
               "\" ONLY — if the image shows a different word or compound, set \"word\" to the true term and fill its phonetic and concise dict_def.";
    }
    if (isMissingOrStubPhonetic(initialDict->phonetic, hw)) {
        return "Offline dictionary status: has definitions for \"" + hw +
               "\" but missing phonetic — fill phonetic (and lemma if inflected; leave dict_def=\"\" unless you correct \"word\" to a different term).";
    }
    return "Offline dictionary status: already has definitions & phonetic for \"" + hw +
           "\" (leave dict_def=\"\" unless you correct \"word\" to a different term).";
}

std::string sanitizeAiDictDef(const std::string& rawDef) {
    if (rawDef.empty()) return {};
    std::string s;
    s.reserve(rawDef.size());
    for (size_t i = 0; i < rawDef.size(); ++i) {
        if (rawDef[i] == '\\' && i + 1 < rawDef.size() && rawDef[i + 1] == 'n') {
            s.push_back('\n');
            ++i;
        } else if (rawDef[i] == '\r') {
            if (i + 1 < rawDef.size() && rawDef[i + 1] == '\n') ++i;
            s.push_back('\n');
        } else {
            s.push_back(rawDef[i]);
        }
    }
    s = trimAscii(s);
    std::string low = toLowerAscii(s);
    if (s.empty() || low == "n/a" || low == "none" || low == "null" || low == "-") return {};

    // Keep at most 3 concise non-empty lines and cap total length to keep card clean
    std::string out;
    int lines = 0;
    size_t start = 0;
    while (start < s.size() && lines < 3) {
        size_t nl = s.find('\n', start);
        if (nl == std::string::npos) nl = s.size();
        std::string line = trimAscii(s.substr(start, nl - start));
        start = nl + 1;
        if (line.empty()) continue;
        line = convertInlineBracketedPinyin(line);
        if (line.size() > 140) line = truncateUtf8Bytes(line, 140);
        if (!out.empty()) out.push_back('\n');
        out += line;
        ++lines;
    }
    return out;
}

std::string buildSourceHintLine(const AppConfig& cfg) {
    return "User commonly reads " + formatSourceLanguagesForPrompt(cfg.sourceLanguages) +
           " (soft hint only — the text at the red ring may be in ANY language such as English, Chinese, Turkish, Arabic, Japanese, etc., or mixed languages, or surrounded by code/math formulas).";
}

bool inputLooksLikeSentence(const std::string& trimmed) {
    if (trimmed.empty()) return false;
    for (unsigned char c : trimmed) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
            c == '.' || c == '?' || c == '!' || c == ',' || c == ';' || c == ':') {
            return true;
        }
    }
    static constexpr const char* kWidePunct[] = {
        "\xE3\x80\x82", "\xEF\xBC\x8C", "\xEF\xBC\x9F", "\xEF\xBC\x81", "\xEF\xBC\x9B", "\xD8\x9F"
    };
    for (const char* p : kWidePunct) if (trimmed.find(p) != std::string::npos) return true;
    return isCjkDominantUtf8(trimmed) && countUtf8Codepoints(trimmed) > 4;
}

std::string pickAlternateTargetForSameLangInput(const AppConfig& cfg, const std::string& targetLang) {
    std::string lowTarget = toLowerAscii(targetLang);
    for (const auto& code : cfg.sourceLanguages) {
        std::string name = sourceLanguageEnglishName(code);
        std::string lowName = toLowerAscii(name);
        if (lowTarget.find(lowName) == std::string::npos &&
            !(lowName == "chinese" && isChineseTargetLanguage(targetLang))) {
            return (lowName == "chinese") ? "Simplified Chinese" : name;
        }
    }
    return (lowTarget.find("english") != std::string::npos) ? "Simplified Chinese" : "English";
}

bool inputProbablyMatchesTargetLang(const std::string& text, const std::string& targetLang) {
    std::string low = toLowerAscii(targetLang);
    if (isChineseTargetLanguage(targetLang)) return isCjkDominantUtf8(text);
    if (low.find("turkish") != std::string::npos) return hasTurkishSpecificChars(text);
    ScriptCounts sc = countScriptsUtf8(text);
    const int total = sc.cjkAll() + sc.latin + sc.cyrillic + sc.arabic + sc.greek;
    if (low.find("arabic") != std::string::npos) return total > 0 && sc.arabic * 2 >= total;
    if (low.find("russian") != std::string::npos) return total > 0 && sc.cyrillic * 2 >= total;
    if (low.find("japanese") != std::string::npos) return sc.kana > 0;
    if (low.find("korean") != std::string::npos) return sc.hangul > 0;
    return false;
}

bool isHexChar(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool isJsonWs(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool isJsonDelim(char c) {
    return isJsonWs(c) || c == ',' || c == '}' || c == ']';
}

// Repairs common non-schema LLM JSON glitches without altering valid JSON:
// 1) Escapes invalid backslash sequences inside strings (e.g. Windows paths "src\ocr\foo.cpp", "C:\users", LaTeX "\alpha")
// 2) Strips trailing commas before '}' or ']' outside strings.
std::string repairLlmJsonSyntax(const std::string& input) {
    std::string out;
    out.reserve(input.size() + 16);
    bool inStr = false;
    for (size_t i = 0; i < input.size(); ++i) {
        char c = input[i];
        if (inStr) {
            if (c == '\\') {
                if (i + 1 >= input.size()) {
                    out += "\\\\";
                } else {
                    char e = input[i + 1];
                    if (e == '"' || e == '\\' || e == '/' || e == 'b' ||
                        e == 'f' || e == 'n' || e == 'r' || e == 't') {
                        out.push_back('\\');
                        out.push_back(e);
                        ++i;
                    } else if (e == 'u' && i + 5 < input.size() &&
                               isHexChar(input[i + 2]) && isHexChar(input[i + 3]) &&
                               isHexChar(input[i + 4]) && isHexChar(input[i + 5])) {
                        out.append(input, i, 6);
                        i += 5;
                    } else {
                        out += "\\\\";
                        out.push_back(e);
                        ++i;
                    }
                }
            } else if (c == '"') {
                inStr = false;
                out.push_back(c);
            } else {
                out.push_back(c);
            }
        } else {
            if (c == '"') {
                inStr = true;
                out.push_back(c);
            } else if (c == ',') {
                size_t j = i + 1;
                while (j < input.size() && isJsonWs(input[j])) ++j;
                if (j < input.size() && (input[j] == '}' || input[j] == ']')) {
                    continue; // Drop trailing comma
                }
                out.push_back(c);
            } else {
                out.push_back(c);
            }
        }
    }
    return out;
}

size_t findBalancedJsonObjectEnd(const std::string& s, size_t start) {
    if (start >= s.size() || s[start] != '{') return std::string::npos;
    int depth = 0;
    bool inStr = false, esc = false;
    for (size_t i = start; i < s.size(); ++i) {
        char c = s[i];
        if (inStr) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') inStr = false;
        } else if (c == '"') {
            inStr = true;
        } else if (c == '{') {
            ++depth;
        } else if (c == '}' && --depth == 0) {
            return i + 1;
        }
    }
    return std::string::npos;
}

void skipJsonWs(const std::string& s, size_t& pos) {
    while (pos < s.size() && isJsonWs(s[pos])) ++pos;
}

// Scans one complete JSON value starting at `pos` and returns its exclusive end offset, or npos if truncated/invalid.
size_t findEndOfJsonValue(const std::string& s, size_t pos) {
    if (pos >= s.size()) return std::string::npos;
    char c = s[pos];
    if (c == '"') {
        bool esc = false;
        for (size_t i = pos + 1; i < s.size(); ++i) {
            char ch = s[i];
            if (esc) esc = false;
            else if (ch == '\\') esc = true;
            else if (ch == '"') return i + 1;
        }
        return std::string::npos;
    }
    if (c == '{' || c == '[') {
        const char openCh = c;
        const char closeCh = (c == '{') ? '}' : ']';
        int depth = 0;
        bool inStr = false, esc = false;
        for (size_t i = pos; i < s.size(); ++i) {
            char ch = s[i];
            if (inStr) {
                if (esc) esc = false;
                else if (ch == '\\') esc = true;
                else if (ch == '"') inStr = false;
            } else if (ch == '"') {
                inStr = true;
            } else if (ch == openCh) {
                ++depth;
            } else if (ch == closeCh && --depth == 0) {
                return i + 1;
            }
        }
        return std::string::npos;
    }
    if (c == 't' && s.compare(pos, 4, "true") == 0) {
        size_t end = pos + 4;
        return (end == s.size() || isJsonDelim(s[end])) ? end : std::string::npos;
    }
    if (c == 'f' && s.compare(pos, 5, "false") == 0) {
        size_t end = pos + 5;
        return (end == s.size() || isJsonDelim(s[end])) ? end : std::string::npos;
    }
    if (c == 'n' && s.compare(pos, 4, "null") == 0) {
        size_t end = pos + 4;
        return (end == s.size() || isJsonDelim(s[end])) ? end : std::string::npos;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        size_t i = pos;
        if (s[i] == '-') ++i;
        if (i >= s.size() || s[i] < '0' || s[i] > '9') return std::string::npos;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
        if (i < s.size() && s[i] == '.') {
            ++i;
            if (i >= s.size() || s[i] < '0' || s[i] > '9') return std::string::npos;
            while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
        }
        if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
            ++i;
            if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
            if (i >= s.size() || s[i] < '0' || s[i] > '9') return std::string::npos;
            while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
        }
        // Require a delimiter after a number in truncated input so half-written digits at EOF aren't accepted.
        return (i < s.size() && isJsonDelim(s[i])) ? i : std::string::npos;
    }
    return std::string::npos;
}

// Salvages all completed top-level `"key": value` pairs (plus completed elements of a truncated
// trailing array such as `"alignments": [...]`) from a truncated or tail-corrupted JSON object.
bool trySalvagePartialJsonObject(const std::string& rawFromBrace, JsonValue& outObj) {
    if (rawFromBrace.empty() || rawFromBrace[0] != '{') return false;
    std::string s = repairLlmJsonSyntax(rawFromBrace);
    size_t pos = 1;
    JsonValue::Object obj;

    while (pos < s.size()) {
        skipJsonWs(s, pos);
        if (pos >= s.size() || s[pos] == '}') break;
        if (s[pos] != '"') break;

        size_t keyEnd = findEndOfJsonValue(s, pos);
        if (keyEnd == std::string::npos) break;
        JsonValue keyVal;
        if (!JsonValue::parse(s.substr(pos, keyEnd - pos), keyVal) || !keyVal.isString()) break;
        std::string key = keyVal.asString();
        pos = keyEnd;

        skipJsonWs(s, pos);
        if (pos >= s.size() || s[pos] != ':') break;
        ++pos;
        skipJsonWs(s, pos);
        if (pos >= s.size()) break;

        size_t valEnd = findEndOfJsonValue(s, pos);
        if (valEnd == std::string::npos) {
            // If truncated inside a trailing array (e.g. "alignments": [{"s":...}, {"s":...),
            // recover every already-completed element and drop only the incomplete trailing item.
            if (s[pos] == '[') {
                ++pos;
                JsonValue arr = JsonValue::array();
                while (pos < s.size()) {
                    skipJsonWs(s, pos);
                    if (pos >= s.size() || s[pos] == ']') break;
                    size_t elemEnd = findEndOfJsonValue(s, pos);
                    if (elemEnd == std::string::npos) break;
                    JsonValue elem;
                    if (!JsonValue::parse(s.substr(pos, elemEnd - pos), elem)) break;
                    arr.push_back(std::move(elem));
                    pos = elemEnd;
                    skipJsonWs(s, pos);
                    if (pos < s.size() && s[pos] == ',') { ++pos; continue; }
                    break;
                }
                obj[std::move(key)] = std::move(arr);
            }
            break;
        }

        JsonValue val;
        if (!JsonValue::parse(s.substr(pos, valEnd - pos), val)) break;
        obj[std::move(key)] = std::move(val);
        pos = valEnd;

        skipJsonWs(s, pos);
        if (pos < s.size() && s[pos] == ',') { ++pos; continue; }
        break;
    }

    if (obj.empty()) return false;
    outObj = JsonValue(std::move(obj));
    return true;
}

bool tryParseObjectStrictOrRepaired(const std::string& candidate, JsonValue& outObj, std::string& lastErr) {
    std::string err;
    if (JsonValue::parse(candidate, outObj, &err) && outObj.isObject()) return true;
    lastErr = err;
    std::string repaired = repairLlmJsonSyntax(candidate);
    if (repaired != candidate && JsonValue::parse(repaired, outObj, &err) && outObj.isObject()) return true;
    if (!err.empty()) lastErr = err;
    return false;
}

bool parseLlmJsonObject(const std::string& rawLlm,
                        JsonValue& outObj,
                        std::string* outDiagError,
                        bool* outSalvaged) {
    if (outSalvaged) *outSalvaged = false;
    if (outDiagError) outDiagError->clear();

    std::string s = stripThinkBlocks(rawLlm);
    if (s.empty()) {
        if (outDiagError) *outDiagError = "Empty output after stripping think blocks";
        return false;
    }

    // Collect candidate '{' offsets: prefer objects inside ```json / ``` fences first, then top-level '{' in order.
    std::vector<size_t> starts;
    auto pushUnique = [&](size_t idx) {
        if (idx == std::string::npos || idx >= s.size() || s[idx] != '{') return;
        for (size_t existing : starts) if (existing == idx) return;
        if (starts.size() < 24) starts.push_back(idx);
    };

    size_t fencePos = 0;
    while ((fencePos = s.find("```", fencePos)) != std::string::npos) {
        size_t nl = s.find('\n', fencePos + 3);
        if (nl == std::string::npos) break;
        size_t closeFence = s.find("```", nl + 1);
        size_t brace = s.find('{', nl + 1);
        if (brace != std::string::npos && (closeFence == std::string::npos || brace < closeFence)) {
            pushUnique(brace);
        }
        fencePos = (closeFence == std::string::npos) ? s.size() : (closeFence + 3);
    }

    for (size_t i = 0; i < s.size() && starts.size() < 24; ++i) {
        if (s[i] == '{') {
            pushUnique(i);
            size_t end = findBalancedJsonObjectEnd(s, i);
            if (end != std::string::npos && end > i) i = end - 1;
        }
    }

    if (starts.empty()) {
        if (outDiagError) *outDiagError = "No '{' found in model output";
        return false;
    }

    std::string lastErr = "Unclosed JSON object (truncated)";
    std::vector<size_t> failedBalancedStarts;
    for (size_t st : starts) {
        size_t end = findBalancedJsonObjectEnd(s, st);
        if (end != std::string::npos) {
            if (tryParseObjectStrictOrRepaired(s.substr(st, end - st), outObj, lastErr)) {
                return true;
            }
            failedBalancedStarts.push_back(st);
            continue;
        }
        // Unclosed '{' at `st`: attempt partial salvage BEFORE scanning any nested '{...}' inside it
        // (e.g. an inner {"s":"...","t":"..."} alignment element inside a truncated outer HoverExplain object).
        if (trySalvagePartialJsonObject(s.substr(st), outObj)) {
            if (outSalvaged) *outSalvaged = true;
            if (outDiagError) *outDiagError = "Truncated JSON salvaged";
            return true;
        }
    }

    // Last resort: salvage completed leading members from a balanced-but-tail-corrupted object.
    for (size_t st : failedBalancedStarts) {
        if (trySalvagePartialJsonObject(s.substr(st), outObj)) {
            if (outSalvaged) *outSalvaged = true;
            if (outDiagError) *outDiagError = lastErr;
            return true;
        }
    }

    if (outDiagError) *outDiagError = lastErr;
    return false;
}

} // namespace ai_detail

std::string extractJsonFromLlmOutput(const std::string& llmText) {
    std::string s = ai_detail::stripThinkBlocks(llmText);
    std::string firstBalanced;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '{') continue;
        size_t end = ai_detail::findBalancedJsonObjectEnd(s, i);
        if (end == std::string::npos) continue;
        std::string cand = s.substr(i, end - i);
        if (firstBalanced.empty()) firstBalanced = cand;
        JsonValue probe;
        std::string err;
        if (ai_detail::tryParseObjectStrictOrRepaired(cand, probe, err)) {
            return cand;
        }
        i = end - 1;
    }
    return firstBalanced;
}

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
            out += "Nearby visible UI/screen text: " + joined;
        }
    }
    return out;
}

namespace ai_detail {

namespace {

std::string collapseSentenceLineBreaks(const std::string& raw) {
    if (raw.find('\n') == std::string::npos && raw.find('\r') == std::string::npos) return raw;
    std::string out;
    out.reserve(raw.size());
    size_t i = 0;
    while (i < raw.size()) {
        if (raw[i] == '\r' || raw[i] == '\n') {
            while (i < raw.size() && (raw[i] == '\r' || raw[i] == '\n' || raw[i] == ' ' || raw[i] == '\t')) ++i;
            if (!out.empty() && i < raw.size() && out.back() != ' ') {
                // Only insert a space across line breaks when not joining two CJK ideographs/kana directly.
                size_t pPrev = out.size() - 1;
                while (pPrev > 0 && (static_cast<unsigned char>(out[pPrev]) & 0xC0) == 0x80) --pPrev;
                size_t tmpPrev = pPrev;
                uint32_t prevCp = decodeUtf8Codepoint(out, tmpPrev);
                size_t tmpNext = i;
                uint32_t nextCp = decodeUtf8Codepoint(raw, tmpNext);
                bool prevCjk = isCjkIdeographCp(prevCp) || isKanaCp(prevCp);
                bool nextCjk = isCjkIdeographCp(nextCp) || isKanaCp(nextCp);
                if (!(prevCjk && nextCjk)) out.push_back(' ');
            }
        } else {
            out.push_back(raw[i++]);
        }
    }
    return trimAscii(out);
}

double rebaseRelPosForCleanedSentence(const OcrHit& ocrHit, const std::string& cleanPlainSent) {
    const double baseRel = computeOcrWordRelPos(ocrHit);
    if (cleanPlainSent.empty() || ocrHit.sentence.empty() ||
        ocrHit.wordOffsetInSentence == std::string::npos ||
        ocrHit.wordOffsetInSentence >= ocrHit.sentence.size()) {
        return baseRel;
    }
    if (cleanPlainSent.size() >= ocrHit.sentence.size()) return baseRel;
    size_t subOff = ocrHit.sentence.find(cleanPlainSent);
    if (subOff == std::string::npos) {
        std::string lowFull = toLowerUtf8(ocrHit.sentence);
        std::string lowSub = toLowerUtf8(cleanPlainSent);
        if (lowFull.size() == ocrHit.sentence.size() && lowSub.size() == cleanPlainSent.size()) {
            subOff = lowFull.find(lowSub);
        }
    }
    if (subOff != std::string::npos &&
        ocrHit.wordOffsetInSentence >= subOff &&
        ocrHit.wordOffsetInSentence < subOff + cleanPlainSent.size()) {
        double relOffset = static_cast<double>(ocrHit.wordOffsetInSentence - subOff) + ocrHit.wordLenInSentence * 0.5;
        return std::clamp(relOffset / static_cast<double>(cleanPlainSent.size()), 0.0, 1.0);
    }
    return baseRel;
}

} // namespace

LlmJsonParseStatus parseAiExplainJsonDetailed(const std::string& rawLlm,
                                              const OcrHit& ocrHit,
                                              AiExplainResult& out,
                                              std::string* outDiagError,
                                              size_t* outRawAlignCount) {
    if (outRawAlignCount) *outRawAlignCount = 0;
    JsonValue obj;
    bool wasSalvaged = false;
    std::string diag;
    if (!parseLlmJsonObject(rawLlm, obj, &diag, &wasSalvaged) || !obj.isObject()) {
        if (outDiagError) *outDiagError = diag.empty() ? "Invalid JSON object" : diag;
        return LlmJsonParseStatus::InvalidJson;
    }

    bool hasWordField = obj.has("word") && obj.get("word").isString();
    std::string rawWord = hasWordField ? obj.get("word").asString() : ocrHit.word;
    std::string word = sanitizeAiWord(rawWord);
    std::string rawPhonetic = obj.get("phonetic").isString() ? trimAscii(obj.get("phonetic").asString()) : "";
    std::string rawLemma = obj.get("lemma").isString() ? trimAscii(obj.get("lemma").asString()) : "";
    std::string rawDictDef = obj.get("dict_def").isString() ? obj.get("dict_def").asString() : "";

    bool hasInSentenceField = obj.has("in_sentence") && obj.get("in_sentence").isBool();
    bool inSentence = hasInSentenceField ? obj.get("in_sentence").asBool(true) : true;
    std::string sent = obj.has("sentence")
        ? (obj.get("sentence").isString() ? collapseSentenceLineBreaks(trimAscii(obj.get("sentence").asString())) : "")
        : collapseSentenceLineBreaks(trimAscii(ocrHit.sentence));
    std::string trans = collapseSentenceLineBreaks(trimAscii(obj.get("translation").asString()));
    std::string hlTrans = trimAscii(obj.get("highlight_in_translation").asString());
    std::string ctx = trimAscii(obj.get("context_meaning").asString());

    std::string cleanDictDef = sanitizeAiDictDef(rawDictDef);

    // Completeness guard for salvaged (truncated / tail-corrupted) JSON:
    // accept lossless recovery (e.g. cut off inside `alignments` or `highlight_in_translation`),
    // but reject if core fields (`sentence` / `translation` or `context_meaning`) were cut off mid-generation.
    if (wasSalvaged) {
        const bool expectedSentence = (hasInSentenceField && inSentence) ||
                                      (!hasInSentenceField && !sent.empty());
        if (expectedSentence && (trans.empty() || (hasInSentenceField && !obj.has("sentence")))) {
            if (outDiagError) *outDiagError = "Truncated before sentence/translation completed";
            return LlmJsonParseStatus::InvalidJson;
        }
        if (!expectedSentence && ctx.empty() && cleanDictDef.empty() && trans.empty()) {
            if (outDiagError) *outDiagError = "Truncated before context_meaning completed";
            return LlmJsonParseStatus::InvalidJson;
        }
    }

    if (!word.empty()) out.word = word;
    else if (hasWordField && trimAscii(rawWord).empty() && ocrHit.word.empty()) out.word.clear();
    else out.word = ocrHit.word;

    bool suppressSentence = (hasInSentenceField && !inSentence) || sent.empty() ||
        (!out.word.empty() && !textLooksLikeSentenceContext(trimAscii(parseHighlightMarkers(sent).text), out.word, false));
    if (suppressSentence) {
        if (ctx.empty() && !trans.empty()) ctx = trimAscii(parseHighlightMarkers(trans).text);
        sent.clear();
        trans.clear();
        hlTrans.clear();
    }
    if (sent.empty() && trans.empty() && ctx.empty() && cleanDictDef.empty() && rawPhonetic.empty()) {
        if (outDiagError) *outDiagError = "Valid JSON with empty fields (no readable word)";
        return LlmJsonParseStatus::EmptyResponse;
    }

    out.sentence = HighlightedText{};
    out.translation = HighlightedText{};
    out.alignments.clear();
    const std::string plainSentForRebase = trimAscii(parseHighlightMarkers(sent).text);
    const double ocrRelPos = rebaseRelPosForCleanedSentence(ocrHit, plainSentForRebase);

    std::vector<std::pair<std::string, std::string>> rawAlignPairs;
    if (!suppressSentence && obj.has("alignments") && obj.get("alignments").isArray()) {
        const auto& arr = obj.get("alignments").asArray();
        rawAlignPairs.reserve(arr.size());
        for (const auto& item : arr) {
            std::string sVal, tVal;
            if (item.isObject()) {
                if (item.get("s").isString()) sVal = item.get("s").asString();
                else if (item.get("src").isString()) sVal = item.get("src").asString();
                else if (item.get("source").isString()) sVal = item.get("source").asString();
                if (item.get("t").isString()) tVal = item.get("t").asString();
                else if (item.get("tgt").isString()) tVal = item.get("tgt").asString();
                else if (item.get("target").isString()) tVal = item.get("target").asString();
            } else if (item.isArray() && item.asArray().size() >= 2 &&
                       item.asArray()[0].isString() && item.asArray()[1].isString()) {
                sVal = item.asArray()[0].asString();
                tVal = item.asArray()[1].asString();
            }
            if (!sVal.empty() && !tVal.empty()) {
                rawAlignPairs.emplace_back(std::move(sVal), std::move(tVal));
            }
        }
    }
    if (outRawAlignCount) *outRawAlignCount = rawAlignPairs.size();

    if (!sent.empty()) {
        if (sent.find("[[") != std::string::npos) {
            out.sentence = parseHighlightMarkers(sent);
            if (out.sentence.highlights.size() == 1 && !out.word.empty()) {
                size_t dummyS = 0, dummyL = 0;
                if (!findWordSpanUnicode(out.sentence.text, out.word, false, dummyS, dummyL)) {
                    const auto& sp = out.sentence.highlights[0];
                    if (sp.start + sp.length <= out.sentence.text.size()) {
                        std::string hlWord = sanitizeAiWord(out.sentence.text.substr(sp.start, sp.length));
                        if (!hlWord.empty()) out.word = hlWord;
                    }
                }
            }
            if (!out.word.empty() && !out.sentence.highlights.empty()) {
                const auto& sp = out.sentence.highlights[0];
                std::string hlTok = (sp.start + sp.length <= out.sentence.text.size())
                    ? out.sentence.text.substr(sp.start, sp.length) : "";
                std::string kHl = buildCompactNormalizedKey(hlTok, false);
                std::string kW = buildCompactNormalizedKey(out.word, false);
                bool matchesWord = (!kHl.empty() && !kW.empty()) &&
                    (kHl == kW || isLemmaOfToken(kW, kHl) || isLemmaOfToken(kHl, kW) ||
                     (countUtf8Codepoints(kW) >= 3 && kHl.size() > kW.size() && kHl.compare(0, kW.size(), kW) == 0));
                if (!matchesWord || out.sentence.highlights.size() > 1) {
                    auto reHl = highlightWordInSentence(out.sentence.text, out.word, ocrRelPos);
                    if (!reHl.highlights.empty()) out.sentence = std::move(reHl);
                }
            }
            if (out.sentence.highlights.empty() && !out.word.empty()) {
                out.sentence = highlightWordInSentence(out.sentence.text, out.word, ocrRelPos);
            }
        } else {
            out.sentence = highlightWordInSentence(sent, out.word, ocrRelPos);
        }

        const bool isSyntheticMainWord = (!ocrHit.word.empty() && ocrHit.sentence == ocrHit.word &&
                                          toLowerUtf8(out.word) == toLowerUtf8(ocrHit.word));
        if (!isSyntheticMainWord && !out.word.empty() && out.sentence.highlights.size() == 1 &&
            !containsWholeWordUnicode(out.sentence.text, out.word)) {
            const auto& sp = out.sentence.highlights[0];
            if (sp.start + sp.length <= out.sentence.text.size()) {
                std::string hlWord = sanitizeAiWord(out.sentence.text.substr(sp.start, sp.length));
                if (!hlWord.empty() && toLowerUtf8(hlWord) != toLowerUtf8(out.word)) {
                    std::string lowW = toLowerUtf8(out.word), lowHl = toLowerUtf8(hlWord);
                    bool isInflection = isLemmaOfToken(lowW, hlWord);
                    bool isOverStemmed = (countUtf8Codepoints(lowW) >= 4 && lowHl.size() > lowW.size() &&
                                          lowHl.compare(0, lowW.size(), lowW) == 0);
                    if (isInflection || isOverStemmed) out.word = hlWord;
                }
            }
        }
    }

    if (!trans.empty()) {
        out.translation = parseHighlightMarkers(trans);
        double srcRelPos = ocrRelPos;
        if (!out.sentence.text.empty() && !out.sentence.highlights.empty()) {
            const auto& sp = out.sentence.highlights[0];
            srcRelPos = (static_cast<double>(sp.start) + sp.length * 0.5) /
                        static_cast<double>(out.sentence.text.size());
        }
        if (hlTrans.empty() && !rawAlignPairs.empty() && !out.word.empty()) {
            hlTrans = findAlignedTargetHintForWord(out.sentence, out.word, rawAlignPairs);
        }
        reconcileTranslationHighlight(out.translation, hlTrans, ctx, out.word, srcRelPos);
    }
    if (!out.sentence.text.empty() && !out.translation.text.empty()) {
        out.alignments = resolveWordAlignments(out.sentence, out.translation, rawAlignPairs);
    }
    out.phonetic = normalizePhoneticForWord(out.word, rawPhonetic);
    out.lemma = sanitizeAiWord(rawLemma);
    if (!out.lemma.empty() && !out.word.empty()) {
        const bool trMode = hasTurkishSpecificChars(out.word) || hasTurkishSpecificChars(out.lemma);
        if (toLowerUtf8(out.lemma, trMode) == toLowerUtf8(out.word, trMode)) out.lemma.clear();
    }
    out.dictDef = std::move(cleanDictDef);
    out.contextMeaning = ctx;
    out.ok = true;
    return wasSalvaged ? LlmJsonParseStatus::OkSalvaged : LlmJsonParseStatus::Ok;
}

} // namespace ai_detail

bool parseAiExplainJson(const std::string& rawLlm,
                        const OcrHit& ocrHit,
                        AiExplainResult& out) {
    auto st = ai_detail::parseAiExplainJsonDetailed(rawLlm, ocrHit, out);
    return st == ai_detail::LlmJsonParseStatus::Ok ||
           st == ai_detail::LlmJsonParseStatus::OkSalvaged;
}

} // namespace hoverdict
