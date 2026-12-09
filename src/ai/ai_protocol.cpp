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
        "[{\"s\":\"Zorluklara\",\"t\":\"difficulties\"},{\"s\":\"rağmen\",\"t\":\"Despite\"},{\"s\":\"oldukça\",\"t\":\"quite\"},{\"s\":\"dayanıklı\",\"t\":\"resilient\"},{\"s\":\"kaldı\",\"t\":\"remained\"}]",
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

std::string buildAlignmentPromptRule(bool withInSentence) {
    std::string rule =
        "Also populate `alignments`: an array of {\"s\":\"<exact verbatim word/phrase from sentence>\",\"t\":\"<exact verbatim translation counterpart>\"} pairs in source-sentence order for an interactive word-by-word hover map covering ALL content words in the sentence (including the target word). "
        "Strongly prefer SINGLE-WORD pairs (always split modifiers, adjectives, nouns, and verbs separately when each maps cleanly, e.g. {\"s\":\"modern\",\"t\":\"现代\"}, {\"s\":\"high-speed\",\"t\":\"高速\"}, {\"s\":\"fiber\",\"t\":\"光纤\"}, {\"s\":\"networks\",\"t\":\"网络\"}); "
        "ONLY group 2 words when they form an indivisible idiom, phrasal verb, or compound with no word-by-word split. "
        "NEVER bundle 3+ words or clauses; exclude punctuation; copy exact verbatim substrings without [[...]] brackets";
    if (withInSentence) rule += "; return [] when `in_sentence` is false";
    rule += ").";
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

} // namespace ai_detail

std::string extractJsonFromLlmOutput(const std::string& llmText) {
    std::string s = ai_detail::stripThinkBlocks(llmText);
    size_t start = s.find('{');
    if (start == std::string::npos) return {};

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
            return s.substr(start, i - start + 1);
        }
    }
    return {};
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

bool parseAiExplainJson(const std::string& rawLlm,
                        const OcrHit& ocrHit,
                        AiExplainResult& out) {
    std::string jsonText = extractJsonFromLlmOutput(rawLlm);
    if (jsonText.empty()) return false;

    JsonValue obj;
    if (!JsonValue::parse(jsonText, obj) || !obj.isObject()) return false;

    bool hasWordField = obj.has("word") && obj.get("word").isString();
    std::string rawWord = hasWordField ? obj.get("word").asString() : ocrHit.word;
    std::string word = sanitizeAiWord(rawWord);
    std::string rawPhonetic = obj.get("phonetic").isString() ? trimAscii(obj.get("phonetic").asString()) : "";
    std::string rawLemma = obj.get("lemma").isString() ? trimAscii(obj.get("lemma").asString()) : "";
    std::string rawDictDef = obj.get("dict_def").isString() ? obj.get("dict_def").asString() : "";

    bool hasInSentenceField = obj.has("in_sentence") && obj.get("in_sentence").isBool();
    bool inSentence = hasInSentenceField ? obj.get("in_sentence").asBool(true) : true;
    std::string sent = obj.has("sentence")
        ? (obj.get("sentence").isString() ? trimAscii(obj.get("sentence").asString()) : "")
        : trimAscii(ocrHit.sentence);
    std::string trans = trimAscii(obj.get("translation").asString());
    std::string hlTrans = trimAscii(obj.get("highlight_in_translation").asString());
    std::string ctx = trimAscii(obj.get("context_meaning").asString());

    if (!word.empty()) out.word = word;
    else if (hasWordField && trimAscii(rawWord).empty() && ocrHit.word.empty()) out.word.clear();
    else out.word = ocrHit.word;

    std::string cleanDictDef = ai_detail::sanitizeAiDictDef(rawDictDef);

    bool suppressSentence = (hasInSentenceField && !inSentence) || sent.empty() ||
        (!out.word.empty() && !textLooksLikeSentenceContext(trimAscii(parseHighlightMarkers(sent).text), out.word, false));
    if (suppressSentence) {
        if (ctx.empty() && !trans.empty()) ctx = trimAscii(parseHighlightMarkers(trans).text);
        sent.clear();
        trans.clear();
        hlTrans.clear();
    }
    if (sent.empty() && trans.empty() && ctx.empty() && cleanDictDef.empty() && rawPhonetic.empty()) return false;

    out.sentence = HighlightedText{};
    out.translation = HighlightedText{};
    out.alignments.clear();
    const double ocrRelPos = ai_detail::computeOcrWordRelPos(ocrHit);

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

    if (!sent.empty()) {
        if (sent.find("[[") != std::string::npos) {
            out.sentence = parseHighlightMarkers(sent);
            if (out.sentence.highlights.size() == 1 && !out.word.empty()) {
                size_t dummyS = 0, dummyL = 0;
                if (!ai_detail::findWordSpanUnicode(out.sentence.text, out.word, false, dummyS, dummyL)) {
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
                std::string kHl = ai_detail::buildCompactNormalizedKey(hlTok, false);
                std::string kW = ai_detail::buildCompactNormalizedKey(out.word, false);
                bool matchesWord = (!kHl.empty() && !kW.empty()) &&
                    (kHl == kW || ai_detail::isLemmaOfToken(kW, kHl) || ai_detail::isLemmaOfToken(kHl, kW) ||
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
            !ai_detail::containsWholeWordUnicode(out.sentence.text, out.word)) {
            const auto& sp = out.sentence.highlights[0];
            if (sp.start + sp.length <= out.sentence.text.size()) {
                std::string hlWord = sanitizeAiWord(out.sentence.text.substr(sp.start, sp.length));
                if (!hlWord.empty() && toLowerUtf8(hlWord) != toLowerUtf8(out.word)) {
                    std::string lowW = toLowerUtf8(out.word), lowHl = toLowerUtf8(hlWord);
                    bool isInflection = ai_detail::isLemmaOfToken(lowW, hlWord);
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
            hlTrans = ai_detail::findAlignedTargetHintForWord(out.sentence, out.word, rawAlignPairs);
        }
        ai_detail::reconcileTranslationHighlight(out.translation, hlTrans, ctx, out.word, srcRelPos);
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
    return true;
}

} // namespace hoverdict
