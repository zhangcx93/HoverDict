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
                               bool includePhonetic = true, bool includeAlign = true) {
    std::string out = std::string("{\"word\":\"") + r.ex1Word +
        "\",\"typo_of\":\"\"" +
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
                                        bool includeAlign = true) {
    return std::string("{\"word\":\"") + word + "\",\"typo_of\":\"\",\"phonetic\":\"" + phonetic +
           "\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"" + meaning +
           "\",\"in_sentence\":false,\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\"" +
           (includeAlign ? ",\"alignments\":[]" : "") + "}";
}

const char* kThreePanelLayout =
    "The screenshot has 3 panels: (1) the top panel shows surrounding screen/UI context with a hollow red ring + vertical ticks at the cursor, "
    "(2) the bottom-left panel is an unoccluded magnified close-up strip of the cursor line with top/bottom red arrows pointing to cursor X, and "
    "(3) the bottom-right red-framed square is a clean unoccluded close-up centered directly on the exact hovered character/word (with tiny border ticks pointing to the cursor). ";

const char* kVisionWordReadRule =
    "ALWAYS read the exact characters directly from the bottom-right red-framed close-up and bottom-left magnified strip FIRST before consulting any Fast OCR hint. "
    "Fast OCR frequently misreads visually similar characters (especially CJK look-alikes such as 闻/闫, 臭/皇, 己/已, rare/classical/dialect characters, or clipped Latin letters/diacritics) — trust the unoccluded magnified pixels and contextual sense over any Fast OCR hint, and correct \"word\" whenever the pixels differ. "
    "When a Local pixel-stroke glyph match is provided, it comes from a font-independent pixel-stroke geometry matcher on the exact hovered glyph (zero character-frequency bias): if its strokes match the red-framed close-up AND its meaning/context fits the scene, ALWAYS use that exact character (or the natural multi-character term containing it) — NEVER replace a rare/classical/dialect character with a more common look-alike. "
    "Identify the exact word or compound term at the cursor in whatever language it is written (preserve all diacritics/accents such as Turkish ç/ğ/ı/İ/ö/ş/ü; for Chinese/Japanese/Korean extract the natural 1-4 character word/term around the cursor; if surrounded by math equations or code, extract only the meaningful word/identifier at the cursor without surrounding operators/brackets; if split across a line break with a hyphen, join both halves; keep the exact surface word without reducing derived forms; never mistake the red ring itself for 'O' or '0'; if no readable word is at the cursor, set \"word\" to \"\").";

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
            out += "Nearby visible UI/screen text: " + joined;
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
           "{\"word\":\"<exact source word>\",\"typo_of\":\"\",\"phonetic\":\"<tone-marked Pinyin / Kana+IPA / standard IPA>\",\"lemma\":\"<base form if inflected, else empty>\",\"dict_def\":\"<concise POS+def in " + targetLang + " only if offline dict missing, else empty>\",\"context_meaning\":\"<concise 1-line contextual meaning in " + targetLang + ">\",\"in_sentence\":true,"
           "\"sentence\":\"<complete source sentence with [[exact hovered word]]>\",\"translation\":\"<natural translation in " + targetLang + " with [[translated target phrase ONLY]], or empty if sentence is already in " + targetLang + ">\","
           "\"highlight_in_translation\":\"<verbatim translated target phrase without brackets, or empty if no translation>\"" +
           (includeAlignments ? ",\"alignments\":[{\"s\":\"<verbatim source word/minimal phrase>\",\"t\":\"<verbatim translated word/minimal phrase>\"}]" : "") + "}\n"
           "Example 2 (standalone UI/game/desktop label — NOT in a sentence):\n"
           "{\"word\":\"<exact source word>\",\"typo_of\":\"\",\"phonetic\":\"<pronunciation>\",\"lemma\":\"\",\"dict_def\":\"\",\"context_meaning\":\"<domain-specific meaning in " + targetLang + " based on the visual scene and app UI>\",\"in_sentence\":false,"
           "\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\"" +
           (includeAlignments ? ",\"alignments\":[]" : "") + "}";
}

std::string buildPromptExampleJson(const std::string& targetLang) {
    if (const auto* r = matchPromptExampleRow(targetLang)) return formatExample1Json(*r, false);
    return "{\"word\":\"<exact source word>\",\"typo_of\":\"\",\"phonetic\":\"<tone-marked Pinyin / Kana+IPA / standard IPA>\",\"lemma\":\"<base form if inflected, else empty>\",\"dict_def\":\"<concise POS+def in " + targetLang + " only if offline dict missing, else empty>\",\"context_meaning\":\"<concise 1-line contextual meaning in " + targetLang + ">\","
           "\"sentence\":\"<complete source sentence with [[exact target word]]>\",\"translation\":\"<natural translation in " + targetLang + " with [[translated target phrase ONLY]]>\","
           "\"highlight_in_translation\":\"<verbatim translated target phrase without brackets>\","
           "\"alignments\":[{\"s\":\"<verbatim source word/minimal phrase>\",\"t\":\"<verbatim translated word/minimal phrase>\"}]}";
}

std::string buildLocalHoverSystemPrompt(const std::string& targetLang,
                                        bool hasImage,
                                        const std::string& sourceHintLine) {
    const auto* r = matchPromptExampleRow(targetLang);
    std::string ex = r
        ? formatExample1Json(*r, true, /*includePhonetic=*/false, /*includeAlign=*/false)
        : ("{\"word\":\"resilient\",\"typo_of\":\"\",\"phonetic\":\"\",\"lemma\":\"\",\"dict_def\":\"\","
           "\"context_meaning\":\"<concise meaning in " + targetLang + ">\",\"in_sentence\":true,"
           "\"sentence\":\"She remained [[resilient]] despite the setback.\","
           "\"translation\":\"<natural " + targetLang + " translation with [[target phrase ONLY]], or empty if already in " + targetLang + ">\",\"highlight_in_translation\":\"<target phrase>\"}");

    std::string p;
    if (hasImage) {
        p = "You are a fast, precise multilingual visual hover dictionary. "
            "The screenshot has 3 panels: top=screen context with hollow red ring at cursor, "
            "bottom-left=magnified cursor line with red border arrows, bottom-right=red-framed close-up of the exact hovered word/glyph. " +
            sourceHintLine + "\n"
            "Output ONLY valid minified JSON with keys in order: "
            "word, typo_of, phonetic, lemma, dict_def, context_meaning, in_sentence, sentence, translation, highlight_in_translation.\n"
            "Rules:\n"
            "1) word & typo_of: read exact characters from the bottom-right red-framed close-up and bottom-left magnified strip FIRST (trust pixels over any OCR hint; preserve diacritics/surface form; for CJK extract natural 1-4 char term; set \"\" if no readable word at cursor). "
            "Leave typo_of=\"\" by default; ONLY when the offline dictionary has NO entry AND the exact visible text on screen is unmistakably a spelling typo with NO other valid explanation (never proper nouns, slang, technical codes, or OCR misreads), set word to the corrected standard word and typo_of to the exact misspelled surface token.\n";
    } else {
        p = "You are a fast, precise multilingual hover dictionary. "
            "Output ONLY valid minified JSON with keys in order: "
            "word, typo_of, phonetic, lemma, dict_def, context_meaning, in_sentence, sentence, translation, highlight_in_translation.\n"
            "Rules:\n"
            "1) word & typo_of: exact hovered source word and typo_of=\"\" by default. ONLY when the offline dictionary has NO entry AND the token is unmistakably a spelling typo with NO other valid explanation (never proper nouns, slang, technical codes, or valid words), set word to the corrected standard word and typo_of to the misspelled token.\n";
    }
    p += "2) Leave phonetic, lemma, and dict_def as \"\" if offline dictionary already covers them "
         "(otherwise fill IPA or Unicode tone-marked Pinyin, base lemma if inflected, and 1 concise POS+meaning line in " + targetLang + ").\n"
         "3) context_meaning: ultra-concise 1-line " + targetLang + " meaning specific to THIS exact scene/context (no filler).\n"
         "4) If the word is inside a real sentence: set in_sentence=true; `sentence` MUST keep the EXACT ORIGINAL source-language sentence verbatim (NEVER translate `sentence`), trimming unrelated headings/UI noise and any leading chat/live-stream speaker nickname, username, badge, or timestamp (even when on the same line with NO colon, e.g. colored/bold viewer handle before a chat message, unless the hovered word itself is in the nickname), and wrapping ONLY the hovered surface token in [[...]]. "
         "If `sentence` is already in " + targetLang + ", leave `translation`=\"\" and `highlight_in_translation`=\"\". "
         "Otherwise `translation` is a natural, complete " + targetLang + " translation of `sentence` wrapping ONLY the target word's counterpart in [[...]], and `highlight_in_translation` is that exact translated substring without brackets.\n"
         "5) If standalone UI button/menu/tab/icon/heading (NOT a sentence): set in_sentence=false, sentence=\"\", translation=\"\", highlight_in_translation=\"\".\n"
         "Example: " + ex;
    return p;
}

std::string buildSentenceCleanupPromptRule(bool hasImage) {
    if (hasImage) {
        return "Sentence boundary cleanup: any OCR draft excerpt is a rough automated capture and often attaches extra leading/trailing text from adjacent headings/titles, author names, @handles, timestamps, engagement counts, UI buttons/links/badges (e.g. \"Show more\", \"Translate post\"), bullet prefixes, or neighboring unrelated lines/paragraphs. "
               "CHAT / LIVE-STREAM SPEAKER STRIPPING: In live-stream overlays, game chats, and messaging apps (Twitch, Chzzk/치지직, AfreecaTV/SOOP, YouTube Live, Bilibili, Discord, KakaoTalk, Slack, WeChat, etc.), a line frequently starts with a speaker nickname/viewer username (often marked by a badge/icon, distinct color, bold weight, level/role tag, timestamp, or colon — and VERY OFTEN separated from the message by only a space with NO colon, e.g. \"[badge] 닉네임 오늘 방송 몇시야?\" or \"DarkKnight123 gg wp\"). "
               "Use BOTH the screenshot's visual cues (color/weight change, badge icons, spacing, font size, cards, borders) AND linguistic grammar (a leading handle lacking grammatical connection/particles to the utterance) to STRIP any leading speaker nickname/username/badge/timestamp UNLESS the hovered [[word]] itself is inside that nickname! "
               "Isolate ONLY the single true complete sentence or actual spoken chat message containing [[word]] into `sentence` — join wrapped prose lines into one clean line, keep the exact wording without inventing text, discard ALL speaker prefixes/UI chrome/metadata/unrelated lines, and NEVER translate a chat speaker's nickname as part of the sentence.";
    }
    return "Sentence boundary cleanup: the OCR excerpt is a rough automated capture and frequently attaches extra leading/trailing text from adjacent headings/titles, author names, @handles, timestamps, engagement counts, UI buttons/links/badges (e.g. \"Show more\", \"Translate post\"), breadcrumbs, bullet markers, or neighboring unrelated lines/paragraphs/sentences. "
           "CHAT / LIVE-STREAM SPEAKER STRIPPING: If the excerpt is a chat, live-stream, or game-chat line starting with a speaker nickname/username, badge/level tag, or timestamp (either with a colon like \"User123: ...\" OR directly before the message with only a space and no grammatical connection/particle to the utterance), STRIP that leading speaker nickname/prefix UNLESS the hovered [[word]] itself is inside the nickname — NEVER translate a chat speaker's handle as part of the spoken sentence. "
           "FIRST determine whether `word` genuinely sits inside a real sentence/clause/statement (`in_sentence`: true) or only inside a standalone UI label, heading, tag, or metadata (`in_sentence`: false). "
           "When `in_sentence` is true, trim/isolate ONLY the single true complete sentence (or self-contained spoken chat message) containing [[word]] into `sentence` — join wrapped prose lines cleanly with spaces, preserve the real sentence's exact wording without inventing text, and discard ALL attached speaker prefixes, non-sentence noise, headings, metadata, UI chrome, or unrelated adjacent lines/sentences. "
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
        "NEVER bundle 3+ words or clauses; exclude punctuation; copy exact verbatim substrings from `sentence` and `translation` without [[...]] brackets or `...` ellipses (always align explicit spatial/temporal prepositions when their marker appears in the translation, e.g. {\"s\":\"during\",\"t\":\"在\"}, {\"s\":\"across\",\"t\":\"遍布\"}, or for split Chinese `在...中`, emit two pairs sharing `s`: {\"s\":\"in\",\"t\":\"在\"}, {\"s\":\"in\",\"t\":\"中\"})";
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
                                       bool ocrLowConfidence, bool isStandaloneSearch) {
    if (!initialDict || !initialDict->found || (initialDict->senses.empty() && initialDict->rawFallback.empty())) {
        if (isStandaloneSearch) {
            return "Offline dictionary status: missing entry — fill phonetic, lemma (if inflected), and concise dict_def. "
                   "ONLY if the queried word is clearly a spelling typo of a standard dictionary word with no other valid explanation (even if capitalized; never real proper nouns, names, brands, slang, or technical codes/acronyms), set \"word\" to the corrected standard spelling, set \"typo_of\" to the misspelled input, and write ALL remaining fields (phonetic, lemma, dict_def, context_meaning, example sentence wrapping [[corrected word]], translation, alignments) purely for the corrected word as a normal dictionary lookup — NEVER keep the misspelled token in the example sentence or pretend it is a real word; otherwise leave \"typo_of\":\"\".";
        }
        return "Offline dictionary status: missing entry — fill phonetic, lemma (if inflected), and concise dict_def. "
               "ONLY if the exact visible token is clearly a spelling typo of a standard dictionary word with no other valid explanation (even if capitalized; never real proper nouns, names, brands, slang, codes/acronyms, or OCR misreads), set \"word\" to the corrected spelling, set \"typo_of\" to the misspelled token, and write phonetic/dict_def/context_meaning purely for the corrected standard word (do not explain the misspelling as if it were a real word; keep the screen's verbatim token wrapped in [[...]] in `sentence`); otherwise leave \"typo_of\":\"\".";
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
    if (isChineseHeadwordDictSource(initialDict->source, initialDict->phonetic)) {
        return "Offline dictionary status: has Chinese entry for \"" + hw +
               "\" ONLY — if this text is actually Japanese/Korean (not Chinese) OR part of a longer compound, set \"word\" to the true term and fill its Japanese/Korean phonetic and concise dict_def; otherwise leave phonetic/dict_def=\"\".";
    }
    return "Offline dictionary status: already has definitions & phonetic for \"" + hw +
           "\" (leave dict_def=\"\" unless you correct \"word\" to a different term).";
}

std::string buildMarkedOcrExcerptBlock(const OcrHit& ocrHit, double ocrRelPos) {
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
    return wrapWordWithBrackets(rawBlock, ocrHit.word, blockRelPos);
}

std::string buildSourceHintLine(const AppConfig& cfg) {
    return "User commonly reads " + formatSourceLanguagesForPrompt(cfg.sourceLanguages) +
           " (soft hint only — the text at the red ring may be in ANY language such as English, Chinese, Turkish, Arabic, Japanese, etc., or mixed languages, or surrounded by code/math formulas).";
}

std::string buildVisionUserPrompt(const std::string& lead,
                                  const std::string& visionScreenContextBlock,
                                  const OcrHit& ocrHit,
                                  bool ocrHasSafeSentence,
                                  const std::string& dictGapHint) {
    std::string out = lead;
    if (!visionScreenContextBlock.empty()) out += "\n" + visionScreenContextBlock;
    if (!ocrHit.visualGlyphHint.empty()) out += "\n" + ocrHit.visualGlyphHint;
    if (!ocrHit.word.empty() && !ocrHit.ocrContradictedByGlyphMatch) {
        out += ocrHit.isProvisionalCjkChar
            ? "\nFast OCR hint (LOW CONFIDENCE single-char CJK guess — may be a visually similar misread or incomplete compound; verify independently from the red-framed close-up pixels): word=\""
            : "\nFast OCR hint (may be wrong, truncated, or missing diacritics — always trust the magnified close-up pixels): word=\"";
        out += ocrHit.word + "\"";
        if (ocrHasSafeSentence) {
            if (hasSuspiciousOcrSentenceBoundary(ocrHit)) {
                if (!ocrHit.paragraphContext.empty()) {
                    out += "\nRough OCR paragraph excerpt (local sentence boundary looked incomplete — isolate the FULL complete sentence containing the hovered word directly from the screenshot pixels):\n" + ocrHit.paragraphContext;
                } else {
                    out += "\nNote: local OCR truncated the sentence boundary — read the FULL complete sentence containing the hovered word directly from the screenshot pixels.";
                }
            } else {
                const std::string& draftSrc = !ocrHit.paragraphContext.empty()
                    ? ocrHit.paragraphContext
                    : (!ocrHit.sentenceLines.empty() ? ocrHit.sentenceLines : ocrHit.sentence);
                out += "\nRough OCR draft excerpt (may include attached headings, metadata, UI chrome, or adjacent lines — trim to ONLY the real sentence):\n" + draftSrc;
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
        "Output ONLY valid minified JSON with keys in this exact order: {\"word\":\"...\",\"typo_of\":\"...\",\"phonetic\":\"...\",\"lemma\":\"...\",\"dict_def\":\"...\",\"context_meaning\":\"...\",\"in_sentence\":true/false,\"sentence\":\"...\"}";
}

std::string buildCloudHoverSystemPrompt(const std::string& targetLang,
                                        bool hasImage,
                                        const std::string& sourceHintLine,
                                        const std::string& dictGapRule,
                                        const std::string& hoverExamples,
                                        bool includeAlignments) {
    const std::string alignSuffix = includeAlignments ? (", `alignments`=[]") : "";
    const std::string alignRule = includeAlignments ? (" " + buildAlignmentPromptRule(true)) : "";
    const std::string keyOrder = includeAlignments
        ? "word, typo_of, phonetic, lemma, dict_def, context_meaning, in_sentence, sentence, translation, highlight_in_translation, alignments."
        : "word, typo_of, phonetic, lemma, dict_def, context_meaning, in_sentence, sentence, translation, highlight_in_translation.";
    if (hasImage && !includeAlignments) {
        // Concise, zero-redundancy Cloud Vision prompt (~55% fewer prompt tokens than verbose mode)
        // preserving every pixel-reading, CJK-glyph, typo, phonetic, UI-gating & live-chat speaker rule.
        return "You are a fast, precise multilingual visual hover dictionary. " + sourceHintLine + "\n"
               "3-panel image: (1) top=screen context with hollow red ring at cursor, "
               "(2) bottom-left=magnified cursor line with red arrows, "
               "(3) bottom-right=red-framed close-up centered on the exact hovered word/glyph.\n"
               "Rules:\n"
               "1) word: Read exact characters from bottom-right close-up & bottom-left strip FIRST (trust pixels over any OCR hint; if a Local pixel-stroke glyph match fits the close-up, use that exact char — never substitute a common look-alike; preserve diacritics; for CJK/KR extract the natural 1-4 char term; ignore code/math operators; join hyphenated wraps; keep surface form; \"\" if blank).\n"
               "2) typo_of: \"\" by default; ONLY when offline dict is missing AND visible text is unmistakably a spelling typo of a standard word (never proper nouns, slang, codes, or OCR misreads), set `word` to the corrected spelling and `typo_of` to the misspelled token.\n"
               "3) Dict gap-fill: `phonetic` of exact `word` (Unicode tone-marked Pinyin for ZH, Kana+IPA for JA, standard IPA without slashes for EN/KO/TR/EU — NEVER plain Romanization; \"\" for codes/IDs), `lemma` (base form if inflected, else \"\"), `dict_def` (1-2 concise lines in " + targetLang + " with standard English POS prefix like n./v./adj./adv./prep./int./phr., e.g. \"n. 乱码；乱码现象\" — NEVER \"[名词]\" or \"代词+名词：\", ONLY if offline dict missing or word corrected, else \"\").\n"
               "4) context_meaning: concise 1-line " + targetLang + " meaning grounded in THIS exact visual scene/app (put exact game/app/web/UI meaning first).\n"
               "5) Sentence & translation: Set `in_sentence`=true ONLY if hovered word sits inside a real prose/chat/code/math sentence (isolated UI buttons, menus, tabs, icons, or headings MUST set `in_sentence`=false with empty `sentence`/`translation`/`highlight_in_translation`). "
               "When true: isolate ONLY that single sentence/message into `sentence` (join wrapped lines; strip headings, @handles, timestamps, counts, UI chrome; "
               "CHAT / LIVE-STREAM SPEAKER STRIPPING: in Twitch/Chzzk/SOOP/YouTube/Bilibili/Discord/KakaoTalk/game chats, strip leading speaker nicknames, badges, level tags, and timestamps via visual color/weight/badge or grammar EVEN WITH NO COLON unless [[word]] is inside the nickname — never translate a speaker's handle as part of the sentence), wrapping hovered word in [[...]]. "
               "If `sentence` is already in " + targetLang + ", leave `translation`=\"\" and `highlight_in_translation`=\"\"; otherwise translate completely and naturally into " + targetLang + " (zero untranslated common words or slang such as Korean ㅋㅋ->哈哈, zero slash alternatives like A/B; preserve proper nouns/math/code), wrap ONLY the exact counterpart of [[word]] (consistent with `context_meaning`; never highlight an adjacent modifier, verb, or noun even when word order reverses) in [[...]] inside `translation`, and copy it without brackets to `highlight_in_translation`.\n" +
               hoverExamples + "\n"
               "Output ONLY valid minified JSON with keys in exact order: " + keyOrder;
    }
    if (!hasImage && !includeAlignments) {
        return "You are a fast, precise multilingual hover dictionary that understands app, game, desktop, web UI, and prose context.\n"
               "Rules:\n"
               "1) word & typo_of: exact hovered source word; leave `typo_of`=\"\" by default (ONLY when offline dict is missing AND the token is unmistakably a spelling typo with no other valid explanation — never proper nouns, slang, or codes — set `word` to the corrected spelling and `typo_of` to the misspelled token).\n"
               "2) Dict gap-fill: `phonetic` of exact `word` (Unicode tone-marked Pinyin for ZH, Kana+IPA for JA, standard IPA without slashes for others — NEVER plain Romanization; \"\" for codes/IDs), `lemma` (base form if inflected, else \"\"), `dict_def` (1-2 concise lines in " + targetLang + " with standard English POS prefix like n./v./adj./adv./prep./int./phr. ONLY if offline dict missing or word corrected, else \"\").\n"
               "3) context_meaning: concise 1-line " + targetLang + " meaning specific to THIS exact sentence/app/domain (put the exact contextual sense first).\n"
               "4) Sentence & translation: " + buildSentenceCleanupPromptRule(false) + " "
               "When `in_sentence` is true, wrap ONLY the hovered surface word in [[...]] inside `sentence`. If `sentence` is already in " + targetLang + ", leave `translation`=\"\" and `highlight_in_translation`=\"\"; otherwise translate completely and naturally into " + targetLang + " (zero untranslated common words/slang, zero slash alternatives like A/B; preserve proper nouns/math/code), wrap ONLY the exact counterpart of [[word]] (consistent with `context_meaning`; never highlight an adjacent word even when word order reverses) in [[...]], and copy it without brackets to `highlight_in_translation`. "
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
            "2) " + dictGapRule + " " + kHoverTypoFieldRule + "\n"
            "3) Give a concise 1-line `context_meaning` in " + targetLang + " grounded in EVERYTHING you can understand from the visual scene, icons, layout, surrounding controls, and Screen/App metadata — put the exact domain-specific equivalent for THIS scene first (never give generic dictionary lists when the game/app/web/desktop context clearly determines the exact meaning).\n"
            "4) Decide whether the hovered word is genuinely inside a complete prose sentence, dialogue/chat line, tooltip sentence, or code/math statement (`in_sentence`: true — note: technical terms, acronyms, and gene/protein/vector/code identifiers appearing inside a prose sentence STILL have `in_sentence`: true), OR is an isolated UI element — such as a button, menu item, tab, navigation label, desktop icon, app/game title, HUD stat label, or standalone heading (`in_sentence`: false).\n"
            "5) ONLY when `in_sentence` is true: " + buildSentenceCleanupPromptRule(true) + " Wrap the exact hovered surface word occurrence in [[...]] inside `sentence`. If `sentence` is already in " + targetLang + ", keep `sentence` as-is and leave `translation`=\"\", `highlight_in_translation`=\"\"" + alignSuffix + ". Otherwise translate ONLY that cleaned sentence naturally into " + targetLang + " with ZERO untranslated common words (preserve proper nouns, math formulas, code identifiers, or technical acronyms). Inside `translation`, wrap ONLY the exact translated phrase corresponding to [[word]] (consistent with your `context_meaning`) inside [[...]] — NEVER highlight an adjacent modifier, verb, or noun even when word order reverses between languages — and copy that exact translated substring (without brackets) into `highlight_in_translation`." + alignRule + "\n"
            "6) When `in_sentence` is false (word is NOT inside a sentence): you MUST set `\"in_sentence\":false`, `\"sentence\":\"\"`, `\"translation\":\"\"`, `\"highlight_in_translation\":\"\"`" + (includeAlignments ? ", `\"alignments\":[]`" : "") + ". NEVER force a single word, short button label, or adjacent menu items into a fake sentence, and NEVER invent an example sentence that is not on screen.\n" +
            hoverExamples + "\n"
            "Output ONLY valid minified JSON with keys in this exact order: " + keyOrder;
    }
    return "You are a fast, precise multilingual hover dictionary that understands app, game, desktop, web UI, and prose context. "
           "The input may be in any language, mixed languages, or contain inline math formulas or code identifiers. " +
           dictGapRule + " "
           "Use the Screen context (window title, process, desktop/fullscreen state), Nearby visible UI/screen text, and any OCR excerpt to give a concise 1-line `context_meaning` in " + targetLang + " with the exact domain-specific meaning for THIS context first. " +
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
           "Use the Screen context (window title, app process, desktop/fullscreen state) and Nearby visible UI/screen text to infer the exact domain-specific meaning of the hovered word right here in " + targetLang + ". " +
           dictGapRule + " " + kHoverTypoFieldRule + " "
           "Do NOT invent or force a sentence or sentence translation: keep `in_sentence` false, `sentence`/`translation`/`highlight_in_translation` empty, and `alignments` as [].\n" +
           hoverExamples + "\n"
           "Output ONLY valid minified JSON with keys in this exact order: word, typo_of, phonetic, lemma, dict_def, context_meaning, in_sentence, sentence, translation, highlight_in_translation, alignments.";
}

std::string buildSplitTranslatorSystemPrompt(const std::string& targetLang,
                                             const std::string& dictGapRule,
                                             const std::string& exampleJson) {
    return "You are a concise, ultra-accurate multilingual dictionary & translator. "
           "The source text may be in any language, mixed languages, or contain inline math equations or code identifiers. " +
           dictGapRule + " " +
           buildSentenceCleanupPromptRule(false) + " "
           "Give a concise 1-line `context_meaning` of the [[target word]] in " + targetLang + " considering both the cleaned sentence and any Screen/App context. "
           "If the cleaned `sentence` is already in " + targetLang + ", keep `sentence` as-is and leave `translation`=\"\", `highlight_in_translation`=\"\", `alignments`=[]. "
           "Otherwise translate ONLY the cleaned `sentence` into natural, idiomatic " + targetLang + " with ZERO untranslated common words (preserve only proper nouns, math expressions, code identifiers, or technical acronyms). "
           "Inside `translation`, wrap ONLY the exact translated phrase for the [[target word]] (matching your `context_meaning`) in [[...]] — NEVER highlight a neighboring modifier, verb, or noun even when word order reverses between languages. "
           "Copy that exact translated substring (without brackets) into `highlight_in_translation`. " +
           buildAlignmentPromptRule(false) + "\n"
           "Example output: " + exampleJson + "\n"
           "Output ONLY valid minified JSON with keys in this exact order: word, typo_of, phonetic, lemma, dict_def, context_meaning, sentence, translation, highlight_in_translation, alignments.";
}

std::string buildDedicatedMtSentencePrompt(const std::string& targetLang,
                                           const std::string& markedSrc) {
    return "Please accurately translate the following text into " + targetLang + ".\n"
           "The text may be in any language, mixed languages, or contain inline math formulas or code identifiers (keep math symbols/code syntax intact while translating prose naturally). "
           "You must retain the exact same [[...]] delimiters around ONLY the exact translated word or phrase corresponding to the [[...]] target word in the source (never shift [[...]] onto an adjacent word even when word order changes). "
           "Translate naturally and completely with zero untranslated common words (preserve only proper nouns, code symbols, or acronyms). "
           "Output ONLY the translated result without any additional explanation:\n\n" + markedSrc;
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

    outSys = !isCloud
        ? ("You are a fast, concise multilingual dictionary. "
           "Leave typo_of=\"\" by default; ONLY when the offline dictionary has NO entry AND the queried word is unmistakably a spelling typo of a standard word with NO other valid explanation, set word to the corrected standard spelling, set typo_of to the misspelled input, and write ALL other fields (including example sentence wrapping [[corrected word]]) purely for the corrected word as a normal lookup. "
           "Leave phonetic, lemma, and dict_def as \"\" if offline dictionary already covers them (else fill IPA/tone-marked Pinyin, base lemma if inflected, and 1 concise POS+def line in " + effectiveDest + "). "
           "Give a brief explanation in " + effectiveDest + ", ONE short natural example sentence in the SAME language as `word` (wrapping `word` in [[...]]), "
           "its natural " + effectiveDest + " translation (wrapping ONLY the target word's counterpart in [[...]] and copying it to `highlight_in_translation`), and up to 5 key content-word pairs in `alignments`.\n"
           "Example: " + buildPromptExampleJson(effectiveDest) + "\n"
           "Output ONLY valid minified JSON with keys in order: word, typo_of, phonetic, lemma, dict_def, context_meaning, sentence, translation, highlight_in_translation, alignments.")
        : ("You are a concise, high-accuracy multilingual dictionary. "
           "The word may be in any language (English, Chinese, Turkish, Arabic, Japanese, Korean, French, German, etc.). " +
           buildDictGapPromptRule(effectiveDest) + " " + kSearchTypoFieldRule + " "
           "Give a crisp contextual explanation of `word` in " + effectiveDest + ", then ONE natural example sentence in the SAME language as `word` (wrapping `word` in [[...]]), "
           "plus a FULL natural " + effectiveDest + " translation of that example sentence (translate ALL common words into " + effectiveDest + "). "
           "Wrap ONLY the translated counterpart of `word` (matching your explanation) inside [[...]] and copy it to `highlight_in_translation`. " +
           buildAlignmentPromptRule(false) + "\n"
           "Example output: " + buildPromptExampleJson(effectiveDest) + "\n"
           "Output ONLY valid minified JSON with keys in this exact order: word, typo_of, phonetic, lemma, dict_def, context_meaning, sentence, translation, highlight_in_translation, alignments.");
    outUser = "Word: " + trimmed + "\n" + formatDictGapHintForPrompt(initialDict, trimmed, false, /*isStandaloneSearch=*/true);
}

const std::string& getAlignSystemPrompt() {
    static const std::string kAlignSys =
        "Align every meaningful word or minimal compound in S to its EXACT verbatim substring in T (left-to-right order of S).\n"
        "Rules: (1) Output ONLY minified JSON: {\"a\":[{\"s\":\"...\",\"t\":\"...\"}]}. "
        "(2) Prefer single-word pairs (split modifiers, nouns, verbs separately), except indivisible 2-word compounds/idioms. "
        "(3) Skip omitted articles/particles (a/an/the/of); never map an article to a noun or a content word to a lone particle like 的/那/这. "
        "(4) If a word/term repeats in S, emit a pair for EACH occurrence in left-to-right order (even if T merged them). "
        "(5) Never map a single word to a whole clause. For split prepositions like 在...中, emit two pairs sharing `s`: {\"s\":\"amidst\",\"t\":\"在\"},{\"s\":\"amidst\",\"t\":\"中\"}.\n"
        "Example:\n"
        "S: The ephemeral beauty of cherry blossoms feels remarkably resilient amidst the bustle of spring.\n"
        "T: 樱花转瞬即逝的美，在春日喧嚣中显得格外坚韧。\n"
        "{\"a\":[{\"s\":\"ephemeral\",\"t\":\"转瞬即逝\"},{\"s\":\"beauty\",\"t\":\"美\"},{\"s\":\"cherry blossoms\",\"t\":\"樱花\"},{\"s\":\"feels\",\"t\":\"显得\"},{\"s\":\"remarkably\",\"t\":\"格外\"},{\"s\":\"resilient\",\"t\":\"坚韧\"},{\"s\":\"amidst\",\"t\":\"在\"},{\"s\":\"amidst\",\"t\":\"中\"},{\"s\":\"bustle\",\"t\":\"喧嚣\"},{\"s\":\"spring\",\"t\":\"春日\"}]}";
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
