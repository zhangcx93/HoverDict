#include "common/config.h"
#include "common/i18n.h"
#include "common/json_lite.h"
#include "common/startup.h"
#include "common/types.h"
#include "common/utf8.h"
#include "ai/ai_client.h"
#include "ai/http_client.h"
#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "common/log.h"
#include "dict/dict_downloader.h"
#include "dict/dict_manager.h"
#include "dict/hdict_reader.h"
#include "dict/lemmatizer.h"
#include "dict/mdx_reader.h"
#include "dict/stardict_reader.h"
#include "input/hotkey_monitor.h"
#include "ocr/sentence_extractor.h"
#include "ui/layout.h"
#include "ui/popup_layout.h"
#include "ui/speaker_controller.h"
#include "ui/typography.h"
#include "ui/word_highlight_core.h"

#include <miniz.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

using namespace hoverdict;

static int gFailures = 0;

#define EXPECT_TRUE(cond) do { \
    if (!(cond)) { \
        std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " expected true: " << #cond << "\n"; \
        ++gFailures; \
    } \
} while (0)

#define EXPECT_EQ(a, b) do { \
    auto _va = (a); auto _vb = (b); \
    if (!(_va == _vb)) { \
        std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " expected equal: " << #a << " vs " << #b << "\n"; \
        ++gFailures; \
    } \
} while (0)

static void testJson() {
    std::string raw = R"({"word":"ephemeral","zh":"\u8f6c\u77ac\u5373\u901d","arr":[1,true,null,-3.5]})";
    JsonValue v;
    EXPECT_TRUE(JsonValue::parse(raw, v));
    EXPECT_TRUE(v.isObject());
    EXPECT_EQ(v.get("word").asString(), std::string("ephemeral"));
    EXPECT_EQ(v.get("zh").asString(), std::string("\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D")); // 转瞬即逝
    EXPECT_EQ(v.get("arr").asArray().size(), static_cast<size_t>(4));
    EXPECT_EQ(v.get("arr").asArray()[0].asInt(), 1);
    EXPECT_TRUE(v.get("arr").asArray()[1].asBool());
    EXPECT_TRUE(v.get("arr").asArray()[2].isNull());

    JsonValue roundtrip;
    EXPECT_TRUE(JsonValue::parse(v.dump(2), roundtrip));
    EXPECT_EQ(roundtrip.get("zh").asString(), v.get("zh").asString());
}

static void testLemmatizer() {
    auto contains = [](const std::vector<std::string>& v, const std::string& target) {
        for (const auto& s : v) if (s == target) return true;
        return false;
    };
    EXPECT_TRUE(contains(generateLemmaCandidates("Running"), "run"));
    EXPECT_TRUE(contains(generateLemmaCandidates("children"), "child"));
    EXPECT_TRUE(contains(generateLemmaCandidates("went"), "go"));
    EXPECT_TRUE(contains(generateLemmaCandidates("studies"), "study"));
    EXPECT_TRUE(contains(generateLemmaCandidates("stopped"), "stop"));
    EXPECT_TRUE(contains(generateLemmaCandidates("making"), "make"));
    EXPECT_TRUE(contains(generateLemmaCandidates("happiest"), "happy"));
    EXPECT_TRUE(contains(generateLemmaCandidates("better"), "good"));
    EXPECT_TRUE(contains(generateLemmaCandidates("don't"), "do"));
}

static void testSentenceExtraction() {
    EXPECT_EQ(cleanLookupToken("\"ephemeral,\""), std::string("ephemeral"));
    EXPECT_EQ(cleanLookupToken("author's."), std::string("author"));
    EXPECT_EQ(cleanLookupToken("(well-known)"), std::string("well-known"));

    // Simulate a 2-column PDF layout: left column paragraph + right column sidebar!
    std::vector<OcrLineBox> lines;

    // Left column line 1: "Dr. Smith noted that the"
    OcrLineBox l1;
    l1.screenRect = { 100, 200, 420, 220 };
    l1.words = {
        { "Dr.",   { 100, 200, 130, 220 } },
        { "Smith", { 136, 200, 190, 220 } },
        { "noted", { 196, 200, 250, 220 } },
        { "that",  { 256, 200, 298, 220 } },
        { "the",   { 304, 200, 340, 220 } },
    };
    lines.push_back(l1);

    // Left column line 2: "ephemeral glow fades fast. Next"
    OcrLineBox l2;
    l2.screenRect = { 100, 228, 430, 248 };
    l2.words = {
        { "ephemeral", { 100, 228, 210, 248 } },
        { "glow",      { 216, 228, 260, 248 } },
        { "fades",     { 266, 228, 320, 248 } },
        { "fast.",     { 326, 228, 372, 248 } },
        { "Next",      { 380, 228, 430, 248 } },
    };
    lines.push_back(l2);

    // Unrelated right column sidebar on same Y rows — must NOT bleed into sentence!
    OcrLineBox sidebar;
    sidebar.screenRect = { 650, 200, 880, 220 };
    sidebar.words = {
        { "SIDEBAR", { 650, 200, 740, 220 } },
        { "NOTES",   { 748, 200, 820, 220 } },
    };
    lines.push_back(sidebar);

    OcrHit hit = extractHoveredWordAndSentence(lines, 145, 238, 96);
    EXPECT_TRUE(hit.found);
    EXPECT_EQ(hit.word, std::string("ephemeral"));
    // "Dr." must NOT prematurely split the sentence, and "Next" after "fast." must NOT be included!
    EXPECT_EQ(hit.sentence, std::string("Dr. Smith noted that the ephemeral glow fades fast."));
    EXPECT_TRUE(hit.sentence.find("SIDEBAR") == std::string::npos);
    EXPECT_TRUE(!hit.paragraphRect.empty());

    // Hyphenated line-break word reassembly ("repre-\nsentations" -> "representations")
    // AND compound preservation ("compartment-\nspecific" -> "compartment-specific").
    std::vector<OcrLineBox> hLines;
    OcrLineBox hl1;
    hl1.screenRect = { 100, 300, 620, 320 };
    hl1.words = {
        { "suggesting", { 100, 300, 210, 320 } },
        { "that",       { 218, 300, 260, 320 } },
        { "repre-",     { 540, 300, 620, 320 } },
    };
    OcrLineBox hl2;
    hl2.screenRect = { 100, 328, 620, 348 };
    hl2.words = {
        { "sentations", { 100, 328, 200, 348 } },
        { "change",     { 208, 328, 280, 348 } },
        { "in",         { 288, 328, 310, 348 } },
        { "compartment-", { 480, 328, 620, 348 } },
    };
    OcrLineBox hl3;
    hl3.screenRect = { 100, 356, 360, 376 };
    hl3.words = {
        { "specific",   { 100, 356, 180, 376 } },
        { "ways.",      { 188, 356, 250, 376 } },
    };
    hLines = { hl1, hl2, hl3 };

    auto fakeDict = [](const std::string& w) -> bool {
        std::string l = toLowerAscii(w);
        return l == "representations" || l == "representation" ||
               l == "compartment" || l == "specific";
    };

    // Hovering first half "repre-" -> picks full "representations"
    OcrHit hFirst = extractHoveredWordAndSentence(hLines, 575, 310, 96, fakeDict);
    EXPECT_TRUE(hFirst.found);
    EXPECT_EQ(hFirst.word, std::string("representations"));
    EXPECT_EQ(hFirst.sentence, std::string("suggesting that representations change in compartment-specific ways."));

    // Hovering second half "sentations" -> picks full "representations"
    OcrHit hSecond = extractHoveredWordAndSentence(hLines, 140, 338, 96, fakeDict);
    EXPECT_TRUE(hSecond.found);
    EXPECT_EQ(hSecond.word, std::string("representations"));

    // Hovering hyphenated compound across line break ("compartment-" + "specific") -> preserves hyphen!
    OcrHit hComp = extractHoveredWordAndSentence(hLines, 530, 338, 96, fakeDict);
    EXPECT_TRUE(hComp.found);
    EXPECT_EQ(hComp.word, std::string("compartment-specific"));

    // Standalone trailing hyphen token ("repre" + "-" + "sentations") and Unicode U+2010 hyphen
    std::vector<OcrLineBox> hSplit = {
        { "", { { "that", { 100, 400, 140, 420 } }, { "repre", { 150, 400, 200, 420 } }, { "-", { 202, 400, 210, 420 } } }, { 100, 400, 210, 420 } },
        { "", { { "sentations", { 100, 428, 200, 448 } }, { "work.", { 208, 428, 260, 448 } } }, { 100, 428, 260, 448 } }
    };
    OcrHit hSplitHit = extractHoveredWordAndSentence(hSplit, 175, 410, 96, fakeDict);
    EXPECT_TRUE(hSplitHit.found);
    EXPECT_EQ(hSplitHit.word, std::string("representations"));
    EXPECT_EQ(hSplitHit.sentence, std::string("that representations work."));
}

static void testHighlightAndLlmParsing() {
    auto hl = parseHighlightMarkers("樱花[[转瞬即逝]]的美在几天内便会消逝。");
    EXPECT_EQ(hl.text, std::string("樱花转瞬即逝的美在几天内便会消逝。"));
    EXPECT_EQ(hl.highlights.size(), static_cast<size_t>(1));
    EXPECT_EQ(hl.text.substr(hl.highlights[0].start, hl.highlights[0].length), std::string("转瞬即逝"));

    auto enHl = highlightWordInSentence("The ephemeral beauty fades.", "ephemeral");
    EXPECT_EQ(enHl.highlights.size(), static_cast<size_t>(1));
    EXPECT_EQ(enHl.text.substr(enHl.highlights[0].start, enHl.highlights[0].length), std::string("ephemeral"));

    // Highlight sanitization: surrounding spaces & outer punctuation must NEVER be selected
    auto spacedEn = parseHighlightMarkers("The [[ ephemeral ]] beauty fades.");
    EXPECT_EQ(spacedEn.text, std::string("The ephemeral beauty fades."));
    EXPECT_EQ(spacedEn.highlights.size(), static_cast<size_t>(1));
    EXPECT_EQ(spacedEn.text.substr(spacedEn.highlights[0].start, spacedEn.highlights[0].length), std::string("ephemeral"));

    auto quotedEn = parseHighlightMarkers("Their [[\"analytical,\"]] approach worked.");
    EXPECT_EQ(quotedEn.highlights.size(), static_cast<size_t>(1));
    EXPECT_EQ(quotedEn.text.substr(quotedEn.highlights[0].start, quotedEn.highlights[0].length), std::string("analytical"));

    auto spacedZh = parseHighlightMarkers("高速光纤网络已[[ 遍布 ]]各大城市。");
    EXPECT_EQ(spacedZh.highlights.size(), static_cast<size_t>(1));
    EXPECT_EQ(spacedZh.text.substr(spacedZh.highlights[0].start, spacedZh.highlights[0].length), std::string("遍布"));

    auto hyphenEn = highlightWordInSentence("This is a \"non-interactive\" overlay.", " non-interactive ");
    EXPECT_EQ(hyphenEn.highlights.size(), static_cast<size_t>(1));
    EXPECT_EQ(hyphenEn.text.substr(hyphenEn.highlights[0].start, hyphenEn.highlights[0].length), std::string("non-interactive"));

    std::string rawLlm = "<think>reasoning here</think>\n```json\n{\"word\":\"ephemeral\",\"translation\":\"[[短暂]]\"}\n```";
    std::string extracted = extractJsonFromLlmOutput(rawLlm);
    JsonValue obj;
    EXPECT_TRUE(JsonValue::parse(extracted, obj));
    EXPECT_EQ(obj.get("word").asString(), std::string("ephemeral"));

    // AI word sanitization & OCR-to-AI word replacement policy
    EXPECT_EQ(sanitizeAiWord("  \"[[Protenix]].\" "), std::string("Protenix"));
    EXPECT_EQ(sanitizeAiWord("C++"), std::string("C++"));
    EXPECT_EQ(sanitizeAiWord("non-interactive"), std::string("non-interactive"));
    EXPECT_EQ(sanitizeAiWord("machine learning"), std::string("machine learning"));
    EXPECT_EQ(sanitizeAiWord("This is a full sentence hallucination."), std::string(""));
    EXPECT_EQ(sanitizeAiWord("foo\nbar"), std::string(""));
    EXPECT_EQ(sanitizeAiWord("..."), std::string(""));

    DictEntry missingDict;
    missingDict.found = false;
    DictEntry foundSimple;
    foundSimple.found = true;
    foundSimple.headword = "reader";
    DictEntry foundInflected;
    foundInflected.found = true;
    foundInflected.headword = "running";
    foundInflected.lemma = "run";

    EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("ififiPr", missingDict, "Protenix"));
    EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("facil", missingDict, "facilitate"));
    EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("reader", foundSimple, "render"));
    EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("protein", foundSimple, "Protenix"));
    EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("protenIx", missingDict, "Protenix"));
    EXPECT_TRUE(!shouldReplaceOcrWordWithAiWord("running", foundInflected, "run"));
    EXPECT_TRUE(!shouldReplaceOcrWordWithAiWord("Reader", foundSimple, "reader"));
    EXPECT_TRUE(!shouldReplaceOcrWordWithAiWord("reader", foundSimple, "The reader finished the book."));

    // End-to-end JSON parsing for OCR misread ("ififiPr" -> "Protenix")
    OcrHit badOcr;
    badOcr.found = true;
    badOcr.word = "ififiPr";
    badOcr.sentence = "ififiPr";
    AiExplainResult protRes;
    EXPECT_TRUE(parseAiExplainJson(
        R"({"word":"Protenix","sentence":"源的Protenix之上。","translation":"源的[[Protenix]]之上。","highlight_in_translation":"Protenix","context_meaning":"科研模型平台"})",
        badOcr, protRes));
    EXPECT_EQ(protRes.word, std::string("Protenix"));
    EXPECT_EQ(protRes.sentence.highlights.size(), static_cast<size_t>(1));
    EXPECT_EQ(protRes.sentence.text.substr(protRes.sentence.highlights[0].start, protRes.sentence.highlights[0].length),
              std::string("Protenix"));

    // Recovery when model leaves wrong OCR token in `word` but marks [[Protenix]] in `sentence`
    AiExplainResult recoveredRes;
    EXPECT_TRUE(parseAiExplainJson(
        R"({"word":"ififiPr","sentence":"源的[[Protenix]]之上。","translation":"源的[[Protenix]]之上。","context_meaning":"科研模型平台"})",
        badOcr, recoveredRes));
    EXPECT_EQ(recoveredRes.word, std::string("Protenix"));

    // Blank-area Vision fallback: empty word must stay empty
    OcrHit emptyOcr;
    AiExplainResult blankRes;
    EXPECT_TRUE(!parseAiExplainJson(R"({"word":"","sentence":"","translation":"","context_meaning":""})", emptyOcr, blankRes));
    AiExplainResult blankNoteRes;
    EXPECT_TRUE(parseAiExplainJson(R"({"word":"","sentence":"","translation":"","context_meaning":"无可读单词"})", emptyOcr, blankNoteRes));
    EXPECT_EQ(blankNoteRes.word, std::string(""));

    // Lemma-aware sentence highlighting & surface-word reconciliation on AI corrections
    auto facHl = highlightWordInSentence("Tools facilitating rapid learning are helpful.", "facilitate");
    EXPECT_EQ(facHl.highlights.size(), static_cast<size_t>(1));
    EXPECT_EQ(facHl.text.substr(facHl.highlights[0].start, facHl.highlights[0].length), std::string("facilitating"));

    auto wentHl = highlightWordInSentence("She went home early.", "go");
    EXPECT_EQ(wentHl.highlights.size(), static_cast<size_t>(1));
    EXPECT_EQ(wentHl.text.substr(wentHl.highlights[0].start, wentHl.highlights[0].length), std::string("went"));

    // OCR misread "facil" -> model returned base form "facilitate" while sentence contains "facilitating":
    // recover "facilitating" so downstream lookup runs full lemmatization and shows "← facilitate"!
    OcrHit facilOcr;
    facilOcr.found = true;
    facilOcr.word = "facil";
    facilOcr.sentence = "Tools facil rapid learning.";
    AiExplainResult facilRes;
    EXPECT_TRUE(parseAiExplainJson(
        R"({"word":"facilitate","sentence":"Tools facilitating rapid learning are helpful.","translation":"[[促进]]快速学习的工具很有用。","highlight_in_translation":"促进","context_meaning":"促进；使便利"})",
        facilOcr, facilRes));
    EXPECT_EQ(facilRes.word, std::string("facilitating"));

    // OCR misread "repre" -> model returned base "representation" or over-stemmed "represent" while
    // sentence contains "representations": recover "representations"!
    OcrHit repreOcr;
    repreOcr.found = true;
    repreOcr.word = "repre";
    repreOcr.sentence = "suggesting that repre change.";
    AiExplainResult reprLemRes;
    EXPECT_TRUE(parseAiExplainJson(
        R"({"word":"representation","sentence":"suggesting that representations within L5 neurons could change.","translation":"表明 L5 神经元内部的[[表征]]可能发生变化。","highlight_in_translation":"表征","context_meaning":"神经表征"})",
        repreOcr, reprLemRes));
    EXPECT_EQ(reprLemRes.word, std::string("representations"));

    AiExplainResult reprStemRes;
    EXPECT_TRUE(parseAiExplainJson(
        R"({"word":"represent","sentence":"suggesting that representations within L5 neurons could change.","translation":"表明 L5 神经元内部的[[表征]]可能发生变化。","highlight_in_translation":"表征","context_meaning":"神经表征"})",
        repreOcr, reprStemRes));
    EXPECT_EQ(reprStemRes.word, std::string("representations"));

    // Guard: when OCR already matched "representations" (found in dict) and the sentence contains
    // "representations", never let the VLM overwrite it with over-stemmed "represent"!
    DictEntry foundRepr;
    foundRepr.found = true;
    foundRepr.headword = "representations";
    foundRepr.lemma = "representation";
    EXPECT_TRUE(!shouldReplaceOcrWordWithAiWord(
        "representations", foundRepr, "represent",
        "suggesting that representations within L5 neurons could change."));
    EXPECT_TRUE(!shouldReplaceOcrWordWithAiWord(
        "representations", foundRepr, "representation",
        "suggesting that representations within L5 neurons could change."));
    // Real OCR typo ("reader" -> "render") where sentence has "render" still replaces cleanly!
    EXPECT_TRUE(shouldReplaceOcrWordWithAiWord(
        "reader", foundSimple, "render",
        "The GPU can render frames smoothly."));
}

static void testPopupDynamicExpansionAndPrefetchDefaults() {
    // 1) Default shortcut is Ctrl+Shift+Alt with automatic prefetch ON; single key auto-disables prefetch!
    AppConfig defCfg;
    EXPECT_EQ(defCfg.shortcutVks.size(), static_cast<size_t>(3));
    EXPECT_EQ(formatShortcut(defCfg.shortcutVks), std::string("Ctrl+Shift+Alt"));
    EXPECT_TRUE(defCfg.shouldPrefetchOnPress());

    AppConfig singleKeyCfg = defCfg;
    singleKeyCfg.shortcutVks = { VK_CONTROL };
    EXPECT_TRUE(!singleKeyCfg.shouldPrefetchOnPress());
    singleKeyCfg.prefetchMode = "on";
    EXPECT_TRUE(singleKeyCfg.shouldPrefetchOnPress());

    RectI mon{ 0, 0, 2560, 1440 };
    RectI work{ 0, 0, 2560, 1400 };

    // 2) Word near top-middle -> placed BELOW word with generous position-computed expand room (~740 DIPs on 1440p)
    RectI wordTop{ 500, 300, 590, 322 };
    auto p1 = computePopupPlacement(wordTop, mon, work, false, 96, 396.0f, 96.0f, 440.0f, 140.0f);
    EXPECT_TRUE(p1.placedBelow);
    EXPECT_EQ(p1.initialHeightDip, 140.0f);
    EXPECT_TRUE(p1.cardTopPx >= wordTop.bottom);
    EXPECT_TRUE(p1.maxExpandHeightDip > 600.0f);

    // Medium AI result (520 DIPs) fits within position-computed room -> expands directly, zero scroll needed!
    auto dMed = decideOnlineTransition(p1, p1.initialHeightDip, 520.0f);
    EXPECT_TRUE(dMed.shouldAnimateExpand);
    EXPECT_EQ(dMed.targetHeightDip, 520.0f);
    EXPECT_EQ(dMed.maxScrollDip, 0.0f);

    // Very large AI result (980 DIPs) exceeds position-computed height -> expands directly to maxExpandHeightDip AND enables scroll!
    auto dHuge = decideOnlineTransition(p1, p1.initialHeightDip, 980.0f);
    EXPECT_TRUE(dHuge.shouldAnimateExpand);
    EXPECT_EQ(dHuge.targetHeightDip, p1.maxExpandHeightDip);
    EXPECT_TRUE(dHuge.maxScrollDip > 200.0f);

    // 3) Word lower down (y=980) -> smaller available room downward, so maxExpandHeightDip adapts to position!
    RectI wordLower{ 500, 980, 590, 1002 };
    auto pLow = computePopupPlacement(wordLower, mon, work, false, 96, 396.0f, 96.0f, 440.0f, 140.0f);
    EXPECT_TRUE(pLow.placedBelow);
    EXPECT_TRUE(pLow.maxExpandHeightDip < p1.maxExpandHeightDip);
    auto dLow = decideOnlineTransition(pLow, pLow.initialHeightDip, 600.0f);
    EXPECT_TRUE(dLow.shouldAnimateExpand);
    EXPECT_EQ(dLow.targetHeightDip, pLow.maxExpandHeightDip);
    EXPECT_TRUE(dLow.maxScrollDip > 150.0f);

    // 4) Word near bottom edge (e.g. game subtitles at y=1340) -> placed ABOVE word, anchored bottom edge,
    //    expands directly UPWARD to readable height (keeping subtitle uncovered) and scrolls beyond!
    RectI wordBottom{ 500, 1340, 590, 1362 };
    auto p2 = computePopupPlacement(wordBottom, mon, work, false, 96, 396.0f, 96.0f, 440.0f, 140.0f);
    EXPECT_TRUE(!p2.placedBelow);
    EXPECT_TRUE(p2.anchorBottomPx <= wordBottom.top);
    EXPECT_TRUE(p2.maxExpandHeightDip > 500.0f);

    auto dAbove = decideOnlineTransition(p2, p2.initialHeightDip, 380.0f);
    EXPECT_TRUE(dAbove.shouldAnimateExpand);
    EXPECT_EQ(dAbove.targetHeightDip, 380.0f);
    EXPECT_EQ(dAbove.maxScrollDip, 0.0f);
}

static void writeBE16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>(v & 0xFF));
}
static void writeBE32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>(v & 0xFF));
}
static void writeBE64(std::vector<uint8_t>& b, uint64_t v) {
    writeBE32(b, static_cast<uint32_t>(v >> 32));
    writeBE32(b, static_cast<uint32_t>(v & 0xFFFFFFFFu));
}

static void testStarDictAndMdxRoundTrip() {
    wchar_t tmpDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpDir);
    std::wstring base = std::wstring(tmpDir) + L"hoverdict_test_";

    // --- 1) StarDict round-trip test (.ifo + .idx + .dict) ---
    {
        std::wstring ifo = base + L"sd.ifo";
        std::wstring idx = base + L"sd.idx";
        std::wstring dict = base + L"sd.dict";

        std::string def = "adj. fleeting; short-lived";
        {
            std::ofstream df(dict, std::ios::binary);
            df.write(def.data(), static_cast<std::streamsize>(def.size()));
        }
        {
            std::vector<uint8_t> ib;
            const char* w = "ephemeral";
            ib.insert(ib.end(), w, w + std::strlen(w) + 1);
            writeBE32(ib, 0);
            writeBE32(ib, static_cast<uint32_t>(def.size()));
            std::ofstream xf(idx, std::ios::binary);
            xf.write(reinterpret_cast<const char*>(ib.data()), static_cast<std::streamsize>(ib.size()));
        }
        {
            std::ofstream f(ifo);
            f << "StarDict's dict ifo file\nversion=2.4.2\nwordcount=1\nidxfilesize=18\n"
              << "bookname=UnitTestSD\nsametypesequence=m\n";
        }

        StarDictReader sd;
        EXPECT_TRUE(sd.open(ifo));
        DictEntry e;
        EXPECT_TRUE(sd.lookupExact("ephemeral", e));
        EXPECT_EQ(e.source, std::string("UnitTestSD"));
        EXPECT_TRUE(!e.senses.empty());
        EXPECT_EQ(e.senses[0].pos, std::string("adj."));

        DeleteFileW(ifo.c_str());
        DeleteFileW(idx.c_str());
        DeleteFileW(dict.c_str());
    }

    // --- 2) MDict v2.0 (.mdx) zlib round-trip test (including @@@LINK redirect!) ---
    {
        std::wstring mdxPath = base + L"test.mdx";
        auto zlibBlock = [](const std::vector<uint8_t>& raw) {
            mz_ulong cLen = mz_compressBound(static_cast<mz_ulong>(raw.size()));
            std::vector<uint8_t> comp(cLen);
            mz_compress(comp.data(), &cLen, raw.data(), static_cast<mz_ulong>(raw.size()));
            comp.resize(cLen);
            std::vector<uint8_t> blk;
            writeBE32(blk, 0x02000000u); // zlib
            writeBE32(blk, 0x00000000u); // adler32 placeholder
            blk.insert(blk.end(), comp.begin(), comp.end());
            return blk;
        };

        std::wstring xmlW = L"<Dictionary GeneratedByEngineVersion=\"2.0\" Encoding=\"UTF-8\" Encrypted=\"0\" Title=\"UnitTestMDX\" />";
        std::vector<uint8_t> hdrBytes(xmlW.size() * 2);
        std::memcpy(hdrBytes.data(), xmlW.data(), hdrBytes.size());

        // Records: "<b>n.</b> fleeting beauty" and "@@@LINK=ephemeral"
        std::string rec0 = "<div>n. fleeting beauty</div>";
        std::string rec1 = "@@@LINK=ephemeral";
        std::vector<uint8_t> recRaw;
        recRaw.insert(recRaw.end(), rec0.begin(), rec0.end());
        recRaw.push_back(0);
        uint64_t rec1Off = recRaw.size();
        recRaw.insert(recRaw.end(), rec1.begin(), rec1.end());
        recRaw.push_back(0);
        auto recBlk = zlibBlock(recRaw);

        // Key block: ("ephemeral", 0) and ("ephemera", rec1Off)
        std::vector<uint8_t> kbRaw;
        writeBE64(kbRaw, 0);
        for (char c : std::string("ephemeral")) kbRaw.push_back(static_cast<uint8_t>(c));
        kbRaw.push_back(0);
        writeBE64(kbRaw, rec1Off);
        for (char c : std::string("ephemera")) kbRaw.push_back(static_cast<uint8_t>(c));
        kbRaw.push_back(0);
        auto kbComp = zlibBlock(kbRaw);

        // Key block info (1 block)
        std::vector<uint8_t> kbiRaw;
        writeBE64(kbiRaw, 2);
        writeBE16(kbiRaw, 9);
        for (char c : std::string("ephemeral")) kbiRaw.push_back(static_cast<uint8_t>(c));
        kbiRaw.push_back(0);
        writeBE16(kbiRaw, 8);
        for (char c : std::string("ephemera")) kbiRaw.push_back(static_cast<uint8_t>(c));
        kbiRaw.push_back(0);
        writeBE64(kbiRaw, kbComp.size());
        writeBE64(kbiRaw, kbRaw.size());
        auto kbiComp = zlibBlock(kbiRaw);

        std::vector<uint8_t> mdx;
        writeBE32(mdx, static_cast<uint32_t>(hdrBytes.size()));
        mdx.insert(mdx.end(), hdrBytes.begin(), hdrBytes.end());
        writeBE32(mdx, 0); // header adler32

        // Keyword section header (v2: 5 x uint64 + 4B adler)
        writeBE64(mdx, 1);
        writeBE64(mdx, 2);
        writeBE64(mdx, kbiRaw.size());
        writeBE64(mdx, kbiComp.size());
        writeBE64(mdx, kbComp.size());
        writeBE32(mdx, 0);

        mdx.insert(mdx.end(), kbiComp.begin(), kbiComp.end());
        mdx.insert(mdx.end(), kbComp.begin(), kbComp.end());

        // Record section header (v2: 4 x uint64) + 1 block info (16B) + block
        writeBE64(mdx, 1);
        writeBE64(mdx, 2);
        writeBE64(mdx, 16);
        writeBE64(mdx, recBlk.size());
        writeBE64(mdx, recBlk.size());
        writeBE64(mdx, recRaw.size());
        mdx.insert(mdx.end(), recBlk.begin(), recBlk.end());

        {
            std::ofstream mf(mdxPath, std::ios::binary);
            mf.write(reinterpret_cast<const char*>(mdx.data()), static_cast<std::streamsize>(mdx.size()));
        }

        MdxReader mr;
        EXPECT_TRUE(mr.open(mdxPath));
        DictEntry e;
        EXPECT_TRUE(mr.lookupExact("ephemera", e)); // Follows @@@LINK=ephemeral!
        EXPECT_EQ(e.source, std::string("UnitTestMDX"));
        EXPECT_TRUE(!e.senses.empty());
        EXPECT_EQ(e.senses[0].pos, std::string("n."));

        DeleteFileW(mdxPath.c_str());
    }
}

static void testRealHdictIfPresent() {
    std::string pathUtf8 = "C:/Users/ChunxiZhang/Project/HoverDict/release/dicts/ecdict.hdict";
    std::wstring path = L"C:\\Users\\ChunxiZhang\\Project\\HoverDict\\release\\dicts\\ecdict.hdict";
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        pathUtf8 = "C:/Users/ChunxiZhang/Project/HoverDict/build/dicts/ecdict.hdict";
        path = L"C:\\Users\\ChunxiZhang\\Project\\HoverDict\\build\\dicts\\ecdict.hdict";
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    }

    DictManager mgr;
    mgr.loadFromPaths({ pathUtf8 });
    auto info = mgr.loadedInfo();
    EXPECT_EQ(info.size(), static_cast<size_t>(1));
    EXPECT_TRUE(info[0].entries > 700000);

    const char* words[] = { "ephemeral", "ubiquitous", "running", "children", "went", "pragmatic", "resilient", "representations" };
    auto t0 = std::chrono::steady_clock::now();
    for (const char* w : words) {
        DictEntry e = mgr.lookup(w);
        EXPECT_TRUE(e.found);
        EXPECT_TRUE(!e.senses.empty() || !e.rawFallback.empty());
    }
    auto t1 = std::chrono::steady_clock::now();
    double avgUs = std::chrono::duration<double, std::micro>(t1 - t0).count() / std::size(words);
    std::cout << "Real ECDICT (" << info[0].entries << " entries) avg lookup: " << avgUs << " us\n";

    // Verify lemma enrichment on real ECDICT:
    // - "representations" inherits tags ("CET6 · TOEFL") from "representation" and keeps lemma="representation"
    // - "went" enriches pure stub ("go的过去式") with actual senses of "go" while keeping lemma="go"
    DictEntry reprE = mgr.lookup("representations");
    EXPECT_TRUE(reprE.found);
    EXPECT_EQ(reprE.lemma, std::string("representation"));
    EXPECT_TRUE(!reprE.tags.empty());
    DictEntry wentE = mgr.lookup("went");
    EXPECT_TRUE(wentE.found);
    EXPECT_EQ(wentE.lemma, std::string("go"));
    EXPECT_TRUE(wentE.senses.size() >= 2);

    // Concurrent multi-thread lookup + live reload stress test (verifies lock-free snapshot & LRU stability)
    std::atomic<bool> failed{ false };
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&]() {
            for (int i = 0; i < 400; ++i) {
                DictEntry e = mgr.lookup(words[i % std::size(words)]);
                if (!e.found) failed.store(true);
            }
        });
    }
    mgr.loadFromPaths({ pathUtf8 });
    for (auto& th : readers) th.join();
    EXPECT_TRUE(!failed.load());
}

static void testHotkeyMonitorReliability() {
    struct MockEnv {
        uint64_t nowMs = 1000;
        std::array<bool, 256> physDown{};
        POINT cursor{ 500, 400 };
        bool timerActive = false;
        int timerSetCount = 0;
        struct Ev { UINT msg; int x; int y; };
        std::vector<Ev> events;

        int countMsg(UINT msg) const {
            int n = 0;
            for (const auto& e : events) if (e.msg == msg) ++n;
            return n;
        }
        void clearEvents() { events.clear(); }
    };

    auto makeHooks = [](MockEnv& env) {
        HotkeyMonitor::TestHooks h{};
        h.ctx = &env;
        h.nowTickMs = [](void* c) -> uint64_t { return static_cast<MockEnv*>(c)->nowMs; };
        h.isVkPhysicallyDown = [](void* c, int vk) -> bool {
            return (vk >= 0 && vk < 256) ? static_cast<MockEnv*>(c)->physDown[vk] : false;
        };
        h.getCursorPos = [](void* c) -> POINT { return static_cast<MockEnv*>(c)->cursor; };
        h.postEvent = [](void* c, UINT msg, WPARAM wp, LPARAM lp) {
            static_cast<MockEnv*>(c)->events.push_back({
                msg,
                static_cast<int>(static_cast<intptr_t>(wp)),
                static_cast<int>(static_cast<intptr_t>(lp))
            });
        };
        h.setHoldTimer = [](void* c, UINT) {
            auto* e = static_cast<MockEnv*>(c);
            e->timerActive = true;
            ++e->timerSetCount;
        };
        h.killHoldTimer = [](void* c) {
            static_cast<MockEnv*>(c)->timerActive = false;
        };
        return h;
    };

    auto pressChord = [](HotkeyMonitor& hm, MockEnv& env) {
        // Simulate real Windows WH_KEYBOARD_LL where GetAsyncKeyState updates right after kbProc returns
        hm.feedKeyForTest(WM_KEYDOWN, VK_LCONTROL);
        env.physDown[VK_CONTROL] = true;
        env.nowMs += 10;
        hm.feedKeyForTest(WM_KEYDOWN, VK_LSHIFT);
        env.physDown[VK_SHIFT] = true;
        env.nowMs += 10;
        hm.feedKeyForTest(WM_SYSKEYDOWN, VK_LMENU);
        env.physDown[VK_MENU] = true;
    };

    auto releaseChord = [](HotkeyMonitor& hm, MockEnv& env) {
        env.physDown[VK_MENU] = false;
        hm.feedKeyForTest(WM_SYSKEYUP, VK_LMENU);
        env.nowMs += 10;
        env.physDown[VK_SHIFT] = false;
        hm.feedKeyForTest(WM_KEYUP, VK_LSHIFT);
        env.nowMs += 10;
        env.physDown[VK_CONTROL] = false;
        hm.feedKeyForTest(WM_KEYUP, VK_LCONTROL);
    };

    // 1) Regression: Idle middle-click & mouse Back/Forward buttons MUST NOT poison contaminated_!
    {
        MockEnv env;
        auto hooks = makeHooks(env);
        AppConfig cfg; // default Ctrl+Shift+Alt, holdMs=200
        HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        // User middle-clicks to open a browser tab and clicks Mouse Back (XBUTTON1) while idle
        hm.feedMouseForTest(WM_MBUTTONDOWN, env.cursor);
        env.nowMs += 40;
        hm.feedMouseForTest(WM_MBUTTONUP, env.cursor);
        env.nowMs += 500;
        hm.feedMouseForTest(WM_XBUTTONDOWN, env.cursor, MAKEWPARAM(0, XBUTTON1));
        env.nowMs += 40;
        hm.feedMouseForTest(WM_XBUTTONUP, env.cursor, MAKEWPARAM(0, XBUTTON1));
        env.nowMs += 10000;

        // Very first Ctrl+Shift+Alt press MUST start prefetch + timer and fire cleanly!
        pressChord(hm, env);
        EXPECT_TRUE(env.timerActive);
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_PREFETCH), 1);
        env.nowMs += 200;
        hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_TRIGGER), 1);
        releaseChord(hm, env);
    }

    // 2) Regression: Missed KEYUP of non-target key (Win+L / UAC / elevated window) MUST NOT block next combo!
    {
        MockEnv env;
        auto hooks = makeHooks(env);
        AppConfig cfg;
        HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        // User presses Win+L; KEYUPs are lost on the secure lock desktop
        hm.feedKeyForTest(WM_KEYDOWN, VK_LWIN);
        env.physDown[VK_LWIN] = true;
        env.nowMs += 15;
        hm.feedKeyForTest(WM_KEYDOWN, 'L');
        env.physDown['L'] = true;
        // Later both keys are physically up, but hook never received their KEYUPs
        env.physDown[VK_LWIN] = false;
        env.physDown['L'] = false;
        env.nowMs += 60000; // 1 minute idle

        // Very first Ctrl+Shift+Alt hold MUST prune stale Win+L BEFORE recording Ctrl and succeed!
        pressChord(hm, env);
        EXPECT_TRUE(env.timerActive);
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_PREFETCH), 1);
        env.nowMs += 200;
        hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_TRIGGER), 1);
        releaseChord(hm, env);
    }

    // 3) Regression: Missed KEYUP of a target key itself (leaving firedThisHold_=true) MUST recover on next press
    //    even if GetAsyncKeyState already reflects the new keypress!
    {
        MockEnv env;
        auto hooks = makeHooks(env);
        AppConfig cfg;
        HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        // First trigger succeeds -> firedThisHold_ = true
        pressChord(hm, env);
        env.nowMs += 200;
        hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_TRIGGER), 1);

        // Shift and Alt release normally, but Ctrl's KEYUP is lost!
        env.physDown[VK_MENU] = false;
        hm.feedKeyForTest(WM_SYSKEYUP, VK_LMENU);
        env.physDown[VK_SHIFT] = false;
        hm.feedKeyForTest(WM_KEYUP, VK_LSHIFT);
        env.physDown[VK_CONTROL] = false; // Physically up, hook missed KEYUP

        env.nowMs += 5000; // 5s idle
        env.clearEvents();

        // Simulate GetAsyncKeyState ALREADY reporting Ctrl down on the new keypress
        env.physDown[VK_CONTROL] = true;
        hm.feedKeyForTest(WM_KEYDOWN, VK_LCONTROL);
        env.nowMs += 10;
        env.physDown[VK_SHIFT] = true;
        hm.feedKeyForTest(WM_KEYDOWN, VK_LSHIFT);
        env.nowMs += 10;
        env.physDown[VK_MENU] = true;
        hm.feedKeyForTest(WM_SYSKEYDOWN, VK_LMENU);

        EXPECT_TRUE(env.timerActive);
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_PREFETCH), 1);
        env.nowMs += 200;
        hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_TRIGGER), 1);
        releaseChord(hm, env);
    }

    // 4) Guard: Genuine Ctrl+C and Ctrl+MiddleClick MUST NOT misfire while Ctrl remains held!
    {
        MockEnv env;
        auto hooks = makeHooks(env);
        AppConfig cfg;
        cfg.shortcutVks = { VK_CONTROL };
        HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        hm.feedKeyForTest(WM_KEYDOWN, VK_LCONTROL);
        env.physDown[VK_CONTROL] = true;
        env.nowMs += 40;
        hm.feedKeyForTest(WM_KEYDOWN, 'C');
        env.physDown['C'] = true;
        env.nowMs += 40;
        env.physDown['C'] = false;
        hm.feedKeyForTest(WM_KEYUP, 'C');
        // Ctrl still held after Ctrl+C: timer must NOT be armed!
        EXPECT_TRUE(!env.timerActive);
        env.nowMs += 300;
        hm.feedKeyForTest(WM_KEYDOWN, VK_LCONTROL); // auto-repeat while still held
        EXPECT_TRUE(!env.timerActive);

        // Release Ctrl -> next pure Ctrl hold succeeds
        env.physDown[VK_CONTROL] = false;
        hm.feedKeyForTest(WM_KEYUP, VK_LCONTROL);
        env.nowMs += 100;

        hm.feedKeyForTest(WM_KEYDOWN, VK_LCONTROL);
        env.physDown[VK_CONTROL] = true;
        EXPECT_TRUE(env.timerActive);
        // Now user does Ctrl+MiddleClick while holding Ctrl -> cancels and contaminates until Ctrl up
        hm.feedMouseForTest(WM_MBUTTONDOWN, env.cursor);
        EXPECT_TRUE(!env.timerActive);
        env.physDown[VK_CONTROL] = false;
        hm.feedKeyForTest(WM_KEYUP, VK_LCONTROL);

        // Next pure Ctrl hold works cleanly
        env.nowMs += 50;
        hm.feedKeyForTest(WM_KEYDOWN, VK_LCONTROL);
        env.physDown[VK_CONTROL] = true;
        EXPECT_TRUE(env.timerActive);
        env.nowMs += 200;
        hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_TRIGGER), 1);
    }

    // 5) Auxiliary/IME/vendor keys (0xFF, VK_PACKET, VK_PROCESSKEY) must never poison combo state
    {
        MockEnv env;
        auto hooks = makeHooks(env);
        AppConfig cfg;
        HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        hm.feedKeyForTest(WM_KEYDOWN, 0xFF);
        hm.feedKeyForTest(WM_KEYDOWN, VK_PACKET);
        hm.feedKeyForTest(WM_KEYDOWN, VK_PROCESSKEY);
        env.nowMs += 50;

        pressChord(hm, env);
        EXPECT_TRUE(env.timerActive);
        env.nowMs += 200;
        hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_TRIGGER), 1);
        releaseChord(hm, env);
    }

    // 6) Cursor glides >64px while starting Ctrl+Shift+Alt, then settles on word -> restarts hold & triggers!
    {
        MockEnv env;
        auto hooks = makeHooks(env);
        AppConfig cfg;
        HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        env.cursor = { 400, 400 };
        pressChord(hm, env);
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_PREFETCH), 1);
        int setsBeforeMove = env.timerSetCount;

        // Cursor glides 100px onto target word while keys stay held
        env.nowMs += 40;
        env.cursor = { 500, 400 };
        hm.feedMouseForTest(WM_MOUSEMOVE, env.cursor);
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_CANCEL_PREFETCH), 1);
        EXPECT_TRUE(env.timerActive);
        EXPECT_TRUE(env.timerSetCount > setsBeforeMove);

        // Settled for 200ms -> triggers at final cursor position (500, 400)!
        env.nowMs += 200;
        hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_TRIGGER), 1);
        EXPECT_EQ(env.events.back().x, 500);
        EXPECT_EQ(env.events.back().y, 400);
        releaseChord(hm, env);
    }

    // 7) Paired L/R modifier + replacement popup generation bump
    {
        MockEnv env;
        auto hooks = makeHooks(env);
        AppConfig cfg;
        HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        hm.feedKeyForTest(WM_KEYDOWN, VK_LCONTROL);
        env.physDown[VK_CONTROL] = true;
        hm.feedKeyForTest(WM_KEYDOWN, VK_LSHIFT);
        env.physDown[VK_SHIFT] = true;
        hm.feedKeyForTest(WM_KEYDOWN, VK_RSHIFT);
        hm.feedKeyForTest(WM_KEYUP, VK_RSHIFT); // LShift is still held!
        hm.feedKeyForTest(WM_SYSKEYDOWN, VK_LMENU);
        env.physDown[VK_MENU] = true;
        EXPECT_TRUE(env.timerActive);
        env.nowMs += 200;
        hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_TRIGGER), 1);
        releaseChord(hm, env);

        // Replacing an already-visible popup with isNewShow=true resets dismiss latch cleanly
        hm.updatePopupState(true, { 100, 100, 300, 250 }, { 120, 80, 180, 100 }, true);
        hm.feedMouseForTest(WM_MOUSEMOVE, { 800, 800 }); // dismiss gen 1
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_DISMISS), 1);
        hm.updatePopupState(true, { 400, 400, 600, 550 }, { 420, 380, 480, 400 }, true);
        hm.feedMouseForTest(WM_MOUSEMOVE, { 10, 10 });   // must also dismiss gen 2!
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_DISMISS), 2);
    }
}

static void testSpeakerControllerBehavior() {
    uint64_t nextGen = 0;
    std::vector<std::string> spoken;
    int stopCount = 0;
    auto mockSpeak = [&](const std::string& text) -> uint64_t {
        spoken.push_back(text);
        return ++nextGen;
    };
    auto mockStop = [&]() {
        ++stopCount;
    };

    const std::string kWord = "ephemeral";
    const std::string kSentence = "The ephemeral beauty fades within days.";

    // 1) Clicking sentence speaker while speaking contextual sentence MUST stop (never start word or restart sentence!)
    {
        SpeakerController sc;
        EXPECT_TRUE(sc.clickSentence(kSentence, mockSpeak, mockStop));
        const uint64_t g1 = sc.activeGen;
        EXPECT_EQ(g1, static_cast<uint64_t>(1));
        EXPECT_EQ(spoken.size(), static_cast<size_t>(1));
        EXPECT_EQ(spoken.back(), kSentence);
        EXPECT_TRUE(sc.isSentenceActive());
        EXPECT_TRUE(!sc.isSentencePulsing());

        // Async TTS starts playing sentence
        EXPECT_TRUE(sc.onTtsState(g1, true));
        EXPECT_TRUE(sc.isSentencePulsing());
        EXPECT_TRUE(!sc.isWordPulsing());

        // Second click on sentence speaker while speaking -> STOP!
        EXPECT_TRUE(!sc.clickSentence(kSentence, mockSpeak, mockStop));
        EXPECT_EQ(stopCount, 1);
        EXPECT_EQ(spoken.size(), static_cast<size_t>(1)); // Must NOT speak word or re-speak sentence
        EXPECT_TRUE(!sc.isSentenceActive());
        EXPECT_TRUE(!sc.isSentencePulsing());
        EXPECT_TRUE(!sc.isWordPulsing());

        // Stale end notification from cancelled g1 is safely ignored
        EXPECT_TRUE(!sc.onTtsState(g1, false));

        // Clicking sentence speaker again after stop starts speaking sentence cleanly
        EXPECT_TRUE(sc.clickSentence(kSentence, mockSpeak, mockStop));
        const uint64_t g2 = sc.activeGen;
        EXPECT_TRUE(g2 > g1);
        EXPECT_EQ(spoken.size(), static_cast<size_t>(2));
        EXPECT_EQ(spoken.back(), kSentence);
        // Even if an out-of-order stale end from g1 arrives now, g2 stays Sentence (NEVER defaults to Word!)
        EXPECT_TRUE(!sc.onTtsState(g1, false));
        EXPECT_TRUE(sc.onTtsState(g2, true));
        EXPECT_TRUE(sc.isSentencePulsing());
        EXPECT_TRUE(!sc.isWordPulsing());

        // Natural completion resets cleanly
        EXPECT_TRUE(sc.onTtsState(g2, false));
        EXPECT_TRUE(!sc.isSentenceActive());
        EXPECT_TRUE(!sc.isSentencePulsing());
    }

    // 2) Clicking sentence speaker again during synthesis (before audio starts) also stops cleanly
    {
        SpeakerController sc;
        const size_t prevSpoken = spoken.size();
        const int prevStops = stopCount;
        EXPECT_TRUE(sc.clickSentence(kSentence, mockSpeak, mockStop));
        const uint64_t gSynth = sc.activeGen;
        EXPECT_TRUE(sc.isSentenceActive());
        EXPECT_TRUE(!sc.isSentencePulsing());

        EXPECT_TRUE(!sc.clickSentence(kSentence, mockSpeak, mockStop));
        EXPECT_EQ(stopCount, prevStops + 1);
        EXPECT_EQ(spoken.size(), prevSpoken + 1);
        EXPECT_TRUE(!sc.isSentenceActive());
        EXPECT_TRUE(!sc.onTtsState(gSynth, false));
    }

    // 3) Word speaker: clicking again while speaking word MUST re-speak word (never stop)
    {
        SpeakerController sc;
        const int prevStops = stopCount;
        EXPECT_TRUE(sc.clickWord(kWord, mockSpeak));
        const uint64_t gw1 = sc.activeGen;
        EXPECT_TRUE(sc.onTtsState(gw1, true));
        EXPECT_TRUE(sc.isWordPulsing());

        // Click word speaker again -> re-speaks word!
        EXPECT_TRUE(sc.clickWord(kWord, mockSpeak));
        const uint64_t gw2 = sc.activeGen;
        EXPECT_TRUE(gw2 > gw1);
        EXPECT_EQ(stopCount, prevStops);
        EXPECT_EQ(spoken.back(), kWord);

        // Stale end from gw1 is ignored; start from gw2 pulses word speaker
        EXPECT_TRUE(!sc.onTtsState(gw1, false));
        EXPECT_TRUE(sc.onTtsState(gw2, true));
        EXPECT_TRUE(sc.isWordPulsing());
        EXPECT_TRUE(!sc.isSentencePulsing());

        // Switching from word -> sentence: stale end from gw2 must NOT make word speaker pulse for sentence!
        EXPECT_TRUE(sc.clickSentence(kSentence, mockSpeak, mockStop));
        const uint64_t gs = sc.activeGen;
        EXPECT_TRUE(!sc.onTtsState(gw2, false));
        EXPECT_TRUE(sc.onTtsState(gs, true));
        EXPECT_TRUE(sc.isSentencePulsing());
        EXPECT_TRUE(!sc.isWordPulsing());

        // Switching from sentence -> word via word speaker speaks word cleanly
        EXPECT_TRUE(sc.clickWord(kWord, mockSpeak));
        const uint64_t gw3 = sc.activeGen;
        EXPECT_TRUE(!sc.onTtsState(gs, false));
        EXPECT_TRUE(sc.onTtsState(gw3, true));
        EXPECT_TRUE(sc.isWordPulsing());
        EXPECT_TRUE(!sc.isSentencePulsing());
    }

    // 4) Cross-window isolation: PopupWindow and MainWindow sharing one TtsEngine never falsely pulse each other
    {
        SpeakerController popupSc;
        SpeakerController mainSc;
        EXPECT_TRUE(popupSc.clickSentence(kSentence, mockSpeak, mockStop));
        const uint64_t gp = popupSc.activeGen;

        EXPECT_TRUE(popupSc.onTtsState(gp, true));
        EXPECT_TRUE(!mainSc.onTtsState(gp, true));
        EXPECT_TRUE(popupSc.isSentencePulsing());
        EXPECT_TRUE(!mainSc.isWordPulsing());
        EXPECT_TRUE(!mainSc.isSentencePulsing());

        // MainWindow starts speaking a word -> interrupts popup's sentence cleanly
        EXPECT_TRUE(mainSc.clickWord(kWord, mockSpeak));
        const uint64_t gm = mainSc.activeGen;
        EXPECT_TRUE(popupSc.onTtsState(gp, false));
        EXPECT_TRUE(!mainSc.onTtsState(gp, false));
        EXPECT_TRUE(!popupSc.isSentencePulsing());
        EXPECT_TRUE(!popupSc.isSentenceActive());

        EXPECT_TRUE(!popupSc.onTtsState(gm, true));
        EXPECT_TRUE(mainSc.onTtsState(gm, true));
        EXPECT_TRUE(mainSc.isWordPulsing());
        EXPECT_TRUE(!popupSc.isWordPulsing());
    }
}

static void testAsyncHttpInstantCancel() {
    // Connecting to a closed high loopback port normally stalls ~2000ms synchronously on Windows.
    // With WINHTTP_FLAG_ASYNC + cancelFlag, cancelling at 40ms must abort well under 300ms!
    std::atomic<bool> cancel{ false };
    std::thread canceller([&cancel]() {
        Sleep(40);
        cancel.store(true, std::memory_order_release);
    });
    auto t0 = std::chrono::steady_clock::now();
    HttpResponse r = httpGet("http://127.0.0.1:59997/health", "", 5000, &cancel);
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    canceller.join();
    EXPECT_TRUE(!r.ok());
    EXPECT_TRUE(ms < 450.0);
    std::cout << "Async HTTP cancel latency: " << ms << " ms (" << r.error << ")\n";
}

static void testModelCatalogAndManager() {
    // 1) Official Pareto catalog sanity
    const auto& cat = getOfficialModelCatalog();
    EXPECT_TRUE(cat.size() >= 8);
    int vlmCount = 0, mtCount = 0;
    for (const auto& s : cat) {
        EXPECT_TRUE(!s.id.empty());
        EXPECT_TRUE(!s.displayName.empty());
        EXPECT_TRUE(s.hfRepo.find('/') != std::string::npos);
        EXPECT_TRUE(!s.ggufFile.empty());
        EXPECT_TRUE(s.approxStorageBytes > 500ULL * 1024ULL * 1024ULL);
        EXPECT_TRUE(s.estVramGb > 0.5f);
        if (s.role == ModelRole::VisionAndTranslate) {
            EXPECT_TRUE(!s.mmprojFile.empty());
            ++vlmCount;
        } else {
            ++mtCount;
        }
    }
    EXPECT_TRUE(vlmCount >= 4);
    EXPECT_TRUE(mtCount >= 3);
    EXPECT_TRUE(findOfficialModelById("qwen3.5-9b-q4_k_m") != nullptr);
    EXPECT_TRUE(findOfficialModelById("hy-mt3-7b-q4_k_m") != nullptr);
    EXPECT_TRUE(isDedicatedMtModelName("Hy-MT3-7B-Q4_K_M"));
    EXPECT_TRUE(!isDedicatedMtModelName("Qwen3.5-9B-Q4_K_M"));

    // 2) Market input parser (URLs, mirrors, :quant hints, keyword queries)
    std::string repo, qh;
    parseMarketInput("https://huggingface.co/unsloth/Qwen3.5-9B-GGUF/tree/main", repo, qh);
    EXPECT_EQ(repo, std::string("unsloth/Qwen3.5-9B-GGUF"));
    EXPECT_EQ(qh, std::string(""));

    parseMarketInput("https://hf-mirror.com/tencent/Hy-MT3-7B-GGUF:Q8_0", repo, qh);
    EXPECT_EQ(repo, std::string("tencent/Hy-MT3-7B-GGUF"));
    EXPECT_EQ(qh, std::string("Q8_0"));

    parseMarketInput("Hy-MT3", repo, qh);
    EXPECT_EQ(repo, std::string("Hy-MT3"));
    EXPECT_EQ(qh, std::string(""));

    // 3) HF tree JSON parser (separates main GGUFs vs mmproj, skips multi-shard & mtp, ranks hint first)
    const std::string fakeTree = R"([
        {"type":"file","path":"README.md","size":1024},
        {"type":"file","path":"Qwen3.5-9B-Q8_0.gguf","size":9500000000},
        {"type":"file","path":"Qwen3.5-9B-Q4_K_M.gguf","size":5680000000},
        {"type":"file","path":"Qwen3.5-9B-Q6_K.gguf","size":7450000000},
        {"type":"file","path":"Qwen3.5-9B-BF16-00001-of-00002.gguf","size":9000000000},
        {"type":"file","path":"mtp-Qwen3.5-Q8_0.gguf","size":1000000000},
        {"type":"file","path":"mmproj-F16.gguf","size":918000000},
        {"type":"file","path":"mmproj-F32.gguf","size":1820000000}
    ])";
    MarketRepoInspect insp;
    EXPECT_TRUE(parseHfRepoTreeJson(fakeTree, "unsloth/Qwen3.5-9B-GGUF", "", insp));
    EXPECT_EQ(insp.modelFiles.size(), static_cast<size_t>(3));
    EXPECT_EQ(insp.mmprojFiles.size(), static_cast<size_t>(2));
    EXPECT_EQ(insp.modelFiles[0].quantLabel, std::string("Q4_K_M"));
    EXPECT_EQ(insp.mmprojFiles[0].filename, std::string("mmproj-F16.gguf"));

    MarketRepoInspect inspHint;
    EXPECT_TRUE(parseHfRepoTreeJson(fakeTree, "unsloth/Qwen3.5-9B-GGUF", "Q6_K", inspHint));
    EXPECT_EQ(inspHint.modelFiles[0].quantLabel, std::string("Q6_K"));

    // 4) Local ModelManager scan + exact disk size + manual add + split config apply + safe delete
    wchar_t tmpBuf[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpBuf);
    std::wstring testDir = std::wstring(tmpBuf) + L"hoverdict_modelmgr_test";
    CreateDirectoryW(testDir.c_str(), nullptr);

    auto writeDummy = [](const std::wstring& p, size_t nBytes) {
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        std::string payload(nBytes, 'X');
        f.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    };

    // Simulate legacy flat bundled Qwen3-VL-4B + mmproj
    std::wstring flatModel = testDir + L"\\Qwen3-VL-4B-Instruct-Q4_K_M.gguf";
    std::wstring flatMm = testDir + L"\\mmproj-F16.gguf";
    writeDummy(flatModel, 4096);
    writeDummy(flatMm, 1024);

    // Simulate managed subfolder Hy-MT3-7B
    std::wstring mtDir = testDir + L"\\hy-mt3-7b-q4_k_m";
    CreateDirectoryW(mtDir.c_str(), nullptr);
    writeDummy(mtDir + L"\\Hy-MT3-7B-Q4_K_M.gguf", 8192);
    {
        std::ofstream mf(mtDir + L"\\model.json", std::ios::binary | std::ios::trunc);
        mf << R"({"id":"hy-mt3-7b-q4_k_m","display_name":"Hy-MT3 7B","alias":"hy-mt3-7b","role":"translator","is_dedicated_mt":true,"source":"official","model_file":"Hy-MT3-7B-Q4_K_M.gguf","mmproj_file":""})";
    }

    // External manual GGUF file
    std::wstring extFile = std::wstring(tmpBuf) + L"hoverdict_ext_custom.gguf";
    writeDummy(extFile, 2048);

    ModelManager mgr(testDir);
    auto list = mgr.scanInstalledModels();
    EXPECT_EQ(list.size(), static_cast<size_t>(2));
    EXPECT_EQ(mgr.totalManagedStorageBytes(list), static_cast<uint64_t>(4096 + 1024 + 8192));

    // Add manual model
    std::string manId, err;
    EXPECT_TRUE(mgr.addManualModel("My Custom MT", wideToUtf8(extFile), "", ModelRole::TranslatorOnly, true, manId, err));
    list = mgr.scanInstalledModels();
    EXPECT_EQ(list.size(), static_cast<size_t>(3));

    // Apply Split selection (Vision = Qwen3-VL 4B, Translator = Hy-MT3 7B) and roundtrip config.json!
    const InstalledModel* vm = nullptr;
    const InstalledModel* tm = nullptr;
    for (const auto& m : list) {
        if (m.id == "qwen3-vl-4b") vm = &m;
        if (m.id == "hy-mt3-7b-q4_k_m") tm = &m;
    }
    EXPECT_TRUE(vm != nullptr && vm->hasVision());
    EXPECT_TRUE(tm != nullptr && tm->isDedicatedMt);

    AppConfig cfg;
    ModelManager::applyLocalModelSelection(cfg, vm, tm);
    EXPECT_EQ(cfg.ai.mode, std::string("local_split"));
    EXPECT_TRUE(cfg.ai.managedLlama.autoStart);
    EXPECT_TRUE(cfg.ai.managedLlama.translateAutoStart);
    EXPECT_TRUE(cfg.ai.translateIsDedicatedMt);
    EXPECT_EQ(cfg.ai.managedLlama.port, 18080);
    EXPECT_EQ(cfg.ai.managedLlama.translatePort, 18081);

    std::wstring cfgPath = testDir + L"\\test_cfg.json";
    EXPECT_TRUE(saveConfig(cfgPath, cfg));
    AppConfig loaded;
    EXPECT_TRUE(loadConfig(cfgPath, loaded));
    EXPECT_EQ(loaded.ai.mode, std::string("local_split"));
    EXPECT_EQ(loaded.ai.activeVisionModelId, std::string("qwen3-vl-4b"));
    EXPECT_EQ(loaded.ai.activeTranslateModelId, std::string("hy-mt3-7b-q4_k_m"));
    EXPECT_TRUE(loaded.ai.translateIsDedicatedMt);
    EXPECT_TRUE(loaded.ai.managedLlama == cfg.ai.managedLlama);
    DeleteFileW(cfgPath.c_str());

    // Delete managed subfolder model -> verifies exact bytes freed & directory removed
    uint64_t freed = 0;
    EXPECT_TRUE(mgr.deleteModel("hy-mt3-7b-q4_k_m", true, &freed, err));
    EXPECT_EQ(freed, static_cast<uint64_t>(8192));

    // Unlink manual model without deleting external file -> file still exists!
    EXPECT_TRUE(mgr.deleteModel(manId, false, &freed, err));
    EXPECT_TRUE(GetFileAttributesW(extFile.c_str()) != INVALID_FILE_ATTRIBUTES);

    // Delete bundled flat model -> frees model + mmproj
    EXPECT_TRUE(mgr.deleteModel("qwen3-vl-4b", true, &freed, err));
    EXPECT_EQ(freed, static_cast<uint64_t>(4096 + 1024));
    EXPECT_EQ(mgr.scanInstalledModels().size(), static_cast<size_t>(0));

    // Cleanup temp artifacts
    DeleteFileW(extFile.c_str());
    DeleteFileW((testDir + L"\\manual_models.json").c_str());
    RemoveDirectoryW(testDir.c_str());
}

static void testExclusiveProvidersAndHardwareAccel() {
    // 1) Parse llama-server --list-devices output (GPU + NPU classification)
    const std::string mixedOut =
        "Available devices:\n"
        "  Vulkan0: NVIDIA GeForce RTX 4090 (24138 MiB, 23370 MiB free)\n"
        "  HTP0: Qualcomm Hexagon NPU (8192 MiB, 7900 MiB free)\n"
        "  OpenVINO_NPU: Intel(R) AI Boost NPU\n";
    auto devs = parseLlamaListDevicesOutput(mixedOut);
    EXPECT_EQ(devs.size(), static_cast<size_t>(3));
    EXPECT_EQ(devs[0].id, std::string("Vulkan0"));
    EXPECT_TRUE(devs[0].isGpu && !devs[0].isNpu);
    EXPECT_EQ(devs[1].id, std::string("HTP0"));
    EXPECT_TRUE(devs[1].isNpu && !devs[1].isGpu);
    EXPECT_EQ(devs[2].id, std::string("OpenVINO_NPU"));
    EXPECT_TRUE(devs[2].isNpu && !devs[2].isGpu);

    HardwareAccelInventory invGpuOnly;
    invGpuOnly.probed = true;
    invGpuOnly.runtimeDevices = { devs[0] };

    HardwareAccelInventory invBoth;
    invBoth.probed = true;
    invBoth.runtimeDevices = { devs[0], devs[1] };

    HardwareAccelInventory invNone;
    invNone.probed = true;

    // 2) Acceleration launch resolution (Auto / GPU / NPU / CPU + safe fallbacks)
    ManagedLlamaConfig ml;
    ml.gpuLayers = 99;
    ml.flashAttn = "auto";

    // Auto with GPU+NPU picks GPU
    ml.accelMode = "auto";
    auto rAuto = resolveAccelLaunch(ml, false, invBoth);
    EXPECT_EQ(rAuto.effectiveBackend, std::string("GPU"));
    EXPECT_EQ(rAuto.deviceArg, std::string("Vulkan0"));
    EXPECT_EQ(rAuto.effectiveGpuLayers, 99);
    EXPECT_TRUE(!rAuto.disableMmprojOffload && !rAuto.disableOpOffload);

    // Pure CPU forces --device none -ngl 0 --no-mmproj-offload --no-op-offload while preserving ml.gpuLayers=99
    ml.accelMode = "cpu";
    auto rCpu = resolveAccelLaunch(ml, false, invBoth);
    EXPECT_EQ(rCpu.effectiveBackend, std::string("CPU"));
    EXPECT_EQ(rCpu.deviceArg, std::string("none"));
    EXPECT_EQ(rCpu.effectiveGpuLayers, 0);
    EXPECT_TRUE(rCpu.disableMmprojOffload && rCpu.disableOpOffload);
    EXPECT_EQ(ml.gpuLayers, 99);

    // NPU with NPU backend present selects HTP0
    ml.accelMode = "npu";
    auto rNpuOk = resolveAccelLaunch(ml, false, invBoth);
    EXPECT_EQ(rNpuOk.effectiveBackend, std::string("NPU"));
    EXPECT_EQ(rNpuOk.deviceArg, std::string("HTP0"));
    EXPECT_EQ(rNpuOk.effectiveGpuLayers, 99);
    EXPECT_TRUE(rNpuOk.warning.empty());

    // NPU on GPU-only Vulkan build safely degrades to CPU with warning (never crashes llama-server)
    auto rNpuFallback = resolveAccelLaunch(ml, false, invGpuOnly);
    EXPECT_EQ(rNpuFallback.deviceArg, std::string("none"));
    EXPECT_EQ(rNpuFallback.effectiveGpuLayers, 0);
    EXPECT_TRUE(rNpuFallback.disableMmprojOffload && rNpuFallback.disableOpOffload);
    EXPECT_TRUE(!rNpuFallback.warning.empty());

    // Explicit device override in NPU mode honors user override
    ml.accelDevice = "OpenVINO_NPU";
    auto rNpuOverride = resolveAccelLaunch(ml, false, invGpuOnly);
    EXPECT_EQ(rNpuOverride.deviceArg, std::string("OpenVINO_NPU"));
    EXPECT_EQ(rNpuOverride.effectiveGpuLayers, 99);
    ml.accelDevice.clear();

    // GPU mode when no GPU exists safely falls back to CPU
    ml.accelMode = "gpu";
    auto rGpuFallback = resolveAccelLaunch(ml, false, invNone);
    EXPECT_EQ(rGpuFallback.deviceArg, std::string("none"));
    EXPECT_EQ(rGpuFallback.effectiveGpuLayers, 0);
    EXPECT_TRUE(!rGpuFallback.warning.empty());

    // 3) External server label inference
    EXPECT_EQ(inferExternalServerLabel("http://127.0.0.1:11434/v1/chat/completions"), std::string("Ollama"));
    EXPECT_EQ(inferExternalServerLabel("http://127.0.0.1:1234/v1/chat/completions"), std::string("LM Studio"));
    EXPECT_EQ(inferExternalServerLabel("http://192.168.1.50:8080/v1/chat/completions"), std::string("External Local"));

    // 4) Strict provider exclusivity & config roundtrip + legacy migration
    wchar_t tmpBuf[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpBuf);
    std::wstring cfgPath = std::wstring(tmpBuf) + L"hoverdict_provider_test.json";

    AppConfig cfg;
    cfg.ai.provider = "external_local";
    cfg.ai.mode = "local_split";
    cfg.ai.externalEndpoint = "http://127.0.0.1:11434/v1/chat/completions";
    cfg.ai.externalModel = "qwen2.5vl:3b";
    cfg.ai.externalTranslateModel = "qwen2.5:7b";
    cfg.ai.cloudEndpoint = "https://api.openai.com/v1/chat/completions";
    cfg.ai.cloudModel = "gpt-4o-mini";
    cfg.ai.cloudApiKey = "sk-test-123";
    cfg.ai.managedLlama.accelMode = "cpu";
    cfg.ai.managedLlama.accelDevice = "Vulkan0";
    cfg.ai.managedLlama.flashAttn = "off";
    cfg.ai.managedLlama.cpuThreads = 8;

    EXPECT_TRUE(saveConfig(cfgPath, cfg));
    AppConfig loaded;
    EXPECT_TRUE(loadConfig(cfgPath, loaded));
    EXPECT_TRUE(loaded.ai.effectiveProvider() == AiProvider::ExternalLocal);
    EXPECT_EQ(loaded.ai.effectivePrimaryEndpoint(), std::string("http://127.0.0.1:11434/v1/chat/completions"));
    EXPECT_EQ(loaded.ai.effectivePrimaryModel(), std::string("qwen2.5vl:3b"));
    EXPECT_TRUE(loaded.ai.effectiveIsSplit());
    EXPECT_EQ(loaded.ai.effectiveTranslateModel(), std::string("qwen2.5:7b"));
    EXPECT_EQ(loaded.ai.effectiveTranslateEndpoint(), std::string("http://127.0.0.1:11434/v1/chat/completions"));
    // Cloud profile preserved without leaking into active ExternalLocal
    EXPECT_EQ(loaded.ai.cloudApiKey, std::string("sk-test-123"));
    EXPECT_EQ(loaded.ai.managedLlama.accelMode, std::string("cpu"));
    EXPECT_EQ(loaded.ai.managedLlama.accelDevice, std::string("Vulkan0"));
    EXPECT_EQ(loaded.ai.managedLlama.flashAttn, std::string("off"));
    EXPECT_EQ(loaded.ai.managedLlama.cpuThreads, 8);

    // Switching exclusively to cloud_api changes effective endpoints cleanly
    loaded.ai.provider = "cloud_api";
    loaded.ai.mode = "openai_api";
    EXPECT_TRUE(loaded.ai.effectiveProvider() == AiProvider::CloudApi);
    EXPECT_EQ(loaded.ai.effectivePrimaryEndpoint(), std::string("https://api.openai.com/v1/chat/completions"));
    EXPECT_EQ(loaded.ai.effectivePrimaryModel(), std::string("gpt-4o-mini"));
    EXPECT_EQ(loaded.ai.effectivePrimaryApiKey(), std::string("sk-test-123"));

    // Legacy config.json migration (no "provider" key + auto_start=false -> external_local)
    {
        std::ofstream lf(cfgPath, std::ios::binary | std::ios::trunc);
        lf << R"({"ai":{"enabled":true,"mode":"local_vlm","endpoint":"http://127.0.0.1:11434/v1/chat/completions","model":"qwen2.5vl:3b","managed_llama":{"auto_start":false}}})";
    }
    AppConfig migrated;
    EXPECT_TRUE(loadConfig(cfgPath, migrated));
    EXPECT_TRUE(migrated.ai.effectiveProvider() == AiProvider::ExternalLocal);
    EXPECT_EQ(migrated.ai.externalEndpoint, std::string("http://127.0.0.1:11434/v1/chat/completions"));
    EXPECT_EQ(migrated.ai.externalModel, std::string("qwen2.5vl:3b"));

    DeleteFileW(cfgPath.c_str());
}

static void testMixedCjkOcrAndHoverPrecision() {
    // 1) Mojibake & garbled OCR token rejection (from real en-US OCR failures on Chinese+English text)
    EXPECT_TRUE(looksLikeMojibakeToken("fN3A\xC3\x85-}\xC3\xA4Yyf+Z"));   // fN3AÅ-}äYyf+Z
    EXPECT_TRUE(looksLikeMojibakeToken("GPT\xC3\xA4" "5\xC3\xA4\xC3\xA6,G/z\xC3\x84\xC3\xA4LF70")); // GPTä5äæ,G/zÄäLF70
    EXPECT_TRUE(looksLikeMojibakeToken("bE9LlCu"));
    EXPECT_TRUE(looksLikeMojibakeToken("rsor*QWi"));
    EXPECT_TRUE(looksLikeMojibakeToken("rf%\xC3\x9F\xC3\xBC\xC3\x9FMCPihik0")); // rf%ßüßMCPihik0

    EXPECT_EQ(cleanLookupToken("fN3A\xC3\x85-}\xC3\xA4Yyf+Z"), std::string(""));
    EXPECT_EQ(cleanLookupToken("GPT\xC3\xA4" "5\xC3\xA4\xC3\xA6,G/z\xC3\x84\xC3\xA4LF70"), std::string(""));
    EXPECT_EQ(cleanLookupToken("E7,"), std::string(""));
    EXPECT_EQ(cleanLookupToken("3D"), std::string(""));
    EXPECT_EQ(cleanLookupToken("bE9LlCu"), std::string(""));
    EXPECT_EQ(cleanLookupToken("rsor*QWi"), std::string(""));

    // Legitimate English, technical, and accented European words MUST remain clean!
    EXPECT_TRUE(!looksLikeMojibakeToken("Poincar\xC3\xA9"));     // Poincaré
    EXPECT_TRUE(!looksLikeMojibakeToken("Schr\xC3\xB6" "dinger")); // Schrödinger
    EXPECT_TRUE(!looksLikeMojibakeToken("r\xC3\xA9sum\xC3\xA9")); // résumé
    EXPECT_TRUE(!looksLikeMojibakeToken("na\xC3\xAFve"));        // naïve
    EXPECT_TRUE(!looksLikeMojibakeToken("Mercor\\"));
    EXPECT_TRUE(!looksLikeMojibakeToken("Surge*"));
    EXPECT_TRUE(!looksLikeMojibakeToken("Windsurf%"));
    EXPECT_TRUE(!looksLikeMojibakeToken("AlphaFold3"));
    EXPECT_TRUE(!looksLikeMojibakeToken("Qwen3-VL-4B"));
    EXPECT_TRUE(!looksLikeMojibakeToken("Astra\xE5\xBB\xBA\xE6\xA8\xA1")); // Astra建模
    EXPECT_EQ(cleanLookupToken("Poincar\xC3\xA9"), std::string("Poincar\xC3\xA9"));
    EXPECT_EQ(cleanLookupToken("Mercor\\"), std::string("Mercor"));
    EXPECT_EQ(cleanLookupToken("Surge*"), std::string("Surge"));
    EXPECT_EQ(cleanLookupToken("Windsurf%"), std::string("Windsurf"));
    EXPECT_EQ(cleanLookupToken("Astra\xE5\xBB\xBA\xE6\xA8\xA1"), std::string("Astra"));
    EXPECT_EQ(cleanLookupToken("status:active"), std::string("status"));
    EXPECT_EQ(cleanLookupToken("a"), std::string("a"));
    EXPECT_EQ(cleanLookupToken("I"), std::string("I"));

    // Sentence-level garbled text detection (protects VLM prompts from poisoned hints!)
    EXPECT_TRUE(looksLikeGarbledOcrText("Show translation E7, 6.3 fN3A\xC3\x85-}\xC3\xA4Yyf+Z"));
    EXPECT_TRUE(looksLikeGarbledOcrText("r a n e r L L R e a son i"));
    EXPECT_TRUE(!looksLikeGarbledOcrText("Dr. Smith noted that the ephemeral glow fades fast."));
    EXPECT_TRUE(!looksLikeGarbledOcrText("\xE7\xA0\xB4\xE6\xA1\x88\xE4\xBA\x86\xEF\xBC\x8C" "6.3 Astra\xE5\xBB\xBA\xE6\xA8\xA1"));

    // 2) Exact regression for the user's screenshot:
    //    "Show translation" at y=[85, 100] above "破案了，6.3 Astra建模..." at y=[116, 140].
    //    When en-US OCR misses "Astra" (only emitting "E 7 , 6.3" on line 2), hovering on "Astra"
    //    at (195, 128) MUST NOT steal "translation" from the line above!
    {
        std::vector<OcrLineBox> enLines;
        OcrLineBox showLine;
        showLine.screenRect = { 52, 85, 203, 100 };
        showLine.words = {
            { "Show",        { 52,  85, 102, 100 } },
            { "translation", { 107, 85, 203, 100 } },
        };
        OcrLineBox garbledLine;
        garbledLine.screenRect = { 20, 116, 158, 141 };
        garbledLine.words = {
            { "E",   { 20,  116,  70, 140 } },
            { "7",   { 73,  118,  93, 140 } },
            { ",",   { 99,  132, 105, 141 } },
            { "6.3", { 123, 120, 158, 138 } },
        };
        enLines = { showLine, garbledLine };

        // Hovering anywhere over "Astra" [165, 120 -> 226, 138] at 144 DPI must return no hit
        // so CJK OCR / Vision fallback immediately takes over!
        OcrHit astraMiss1 = extractHoveredWordAndSentence(enLines, 185, 122, 144);
        OcrHit astraMiss2 = extractHoveredWordAndSentence(enLines, 195, 129, 144);
        EXPECT_TRUE(!astraMiss1.found);
        EXPECT_TRUE(!astraMiss2.found);

        // Hovering directly on "translation" MUST still hit "translation", AND must NOT absorb
        // the garbled line below into its sentence!
        OcrHit transHit = extractHoveredWordAndSentence(enLines, 150, 92, 144);
        EXPECT_TRUE(transHit.found);
        EXPECT_EQ(transHit.word, std::string("translation"));
        EXPECT_EQ(transHit.sentence, std::string("Show translation"));
    }

    // 3) Shattered en-US line ("r a n e r L L R e a son i") MUST NOT falsely hit "son"!
    {
        OcrLineBox shat;
        shat.screenRect = { 82, 135, 409, 152 };
        shat.words = {
            { "r",   { 82,  141,  88, 152 } },
            { "a",   { 90,  141,  99, 152 } },
            { "n",   { 104, 141, 114, 152 } },
            { "e",   { 175, 141, 185, 152 } },
            { "r",   { 188, 141, 194, 152 } },
            { "L",   { 264, 136, 273, 152 } },
            { "L",   { 275, 136, 284, 152 } },
            { "R",   { 330, 136, 342, 152 } },
            { "e",   { 344, 141, 354, 152 } },
            { "a",   { 357, 141, 366, 152 } },
            { "son", { 370, 141, 404, 152 } },
            { "i",   { 406, 135, 409, 152 } },
        };
        OcrHit shatHit = extractHoveredWordAndSentence({ shat }, 385, 146, 96);
        EXPECT_TRUE(!shatHit.found);
    }

    // 4) Mixed CJK+English OCR output ("zh-Hans-CN"):
    //    - Tight-gap split ASCII words ("G"+"PT" -> "GPT", "transl"+"ation" -> "translation") merge cleanly
    //    - Hovering on "Astra" hits "Astra" with clean Chinese+English sentence & normalized "6.3"
    //    - Hovering on adjacent Chinese char "建" (2px right of "Astra") MUST NOT steal "Astra"!
    {
        auto fakeDict = [](const std::string& w) -> bool {
            std::string l = toLowerAscii(w);
            return l == "show" || l == "translation" || l == "handshake" || l == "ai" ||
                   l == "g" || l == "pt";
        };

        OcrLineBox showCjk;
        showCjk.screenRect = { 44, 36, 183, 50 };
        showCjk.words = {
            { "Show",   { 44, 36,  89, 50 } },
            { "transl", { 94, 36, 139, 50 } },
            { "ation",  { 142, 36, 183, 50 } },
        };
        OcrLineBox astraCjk;
        astraCjk.screenRect = { 20, 116, 301, 141 };
        astraCjk.words = {
            { "\xE7\xA0\xB4", { 20,  116,  44, 140 } }, // 破
            { "\xE6\xA1\x88", { 46,  116,  70, 140 } }, // 案
            { "\xE4\xBA\x86", { 73,  118,  93, 140 } }, // 了
            { "\xEF\xBC\x8C", { 99,  132, 105, 141 } }, // ，
            { "6",            { 123, 120, 136, 138 } },
            { "\xEF\xBC\x8E", { 138, 134, 142, 138 } }, // ．
            { "3",            { 145, 120, 158, 138 } },
            { "Astra",        { 165, 120, 226, 138 } },
            { "\xE5\xBB\xBA", { 228, 116, 251, 140 } }, // 建
            { "\xE6\xA8\xA1", { 254, 116, 277, 140 } }, // 模
            { "\xE3\x80\x82", { 279, 132, 286, 140 } }, // 。
        };
        OcrLineBox gptCjk;
        gptCjk.screenRect = { 25, 152, 160, 176 };
        gptCjk.words = {
            { "G",            { 25,  156,  40, 173 } },
            { "PT",           { 43,  156,  68, 173 } },
            { "\xE7\x9A\x84", { 70,  152,  91, 176 } }, // 的
            { "\xE5\xAE\xA1", { 93,  152, 114, 176 } }, // 审
            { "\xE7\xBE\x8E", { 116, 152, 138, 176 } }, // 美
            { "\xE3\x80\x82", { 140, 168, 147, 176 } }, // 。
        };

        std::vector<OcrLineBox> cjkLines = { showCjk, astraCjk, gptCjk };
        mergeTightSplitAsciiWords(cjkLines, fakeDict);

        // "Show" + "transl" + "ation" -> "Show", "translation"
        EXPECT_EQ(cjkLines[0].words.size(), static_cast<size_t>(2));
        EXPECT_EQ(cjkLines[0].words[1].text, std::string("translation"));
        // "G" + "PT" -> "GPT"
        EXPECT_EQ(cjkLines[2].words[0].text, std::string("GPT"));

        // Hover on "Astra" -> exact match + clean mixed sentence stopping at 。
        OcrHit astraHit = extractHoveredWordAndSentence(cjkLines, 195, 129, 144, fakeDict);
        EXPECT_TRUE(astraHit.found);
        EXPECT_EQ(astraHit.word, std::string("Astra"));
        EXPECT_EQ(astraHit.sentence,
                  std::string("\xE7\xA0\xB4\xE6\xA1\x88\xE4\xBA\x86\xEF\xBC\x8C" "6.3 Astra\xE5\xBB\xBA\xE6\xA8\xA1\xE3\x80\x82"));

        // Hover on "GPT" -> exact match + clean second sentence starting after 。
        OcrHit gptHit = extractHoveredWordAndSentence(cjkLines, 50, 164, 144, fakeDict);
        EXPECT_TRUE(gptHit.found);
        EXPECT_EQ(gptHit.word, std::string("GPT"));
        EXPECT_EQ(gptHit.sentence,
                  std::string("GPT\xE7\x9A\x84\xE5\xAE\xA1\xE7\xBE\x8E\xE3\x80\x82"));

        // Hover strictly inside Chinese char "建" (2px right of "Astra") MUST NOT steal "Astra"!
        OcrHit cjkCharHit = extractHoveredWordAndSentence(cjkLines, 231, 128, 144, fakeDict);
        EXPECT_TRUE(!cjkCharHit.found);
    }

    // 5) Primary vs secondary OCR hit arbitration
    {
        auto fakeDict = [](const std::string& w) -> bool {
            std::string l = toLowerAscii(w);
            return l == "handshake" || l == "reasoning";
        };
        OcrHit enMiss;
        OcrHit cjkAstra;
        cjkAstra.found = true;
        cjkAstra.word = "Astra";
        cjkAstra.sentence = "\xE7\xA0\xB4\xE6\xA1\x88\xE4\xBA\x86\xEF\xBC\x8C" "6.3 Astra\xE5\xBB\xBA\xE6\xA8\xA1";
        EXPECT_EQ(chooseBetterOcrHit(enMiss, cjkAstra, fakeDict).word, std::string("Astra"));

        OcrHit enGarbled;
        enGarbled.found = true;
        enGarbled.word = "Handshake";
        enGarbled.sentence = "Handshake E7, 6.3 fN3A\xC3\x85-}\xC3\xA4Yyf+Z";
        OcrHit cjkClean;
        cjkClean.found = true;
        cjkClean.word = "Handshake";
        cjkClean.sentence = "Mercor\xE3\x80\x81Surge\xE3\x80\x81Handshake AI";
        OcrHit chosen = chooseBetterOcrHit(enGarbled, cjkClean, fakeDict);
        EXPECT_EQ(chosen.sentence, cjkClean.sentence);
    }
}

static void testTypographyInvariants() {
    using namespace ui;

    // 1) Every TextRole spec entry matches its enum index and preserves identical metrics across weights
    for (size_t i = 0; i < kTextRoleCount; ++i) {
        TextRole role = static_cast<TextRole>(i);
        const TextRoleSpec& spec = textRoleSpec(role);
        EXPECT_TRUE(spec.role == role);
        EXPECT_TRUE(spec.sizeDip > 0.0f);

        TextStyle reg{ role, TextWeight::Regular };
        TextStyle semi{ role, TextWeight::Semibold };
        EXPECT_TRUE(sameMetrics(reg, semi));
        EXPECT_TRUE(reg.emphasized(true) == semi);
        EXPECT_TRUE(semi.emphasized(false) == reg);
        EXPECT_TRUE(reg.emphasized(true).role == role);
    }

    // 2) Regression guard: sidebar nav selection must never change font size or font family
    const TextStyle navRest = text::kNavItem(false);
    const TextStyle navSel  = text::kNavItem(true);
    EXPECT_TRUE(navRest.role == TextRole::Body);
    EXPECT_TRUE(navSel.role == TextRole::Body);
    EXPECT_TRUE(navRest.weight == TextWeight::Regular);
    EXPECT_TRUE(navSel.weight == TextWeight::Semibold);
    EXPECT_TRUE(sameMetrics(navRest, navSel));
    EXPECT_TRUE(textRoleSpec(navRest.role).font == FontSlot::Ui);
    EXPECT_EQ(textRoleSpec(navRest.role).sizeDip, textRoleSpec(navSel.role).sizeDip);

    // 3) All stateful interactive tokens must lock metrics across rest/active transitions
    const StatefulText statefulTokens[] = {
        text::kNavItem,
        text::kListItem,
        text::kDropdownItem,
        text::kSegmentItem,
        text::kTileTitle,
    };
    for (const auto& tok : statefulTokens) {
        EXPECT_TRUE(tok(false).role == tok(true).role);
        EXPECT_TRUE(sameMetrics(tok(false), tok(true)));
        EXPECT_TRUE(textRoleSpec(tok.role).font == FontSlot::Ui);
    }

    // 4) Distinct scales must not accidentally report identical metrics
    EXPECT_TRUE(!sameMetrics(text::body(), text::badge()));
}

static std::string stripCppComments(const std::string& src) {
    std::string out;
    out.reserve(src.size());
    bool inLine = false, inBlock = false, inStr = false, inChar = false;
    for (size_t i = 0; i < src.size(); ++i) {
        char c = src[i];
        char n = (i + 1 < src.size()) ? src[i + 1] : '\0';
        if (inLine) {
            if (c == '\n') { inLine = false; out.push_back(c); }
            continue;
        }
        if (inBlock) {
            if (c == '*' && n == '/') { inBlock = false; ++i; }
            else if (c == '\n') out.push_back('\n');
            continue;
        }
        if (inStr) {
            out.push_back(c);
            if (c == '\\' && n != '\0') { out.push_back(n); ++i; }
            else if (c == '"') inStr = false;
            continue;
        }
        if (inChar) {
            out.push_back(c);
            if (c == '\\' && n != '\0') { out.push_back(n); ++i; }
            else if (c == '\'') inChar = false;
            continue;
        }
        if (c == '/' && n == '/') { inLine = true; ++i; continue; }
        if (c == '/' && n == '*') { inBlock = true; ++i; continue; }
        if (c == '"') inStr = true;
        else if (c == '\'') inChar = true;
        out.push_back(c);
    }
    return out;
}

static void collectSourceFilesRecursive(const std::wstring& dir, std::vector<std::wstring>& out) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        std::wstring full = dir + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            collectSourceFilesRecursive(full, out);
        } else {
            size_t len = wcslen(fd.cFileName);
            bool isCpp = (len > 4 && _wcsicmp(fd.cFileName + len - 4, L".cpp") == 0);
            bool isH   = (len > 2 && _wcsicmp(fd.cFileName + len - 2, L".h") == 0);
            if (isCpp || isH) out.push_back(std::move(full));
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static void testNonBlockingUiSourceInvariants() {
    // Self-check comment stripper so comments explaining rules never false-positive while live code always triggers
    EXPECT_TRUE(stripCppComments("// D3D11CreateDevice\nint x = 1;").find("D3D11CreateDevice") == std::string::npos);
    EXPECT_TRUE(stripCppComments("/* Sleep(100); */\nint x = 1;").find("Sleep(") == std::string::npos);
    EXPECT_TRUE(stripCppComments("D3D11CreateDevice(nullptr);").find("D3D11CreateDevice") != std::string::npos);

#ifdef HOVERDICT_SOURCE_DIR
    std::wstring uiDir = utf8ToWide(std::string(HOVERDICT_SOURCE_DIR) + "/src/ui");
#else
    std::wstring uiDir = L"src\\ui";
#endif
    std::vector<std::wstring> files;
    collectSourceFilesRecursive(uiDir, files);
    EXPECT_TRUE(files.size() >= 15); // Guard against accidentally scanning an empty path

    struct Rule {
        const char* token;
        const char* allowedFile; // nullptr = forbidden everywhere in src/ui/
        const char* reason;
    };
    const Rule rules[] = {
        { "D2D1_RENDER_TARGET_TYPE_DEFAULT",  nullptr,            "GDI-backed UI render targets must use SOFTWARE via ui::createUiDCRenderTarget" },
        { "D2D1_RENDER_TARGET_TYPE_HARDWARE", nullptr,            "UI DC render targets must never create hardware D3D/DXGI devices on UI thread" },
        { "D3D11CreateDevice",                nullptr,            "D3D11 device creation is forbidden in src/ui/ (stalls UI/DWM during Vulkan load)" },
        { "CreateDCRenderTarget(",            "design_system.cpp","Route all UI DCRenderTarget creation through ui::createUiDCRenderTarget" },
        { "WaitForSingleObject(",             nullptr,            "Synchronous WaitForSingleObject is forbidden in src/ui/" },
        { "Sleep(",                           nullptr,            "Synchronous Sleep is forbidden in src/ui/" },
        { "stopManagedLlama(",                nullptr,            "Managed llama-server shutdown must run off the UI thread" },
    };

    for (const auto& path : files) {
        std::ifstream f(path, std::ios::binary);
        EXPECT_TRUE(f.good());
        std::string raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        std::string code = stripCppComments(raw);

        std::string pathUtf8 = wideToUtf8(path);
        std::string baseName = pathUtf8;
        size_t sl = baseName.find_last_of("\\/");
        if (sl != std::string::npos) baseName = baseName.substr(sl + 1);

        for (const auto& r : rules) {
            if (r.allowedFile && _stricmp(baseName.c_str(), r.allowedFile) == 0) continue;
            if (code.find(r.token) != std::string::npos) {
                std::cerr << "[FAIL] UI non-blocking invariant violated in " << baseName
                          << ": forbidden token '" << r.token << "' (" << r.reason << ")\n";
                ++gFailures;
            }
        }
    }
}

static void testNonBlockingRuntimeHelpers() {
    // 1) Pre-launch hardware probe policy: Auto/GPU/CPU never spawn an extra boot subprocess;
    //    only uncached NPU without explicit device override probes before launch.
    ManagedLlamaConfig ml;
    ml.flashAttn = "auto";
    ml.gpuLayers = 99;

    ml.accelMode = "auto";
    EXPECT_TRUE(!shouldProbeHardwareBeforeLaunch(ml, false));
    EXPECT_TRUE(!shouldProbeHardwareBeforeLaunch(ml, true));
    ml.accelMode = "gpu";
    EXPECT_TRUE(!shouldProbeHardwareBeforeLaunch(ml, false));
    ml.accelMode = "cpu";
    EXPECT_TRUE(!shouldProbeHardwareBeforeLaunch(ml, false));
    ml.accelMode = "npu";
    EXPECT_TRUE(shouldProbeHardwareBeforeLaunch(ml, false));
    EXPECT_TRUE(!shouldProbeHardwareBeforeLaunch(ml, true));
    ml.accelDevice = "HTP0";
    EXPECT_TRUE(!shouldProbeHardwareBeforeLaunch(ml, false));
    ml.accelDevice.clear();

    // 2) Subprocess priority class must remain below normal so UI, DWM, and cursor hooks never starve
    EXPECT_EQ(LocalRuntimeManager::managedSubprocessPriorityClass(),
              static_cast<DWORD>(BELOW_NORMAL_PRIORITY_CLASS));

    // 2b) Managed llama-server environment block disables Vulkan host-visible BAR VRAM contention
    // by default (preventing 110-360ms WDDM/DWM compositor stalls) while honoring explicit user overrides.
    {
        auto unpackEnv = [](const std::vector<wchar_t>& blk) {
            std::vector<std::wstring> out;
            size_t i = 0;
            while (i < blk.size() && blk[i] != L'\0') {
                std::wstring s(&blk[i]);
                i += s.size() + 1;
                out.push_back(std::move(s));
            }
            return out;
        };

        auto blkDefault = buildManagedLlamaEnvBlock({ L"Z_VAR=1", L"PATH=C:\\Windows", L"A_VAR=ok" });
        EXPECT_TRUE(blkDefault.size() >= 2 && blkDefault[blkDefault.size() - 1] == L'\0' &&
                    blkDefault[blkDefault.size() - 2] == L'\0');
        auto itemsDefault = unpackEnv(blkDefault);
        EXPECT_EQ(itemsDefault.size(), static_cast<size_t>(4));
        EXPECT_TRUE(std::find(itemsDefault.begin(), itemsDefault.end(),
                              L"GGML_VK_DISABLE_HOST_VISIBLE_VIDMEM=1") != itemsDefault.end());
        // Sorted case-insensitively as required by Win32 Unicode environment blocks
        EXPECT_TRUE(itemsDefault[0] == L"A_VAR=ok");
        EXPECT_TRUE(itemsDefault[1] == L"GGML_VK_DISABLE_HOST_VISIBLE_VIDMEM=1");
        EXPECT_TRUE(itemsDefault[2] == L"PATH=C:\\Windows");
        EXPECT_TRUE(itemsDefault[3] == L"Z_VAR=1");

        auto blkOverride = buildManagedLlamaEnvBlock({ L"PATH=C:\\Windows", L"ggml_vk_disable_host_visible_vidmem=0" });
        auto itemsOverride = unpackEnv(blkOverride);
        EXPECT_EQ(itemsOverride.size(), static_cast<size_t>(2));
        EXPECT_TRUE(std::find(itemsOverride.begin(), itemsOverride.end(),
                              L"GGML_VK_DISABLE_HOST_VISIBLE_VIDMEM=1") == itemsOverride.end());
        EXPECT_TRUE(std::find(itemsOverride.begin(), itemsOverride.end(),
                              L"ggml_vk_disable_host_visible_vidmem=0") != itemsOverride.end());
    }

    // 3) Unprobed Auto launch omits --device and uses flash-attn auto so boot needs no extra subprocess
    ml.accelMode = "auto";
    HardwareAccelInventory unprobed;
    auto rAuto = resolveAccelLaunch(ml, false, unprobed);
    EXPECT_EQ(rAuto.effectiveBackend, std::string("Auto"));
    EXPECT_EQ(rAuto.deviceArg, std::string(""));
    EXPECT_EQ(rAuto.effectiveGpuLayers, 99);
    EXPECT_EQ(rAuto.flashAttnArg, std::string("auto"));

    // 4) Uncached hardware probe lookup is O(1) non-blocking and never spawns a subprocess
    auto t0 = std::chrono::steady_clock::now();
    HardwareAccelInventory cachedOut;
    bool hit = LocalRuntimeManager::tryGetCachedHardwareAccel("nonexistent/path/llama-server.exe", cachedOut);
    double cacheMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    EXPECT_TRUE(!hit);
    EXPECT_TRUE(cacheMs < 50.0);

    // 5) Fast loopback listener check returns immediately on an unbound port (no 350ms HTTP connect wait!)
    auto t1 = std::chrono::steady_clock::now();
    bool listening = LocalRuntimeManager::isLocalPortListening(59127);
    double tcpMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
    EXPECT_TRUE(!listening);
    EXPECT_TRUE(tcpMs < 50.0);

    // 6) waitUntilHealthy aborts cooperatively when cancelFlag flips (never stalls shutdown or config reload)
    {
        std::atomic<bool> cancelWait{ false };
        std::thread canceler([&]() {
            Sleep(35);
            cancelWait.store(true, std::memory_order_release);
        });
        auto tw0 = std::chrono::steady_clock::now();
        bool ok = LocalRuntimeManager::waitUntilHealthy(59127, 10000, &cancelWait);
        double waitMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tw0).count();
        canceler.join();
        EXPECT_TRUE(!ok);
        EXPECT_TRUE(waitMs < 250.0);
    }

    // 7) probeHardwareAccel honors pre-cancelled flag & concurrent callers cleanly without hanging
    {
        std::atomic<bool> preCancel{ true };
        auto tp0 = std::chrono::steady_clock::now();
        auto p1 = LocalRuntimeManager::probeHardwareAccel("nonexistent/cancel_test/llama-server.exe", &preCancel);
        double pMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tp0).count();
        EXPECT_TRUE(!p1.probed);
        EXPECT_TRUE(pMs < 50.0);

        std::atomic<bool> noCancel{ false };
        HardwareAccelInventory r1, r2;
        std::thread th1([&]() { r1 = LocalRuntimeManager::probeHardwareAccel("nonexistent/dedup_test/llama-server.exe", &noCancel); });
        std::thread th2([&]() { r2 = LocalRuntimeManager::probeHardwareAccel("nonexistent/dedup_test/llama-server.exe", &noCancel); });
        th1.join();
        th2.join();
        EXPECT_TRUE(r1.probed && r2.probed);
    }

    // 8) probeExternalServers fast-fails unbound loopback ports well under 1500ms
    std::atomic<bool> cancel{ false };
    auto t2 = std::chrono::steady_clock::now();
    (void)LocalRuntimeManager::probeExternalServers(&cancel);
    double extMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t2).count();
    EXPECT_TRUE(extMs < 1500.0);

    // 9) requestStop() + stopManagedLlama() is instant on idle manager
    LocalRuntimeManager mgr;
    auto t3 = std::chrono::steady_clock::now();
    mgr.requestStop();
    mgr.stopManagedLlama();
    double stopMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t3).count();
    EXPECT_TRUE(stopMs < 50.0);
}

void testI18nAndDefaults() {
    // 1) All 13 major UI languages have non-empty strings across core StrIds
    const StrId keyIds[] = {
        StrId::Ok, StrId::Cancel, StrId::Close, StrId::SaveAndApply, StrId::SetFooterSaved, StrId::Settings,
        StrId::TraySetupGuide, StrId::PopupFallbackTitle, StrId::PopupFallbackLoading,
        StrId::PopupFallbackFailed, StrId::PopupAiHeader, StrId::PopupAiContextHeader, StrId::SetLblUiLanguage,
        StrId::SetLblSourceLanguages, StrId::SetLblTargetLanguage, StrId::SetSecStartup,
        StrId::SetToggleLaunchStartupTitle, StrId::SetToggleLaunchStartupSub,
        StrId::SetToggleStartMinimizedTitle, StrId::SetToggleStartMinimizedSub,
        StrId::OnbWindowTitle,
        StrId::OnbStep1Title, StrId::OnbStep2Title, StrId::OnbStep3Title, StrId::OnbStep4Title,
        StrId::OnbBtnStart
    };
    for (size_t li = 0; li < kUiLangCount; ++li) {
        UiLang lang = static_cast<UiLang>(li);
        for (StrId id : keyIds) {
            const char* s = trUtf8(lang, id);
            EXPECT_TRUE(s != nullptr && s[0] != '\0');
            std::wstring ws = trW(lang, id);
            EXPECT_TRUE(!ws.empty());
        }
    }

    // 2) BCP-47 UI language parsing & formatting
    EXPECT_TRUE(parseUiLanguageCode("en-US") == UiLang::En);
    EXPECT_TRUE(parseUiLanguageCode("zh-CN") == UiLang::ZhHans);
    EXPECT_TRUE(parseUiLanguageCode("zh-Hans") == UiLang::ZhHans);
    EXPECT_TRUE(parseUiLanguageCode("zh-TW") == UiLang::ZhHant);
    EXPECT_TRUE(parseUiLanguageCode("tr-TR") == UiLang::Tr);
    EXPECT_TRUE(parseUiLanguageCode("ar-SA") == UiLang::Ar);
    EXPECT_TRUE(parseUiLanguageCode("ja-JP") == UiLang::Ja);
    EXPECT_TRUE(parseUiLanguageCode("ko-KR") == UiLang::Ko);
    EXPECT_TRUE(parseUiLanguageCode("de-DE") == UiLang::De);
    EXPECT_TRUE(parseUiLanguageCode("fr-FR") == UiLang::Fr);
    EXPECT_TRUE(parseUiLanguageCode("es-ES") == UiLang::Es);
    EXPECT_TRUE(parseUiLanguageCode("ru-RU") == UiLang::Ru);
    EXPECT_TRUE(parseUiLanguageCode("pt-BR") == UiLang::Pt);
    EXPECT_TRUE(parseUiLanguageCode("it-IT") == UiLang::It);

    EXPECT_EQ(trFmtW(UiLang::En, StrId::MainHoverActiveFmt, L"Ctrl + Alt", L"200"),
              std::wstring(L"Hover: Ctrl + Alt \x00B7 200ms"));

    // 3) Fresh-install language defaults keep uiLanguage = "auto" and onboardingCompleted = false
    AppConfig fresh;
    applyFreshInstallLanguageDefaults(fresh);
    EXPECT_EQ(fresh.uiLanguage, std::string("auto"));
    EXPECT_TRUE(!fresh.onboardingCompleted);
    EXPECT_TRUE(!fresh.sourceLanguages.empty());
    EXPECT_TRUE(!fresh.targetLanguage.empty());

    // 4) Specific defaults for Chinese, Turkish, English system locales
    EXPECT_EQ(defaultTargetLanguageForUiLang(UiLang::ZhHans), std::string("Simplified Chinese"));
    EXPECT_EQ(defaultTargetLanguageForUiLang(UiLang::Tr), std::string("Turkish"));
    EXPECT_EQ(defaultTargetLanguageForUiLang(UiLang::En), std::string("English"));
    auto trSources = defaultSourceLanguagesForUiLang(UiLang::Tr);
    EXPECT_TRUE(!trSources.empty() && trSources[0] == "en");
}

void testMultilingualConfigRoundTrip() {
    wchar_t tmpDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpDir);
    std::wstring cfgPath = std::wstring(tmpDir) + L"hoverdict_test_i18n_cfg.json";

    AppConfig out;
    out.uiLanguage = "tr";
    out.sourceLanguages = { "en", "zh", "tr" };
    out.targetLanguage = "Turkish";
    out.onboardingCompleted = true;
    out.dictionaries.clear();
    EXPECT_TRUE(saveConfig(cfgPath, out));

    AppConfig in;
    EXPECT_TRUE(loadConfig(cfgPath, in));
    EXPECT_EQ(in.uiLanguage, std::string("tr"));
    EXPECT_EQ(in.sourceLanguages.size(), static_cast<size_t>(3));
    EXPECT_EQ(in.sourceLanguages[0], std::string("en"));
    EXPECT_EQ(in.sourceLanguages[1], std::string("zh"));
    EXPECT_EQ(in.sourceLanguages[2], std::string("tr"));
    EXPECT_EQ(in.targetLanguage, std::string("Turkish"));
    EXPECT_TRUE(in.onboardingCompleted);
    EXPECT_TRUE(in.dictionaries.empty());

    // Legacy config without onboarding_completed must migrate to onboardingCompleted = true
    std::wstring legacyPath = std::wstring(tmpDir) + L"hoverdict_test_legacy_cfg.json";
    {
        std::ofstream ofs(legacyPath, std::ios::binary);
        ofs << R"({"enabled":true,"target_language":"Simplified Chinese","dictionaries":["dicts/ecdict.hdict"]})";
    }
    AppConfig legacy;
    EXPECT_TRUE(loadConfig(legacyPath, legacy));
    EXPECT_TRUE(legacy.onboardingCompleted);
    EXPECT_EQ(legacy.uiLanguage, std::string("auto"));

    DeleteFileW(cfgPath.c_str());
    DeleteFileW(legacyPath.c_str());
}

void testStartupConfigAndRegistry() {
    // 1) Defaults & config.json round-trip
    AppConfig defCfg;
    EXPECT_TRUE(!defCfg.launchAtStartup);
    EXPECT_TRUE(!defCfg.startMinimized);

    wchar_t tmpDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpDir);
    std::wstring cfgPath = std::wstring(tmpDir) + L"hoverdict_test_startup_cfg.json";

    AppConfig out;
    out.launchAtStartup = true;
    out.startMinimized = true;
    EXPECT_TRUE(saveConfig(cfgPath, out));

    AppConfig in;
    EXPECT_TRUE(loadConfig(cfgPath, in));
    EXPECT_TRUE(in.launchAtStartup);
    EXPECT_TRUE(in.startMinimized);

    out.launchAtStartup = false;
    out.startMinimized = false;
    EXPECT_TRUE(saveConfig(cfgPath, out));
    EXPECT_TRUE(loadConfig(cfgPath, in));
    EXPECT_TRUE(!in.launchAtStartup);
    EXPECT_TRUE(!in.startMinimized);

    // Legacy config without startup keys defaults both to false
    {
        std::ofstream ofs(cfgPath, std::ios::binary | std::ios::trunc);
        ofs << R"({"enabled":true,"hold_ms":200})";
    }
    AppConfig legacy;
    legacy.launchAtStartup = false;
    legacy.startMinimized = false;
    EXPECT_TRUE(loadConfig(cfgPath, legacy));
    EXPECT_TRUE(!legacy.launchAtStartup);
    EXPECT_TRUE(!legacy.startMinimized);
    DeleteFileW(cfgPath.c_str());

    // 2) Startup command quoting & minimized-boot precedence
    EXPECT_EQ(buildStartupCommand(L"C:\\Program Files\\HoverDict\\HoverDict.exe"),
              std::wstring(L"\"C:\\Program Files\\HoverDict\\HoverDict.exe\""));
    EXPECT_EQ(buildStartupCommand(L"  \"C:\\Tools\\HoverDict.exe\"  "),
              std::wstring(L"\"C:\\Tools\\HoverDict.exe\""));
    EXPECT_EQ(buildStartupCommand(L"   "), std::wstring(L""));
    EXPECT_TRUE(!getCurrentExePathW().empty());

    EXPECT_TRUE(!resolveStartMinimized(false, false, false, false));
    EXPECT_TRUE(resolveStartMinimized(true, false, false, false));
    EXPECT_TRUE(resolveStartMinimized(false, true, false, false));
    EXPECT_TRUE(!resolveStartMinimized(true, false, true, false));
    EXPECT_TRUE(!resolveStartMinimized(true, false, false, true));
    EXPECT_TRUE(!resolveStartMinimized(false, true, false, true));

    // 3) Isolated HKCU registry sync round-trip (never touches real Windows Run key!)
    const wchar_t* testRunKey = L"Software\\HoverDict_UnitTest_Startup\\Run";
    const wchar_t* testAppKey = L"Software\\HoverDict_UnitTest_Startup\\Approved";
    const wchar_t* testVal = L"HoverDictTest";
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\HoverDict_UnitTest_Startup");

    std::string err;
    std::wstring readCmd;
    EXPECT_TRUE(!readStartupCommandFromReg(testRunKey, testVal, readCmd));
    EXPECT_TRUE(syncStartupRegistrationInReg(testRunKey, testAppKey, testVal, L"", false, false, &err));

    EXPECT_TRUE(syncStartupRegistrationInReg(
        testRunKey, testAppKey, testVal, L"C:\\Dir One\\HoverDict.exe", true, false, &err));
    EXPECT_TRUE(readStartupCommandFromReg(testRunKey, testVal, readCmd));
    EXPECT_EQ(readCmd, std::wstring(L"\"C:\\Dir One\\HoverDict.exe\""));

    // Updating path (e.g. portable folder moved) overwrites old command cleanly
    EXPECT_TRUE(syncStartupRegistrationInReg(
        testRunKey, testAppKey, testVal, L"D:\\Moved\\HoverDict.exe", true, false, &err));
    EXPECT_TRUE(readStartupCommandFromReg(testRunKey, testVal, readCmd));
    EXPECT_EQ(readCmd, std::wstring(L"\"D:\\Moved\\HoverDict.exe\""));

    // Simulated Task Manager disabled StartupApproved entry: preserved on passive boot sync, cleared on explicit enable
    {
        HKEY hApp = nullptr;
        EXPECT_EQ(RegCreateKeyExW(HKEY_CURRENT_USER, testAppKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hApp, nullptr),
                  static_cast<LONG>(ERROR_SUCCESS));
        const BYTE disabledBlob[12] = { 0x03, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
        EXPECT_EQ(RegSetValueExW(hApp, testVal, 0, REG_BINARY, disabledBlob, sizeof(disabledBlob)),
                  static_cast<LONG>(ERROR_SUCCESS));
        RegCloseKey(hApp);
    }
    EXPECT_TRUE(syncStartupRegistrationInReg(
        testRunKey, testAppKey, testVal, L"D:\\Moved\\HoverDict.exe", true, false, &err));
    EXPECT_EQ(RegGetValueW(HKEY_CURRENT_USER, testAppKey, testVal, RRF_RT_ANY, nullptr, nullptr, nullptr),
              static_cast<LONG>(ERROR_SUCCESS));

    EXPECT_TRUE(syncStartupRegistrationInReg(
        testRunKey, testAppKey, testVal, L"D:\\Moved\\HoverDict.exe", true, true, &err));
    EXPECT_EQ(RegGetValueW(HKEY_CURRENT_USER, testAppKey, testVal, RRF_RT_ANY, nullptr, nullptr, nullptr),
              static_cast<LONG>(ERROR_FILE_NOT_FOUND));

    // Disabling deletes Run entry cleanly
    EXPECT_TRUE(syncStartupRegistrationInReg(testRunKey, testAppKey, testVal, L"", false, true, &err));
    EXPECT_TRUE(!readStartupCommandFromReg(testRunKey, testVal, readCmd));

    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\HoverDict_UnitTest_Startup");
}

void testDictDownloaderBuilders() {
    // 1) Recommendations prioritize matching source/target pairs
    auto recEnTr = recommendedDictIdsForConfig({ "en" }, "Turkish");
    EXPECT_TRUE(!recEnTr.empty() && recEnTr[0] == "freedict-eng-tur");
    auto recEnZh = recommendedDictIdsForConfig({ "en" }, "Simplified Chinese");
    EXPECT_TRUE(!recEnZh.empty() && recEnZh[0] == "ecdict-compact");
    auto recZhEn = recommendedDictIdsForConfig({ "zh" }, "English");
    EXPECT_TRUE(!recZhEn.empty() && recZhEn[0] == "cc-cedict");
    auto recTrEn = recommendedDictIdsForConfig({ "tr" }, "English");
    EXPECT_TRUE(!recTrEn.empty() && recTrEn[0] == "freedict-tur-eng");

    wchar_t tmpDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpDir);

    // 2) Pure-C++ ECDICT CSV -> .hdict round-trip (verifies BOTH zh senses & enSenses!)
    std::wstring csvPath = std::wstring(tmpDir) + L"hoverdict_test_ecdict.csv";
    std::wstring ecHdict = std::wstring(tmpDir) + L"hoverdict_test_ecdict.hdict";
    {
        std::ofstream ofs(csvPath, std::ios::binary);
        ofs << "word,phonetic,definition,translation,pos,collins,oxford,tag,bnc,frq,exchange,detail,audio\n";
        ofs << "resilient,r\xC9\xAA'z\xC9\xAAlj\xC9\x99nt,\"a. recovering readily from adversity\",\"a. \xE6\x9C\x89\xE5\xBC\xB9\xE6\x80\xA7\xE7\x9A\x84\\na. \xE6\x9C\x89\xE9\x9F\xA7\xE6\x80\xA7\xE7\x9A\x84\",a:100,3,1,toefl gre,5000,4000,,,\n";
    }
    std::string err;
    EXPECT_TRUE(buildHdictFromEcdictCsv(csvPath, ecHdict, true, nullptr, err));
    {
        HdictReader r;
        EXPECT_TRUE(r.open(ecHdict));
        DictEntry e;
        EXPECT_TRUE(r.lookupExact("resilient", e));
        EXPECT_TRUE(e.found);
        EXPECT_EQ(e.headword, std::string("resilient"));
        EXPECT_TRUE(!e.senses.empty());
        EXPECT_TRUE(!e.enSenses.empty());
        EXPECT_TRUE(e.enSenses[0].zh.find("recovering") != std::string::npos);
        EXPECT_TRUE(e.tags.find("TOEFL") != std::string::npos);
    }

    // 3) Pure-C++ CC-CEDICT -> .hdict round-trip (Simplified + Traditional + Pinyin)
    std::wstring ceHdict = std::wstring(tmpDir) + L"hoverdict_test_cedict.hdict";
    std::string cedictSample =
        "# CC-CEDICT sample\n"
        "\xE7\xA5\x9E\xE7\xB6\x93\xE7\xB6\xB2\xE7\xB5\xA1 \xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C [shen2 jing1 wang3 luo4] /neural network/\n"
        "\xE5\xBB\xBA\xE6\xA8\xA1 \xE5\xBB\xBA\xE6\xA8\xA1 [jian4 mo2] /modeling/to build a model/\n";
    EXPECT_TRUE(buildHdictFromCedictText(cedictSample, ceHdict, nullptr, err));
    {
        DictManager dm;
        dm.loadFromPaths({ wideToUtf8(ceHdict) });
        DictEntry simp = dm.lookup("\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C"); // 神经网络
        EXPECT_TRUE(simp.found);
        EXPECT_EQ(simp.phonetic, std::string("shen2 jing1 wang3 luo4"));
        EXPECT_TRUE(!simp.senses.empty() && simp.senses[0].zh.find("neural network") != std::string::npos);

        DictEntry trad = dm.lookup("\xE7\xA5\x9E\xE7\xB6\x93\xE7\xB6\xB2\xE7\xB5\xA1"); // 神經網絡
        EXPECT_TRUE(trad.found);
    }

    // 4) Turkish UTF-8 case folding dictionary lookup (İstanbul / öğrenci / çözümleme)
    std::wstring trHdict = std::wstring(tmpDir) + L"hoverdict_test_tr.hdict";
    std::vector<HdictRawEntry> trEntries = {
        { toLowerUtf8("\xC4\xB0stanbul", true), "\xC4\xB0stanbul", "", "", "", "Istanbul", "Istanbul" },
        { toLowerUtf8("\xC3\xB6\xC4\x9Frenci", true), "\xC3\xB6\xC4\x9Frenci", "", "", "", "student", "student" },
        { toLowerUtf8("\xC3\xA7\xC3\xB6z\xC3\xBCmleme", true), "\xC3\xA7\xC3\xB6z\xC3\xBCmleme", "", "", "", "analysis", "analysis" }
    };
    EXPECT_TRUE(writeHdictFile(trHdict, "TR-TEST", std::move(trEntries), err));
    {
        DictManager dm;
        dm.loadFromPaths({ wideToUtf8(trHdict) });
        EXPECT_TRUE(dm.lookup("\xC4\xB0STANBUL").found);
        EXPECT_TRUE(dm.lookup("\xC3\x96\xC4\x9E" "RENC\xC4\xB0").found);
        EXPECT_TRUE(dm.lookup("\xC3\x87\xC3\xB6z\xC3\xBCmleme").found);
    }

    DeleteFileW(csvPath.c_str());
    DeleteFileW(ecHdict.c_str());
    DeleteFileW(ceHdict.c_str());
    DeleteFileW(trHdict.c_str());
    // Verify expanded open-source catalog, FreeDict JSON parser, Source x Target filtering & localized catalog strings
    {
        const auto& cat = getOfficialDictCatalog();
        EXPECT_TRUE(cat.size() >= 35);
        EXPECT_EQ(iso639_3ToShortCode("eng"), std::string("en"));
        EXPECT_EQ(iso639_3ToShortCode("zho"), std::string("zh"));
        EXPECT_EQ(iso639_3ToShortCode("tur"), std::string("tr"));
        EXPECT_EQ(iso639_3ToShortCode("deu"), std::string("de"));
        EXPECT_EQ(targetLanguageNameToShortCode("Simplified Chinese"), std::string("zh"));
        EXPECT_EQ(targetLanguageNameToShortCode("Turkish"), std::string("tr"));

        // Source x Target filtering: EN -> TR finds eng-tur; EN -> EN matches ECDICT altTargetLang
        auto enToTr = filterDictCatalog(cat, "en", "tr");
        EXPECT_TRUE(!enToTr.empty());
        EXPECT_EQ(enToTr[0].id, std::string("freedict-eng-tur"));

        auto enToEn = filterDictCatalog(cat, "en", "en");
        EXPECT_TRUE(enToEn.size() >= 2);
        EXPECT_EQ(enToEn[0].id, std::string("ecdict-compact"));

        auto srcLangs = collectDictCatalogLanguages(cat, true);
        auto tgtLangs = collectDictCatalogLanguages(cat, false);
        EXPECT_TRUE(srcLangs.size() >= 12);
        EXPECT_TRUE(tgtLangs.size() >= 12);

        // Parse live FreeDict JSON schema sample
        const std::string sampleJson = R"([
            {"name":"eng-tur","headwords":"36589","edition":"0.3","releases":[
                {"platform":"src","size":"123","URL":"https://example/src.tar.xz"},
                {"platform":"stardict","size":"2130360","URL":"https://download.freedict.org/dictionaries/eng-tur/0.3/freedict-eng-tur-0.3.stardict.tar.xz"}
            ]},
            {"name":"jpn-deu","headwords":"109546","edition":"0.2.0","releases":[
                {"platform":"stardict","size":"4587148","URL":"https://download.freedict.org/dictionaries/jpn-deu/0.2.0/freedict-jpn-deu-0.2.0.stardict.tar.xz"}
            ]}
        ])";
        std::vector<OfficialDictSpec> parsed;
        EXPECT_TRUE(parseFreeDictDatabaseJson(sampleJson, parsed));
        EXPECT_EQ(parsed.size(), static_cast<size_t>(2));
        EXPECT_EQ(parsed[0].sourceLang, std::string("en"));
        EXPECT_EQ(parsed[0].targetLang, std::string("tr"));
        EXPECT_EQ(parsed[0].approxHeadwords, static_cast<uint32_t>(36589));
        EXPECT_EQ(parsed[1].sourceLang, std::string("ja"));
        EXPECT_EQ(parsed[1].targetLang, std::string("de"));

        // Localized official model badges/descriptions & ALL 52 FreeDict ISO language codes
        EXPECT_TRUE(localizedModelTierBadge(UiLang::ZhHans, "qwen3.5-9b-q4_k_m", "Recommended") != L"Recommended");
        EXPECT_TRUE(localizedModelSummary(UiLang::ZhHans, "hy-mt3-7b-q4_k_m", "fallback") != L"fallback");
        EXPECT_TRUE(localizedModelTierBadge(UiLang::Tr, "qwen3.5-9b-q4_k_m", "Recommended") != L"Recommended");
        EXPECT_TRUE(localizedDictLanguageName(UiLang::ZhHans, "tr").find(L"\x571F\x8033\x5176") != std::wstring::npos);

        const char* kAllFreeDictCodes[] = {
            "afr", "ara", "ast", "bre", "bul", "cat", "ces", "ckb", "cym", "dan", "deu", "ell",
            "eng", "epo", "est", "fin", "fra", "gla", "gle", "hin", "hrv", "hun", "ind", "isl",
            "ita", "jpn", "kha", "kmr", "kur", "lat", "lit", "mkd", "mlg", "nld", "nno", "nob",
            "nor", "oci", "pol", "por", "rom", "rus", "san", "slk", "slv", "spa", "srp", "swe",
            "swh", "tur", "wol", "zho"
        };
        for (const char* c3 : kAllFreeDictCodes) {
            std::string shortCode = iso639_3ToShortCode(c3);
            std::wstring enName = localizedDictLanguageName(UiLang::En, shortCode);
            std::wstring zhName = localizedDictLanguageName(UiLang::ZhHans, shortCode);
            std::wstring trName = localizedDictLanguageName(UiLang::Tr, shortCode);
            EXPECT_TRUE(enName.size() > 3);
            EXPECT_TRUE(zhName.size() > 3);
            EXPECT_TRUE(trName.size() > 3);
        }
    }
}

void testMultilingualCodeMathAndFallbackOcr() {
    // 1) Turkish diacritics MUST NOT be rejected as mojibake and MUST keep accents intact
    EXPECT_TRUE(!looksLikeMojibakeToken("d\xC3\xBC\xC5\x9F\xC3\xBCn\xC3\xBC\xC5\x9F")); // düşünüş
    EXPECT_TRUE(!looksLikeMojibakeToken("g\xC3\xB6r\xC3\xBCnt\xC3\xBCleme"));         // görüntüleme
    EXPECT_TRUE(!looksLikeMojibakeToken("\xC3\xA7\xC3\xB6z\xC3\xBCmleme"));           // çözümleme
    EXPECT_TRUE(!looksLikeMojibakeToken("\xC4\xB0stanbul'da"));                        // İstanbul'da
    EXPECT_TRUE(looksLikeMojibakeToken("eJ12Jl"));                                     // en-US OCR on Arabic
    EXPECT_TRUE(looksLikeMojibakeToken("CIS-iJl"));                                    // en-US OCR on Arabic
    EXPECT_TRUE(!looksLikeMojibakeToken("base64Encode"));                              // valid camelCase code
    EXPECT_TRUE(!looksLikeMojibakeToken("utf8ToWide"));                                // valid camelCase code
    EXPECT_TRUE(!looksLikeMojibakeToken("H2O"));                                       // valid chemical formula
    EXPECT_EQ(cleanLookupToken("\xC3\xB6\xC4\x9Frenci,"), std::string("\xC3\xB6\xC4\x9Frenci")); // öğrenci
    EXPECT_EQ(cleanLookupToken("\xC3\xA7\xC3\xB6z\xC3\xBCmleme."), std::string("\xC3\xA7\xC3\xB6z\xC3\xBCmleme"));

    // Turkish sentence with vb. abbreviation
    {
        OcrLineBox trLine;
        trLine.screenRect = { 20, 40, 620, 62 };
        trLine.words = {
            { "Algoritmalar,", { 20,  40, 140, 62 } },
            { "metin,",        { 148, 40, 210, 62 } },
            { "ses",           { 218, 40, 250, 62 } },
            { "vb.",           { 258, 40, 286, 62 } },
            { "verileri",      { 294, 40, 368, 62 } },
            { "\xC3\xA7\xC3\xB6z\xC3\xBCmleyebilir.", { 376, 40, 520, 62 } } // çözümleyebilir.
        };
        OcrPickupOptions trOpts;
        trOpts.sourceLanguages = { "tr", "en" };
        OcrHit hit = extractHoveredWordAndSentence({ trLine }, 440, 51, 96, nullptr, trOpts);
        EXPECT_TRUE(hit.found);
        EXPECT_EQ(hit.word, std::string("\xC3\xA7\xC3\xB6z\xC3\xBCmleyebilir"));
        EXPECT_TRUE(hit.sentence.find("Algoritmalar") != std::string::npos);
        EXPECT_TRUE(hit.sentence.find("vb.") != std::string::npos);
    }

    // 2) Chinese compound grouping when "zh" is in sourceLanguages
    {
        OcrLineBox zhLine;
        zhLine.screenRect = { 20, 40, 420, 64 };
        zhLine.words = {
            { "\xE6\x88\x91", { 20,  40, 44,  64 } }, // 我
            { "\xE4\xBB\xAC", { 44,  40, 68,  64 } }, // 们
            { "\xE5\x9C\xA8", { 68,  40, 92,  64 } }, // 在
            { "PyTorch",      { 98,  40, 178, 64 } },
            { "\xE4\xB8\xAD", { 184, 40, 208, 64 } }, // 中
            { "\xE5\xAE\x9E", { 208, 40, 232, 64 } }, // 实
            { "\xE7\x8E\xB0", { 232, 40, 256, 64 } }, // 现
            { "\xE7\xA5\x9E", { 256, 40, 280, 64 } }, // 神
            { "\xE7\xBB\x8F", { 280, 40, 304, 64 } }, // 经
            { "\xE7\xBD\x91", { 304, 40, 328, 64 } }, // 网
            { "\xE7\xBB\x9C", { 328, 40, 352, 64 } }, // 络
            { "\xE3\x80\x82", { 352, 40, 370, 64 } }  // 。
        };
        OcrPickupOptions zhOpts;
        zhOpts.sourceLanguages = { "zh", "en" };
        auto knownFn = [](const std::string& w) {
            return w == "\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C" || w == "PyTorch";
        };
        OcrHit zhCompound = extractHoveredWordAndSentence({ zhLine }, 290, 52, 96, knownFn, zhOpts);
        EXPECT_TRUE(zhCompound.found);
        EXPECT_EQ(zhCompound.word, std::string("\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C"));
        EXPECT_TRUE(!zhCompound.isProvisionalCjkChar);

        // Hovering English brand inside mixed Chinese+English sentence picks "PyTorch"
        OcrHit mixedEn = extractHoveredWordAndSentence({ zhLine }, 135, 52, 96, knownFn, zhOpts);
        EXPECT_TRUE(mixedEn.found);
        EXPECT_EQ(mixedEn.word, std::string("PyTorch"));
    }

    // 3) Unselected language (Arabic) returns !found for Vision LLM fallback without stealing neighbor English word!
    {
        OcrLineBox arLine;
        arLine.screenRect = { 20, 40, 300, 66 };
        arLine.words = {
            { "AI",                                   { 20,  40, 50,  66 } },
            { "\xD8\xA7\xD9\x84\xD8\xB0\xD9\x83\xD8\xA7\xD8\xA1", { 64,  40, 148, 66 } }, // الذكاء
            { "\xD8\xA7\xD9\x84\xD8\xA7\xD8\xB5\xD8\xB7\xD9\x86\xD8\xA7\xD8\xB9\xD9\x8A", { 156, 40, 270, 66 } } // الاصطناعي
        };
        OcrPickupOptions enZhTr;
        enZhTr.sourceLanguages = { "en", "zh", "tr" };
        OcrHit fallbackHit = extractHoveredWordAndSentence({ arLine }, 100, 52, 96, nullptr, enZhTr);
        EXPECT_TRUE(!fallbackHit.found);

        // Once Arabic IS selected, OCR picks it up directly!
        OcrPickupOptions withAr;
        withAr.sourceLanguages = { "ar", "en" };
        OcrHit arHit = extractHoveredWordAndSentence({ arLine }, 100, 52, 96, nullptr, withAr);
        EXPECT_TRUE(arHit.found);
        EXPECT_EQ(arHit.word, std::string("\xD8\xA7\xD9\x84\xD8\xB0\xD9\x83\xD8\xA7\xD8\xA1"));

        // en-US / zh-Hans OCR hallucinating "ISj" / "Jl" on Arabic pixels must defer (!found) to Vision fallback
        OcrLineBox arHalluc;
        arHalluc.screenRect = { 20, 40, 220, 66 };
        arHalluc.words = {
            { "ISj", { 20, 40, 72, 66 } },
            { "Jl",  { 84, 40, 120, 66 } }
        };
        auto noDict = [](const std::string&) { return false; };
        EXPECT_TRUE(!extractHoveredWordAndSentence({ arHalluc }, 45, 52, 96, noDict, enZhTr).found);
        EXPECT_TRUE(!extractHoveredWordAndSentence({ arHalluc }, 100, 52, 96, noDict, enZhTr).found);
    }

    // 4) Words surrounded by complicated math equations
    {
        EXPECT_TRUE(!looksLikeGarbledOcrText("L(\xCE\xB8) = \xCE\xA3_i \xCE\xB1_i log p(y_i|x_i) defines the regularized objective."));
        OcrLineBox mathLine;
        mathLine.screenRect = { 20, 40, 720, 64 };
        mathLine.words = {
            { "L(\xCE\xB8)",         { 20,  40, 68,  64 } },
            { "=",                   { 74,  40, 90,  64 } },
            { "\xCE\xA3_i",          { 96,  40, 130, 64 } },
            { "f(x)=convex(x)+g(y)", { 140, 40, 340, 64 } },
            { "defines",             { 350, 40, 425, 64 } },
            { "the",                 { 433, 40, 468, 64 } },
            { "regularized",         { 476, 40, 586, 64 } },
            { "objective.",          { 594, 40, 690, 64 } }
        };
        OcrHit hReg = extractHoveredWordAndSentence({ mathLine }, 530, 52, 96);
        EXPECT_TRUE(hReg.found);
        EXPECT_EQ(hReg.word, std::string("regularized"));
        EXPECT_TRUE(hReg.sentence.find("objective") != std::string::npos);

        // Glued math expression: hovering over "convex" inside "f(x)=convex(x)+g(y)" (chars 5..11 out of 19)
        OcrHit hConv = extractHoveredWordAndSentence({ mathLine }, 220, 52, 96);
        EXPECT_TRUE(hConv.found);
        EXPECT_EQ(hConv.word, std::string("convex"));
    }

    // 5) Words surrounded by code (snake_case, member access, templates, camelCase vs PascalCase)
    {
        OcrLineBox codeLine;
        codeLine.screenRect = { 20, 40, 760, 62 };
        codeLine.words = {
            { "dictMgr_.compute_gradient(loss_tensor);", { 20,  40, 420, 62 } },
            { "std::unordered_map<std::string,int>",     { 436, 40, 756, 62 } }
        };
        // Hover over "gradient" inside "dictMgr_.compute_gradient(loss_tensor);" (bytes 17..25 out of 40 -> x ~ 225)
        OcrHit hGrad = extractHoveredWordAndSentence({ codeLine }, 230, 51, 96);
        EXPECT_TRUE(hGrad.found);
        EXPECT_EQ(hGrad.word, std::string("gradient"));

        // Hover over "tensor" (bytes 31..37 out of 40 -> x ~ 360)
        OcrHit hTens = extractHoveredWordAndSentence({ codeLine }, 360, 51, 96);
        EXPECT_TRUE(hTens.found);
        EXPECT_EQ(hTens.word, std::string("tensor"));

        // Hover over "unordered" inside "std::unordered_map<std::string,int>" (bytes 5..14 out of 35 -> x ~ 520)
        OcrHit hUnord = extractHoveredWordAndSentence({ codeLine }, 520, 51, 96);
        EXPECT_TRUE(hUnord.found);
        EXPECT_EQ(hUnord.word, std::string("unordered"));

        // Lowercase camelCase splits ("isResilientNode"), PascalCase brand stays intact ("PyTorch")
        OcrLineBox camelLine;
        camelLine.screenRect = { 20, 80, 320, 102 };
        camelLine.words = {
            { "isResilientNode", { 20,  80, 170, 102 } },
            { "PyTorch",         { 190, 80, 260, 102 } }
        };
        OcrHit hCamel = extractHoveredWordAndSentence({ camelLine }, 80, 91, 96);
        EXPECT_TRUE(hCamel.found);
        EXPECT_EQ(hCamel.word, std::string("Resilient"));

        OcrHit hBrand = extractHoveredWordAndSentence({ camelLine }, 225, 91, 96);
        EXPECT_TRUE(hBrand.found);
        EXPECT_EQ(hBrand.word, std::string("PyTorch"));
    }

    // 6) Unsupported-script OCR hallucinations ("CIS-WI", "ISj", "CIS-iJl", "eJ12Jl") defer cleanly,
    //    while real acronyms/hyphenated terms ("HWND", "UTF-8", "co-op", "CI-CD" in prose) stay intact.
    {
        auto smallDict = [](const std::string& w) {
            return w == "deploy" || w == "pipeline" || w == "using" || w == "text";
        };
        OcrLineBox arHalluc;
        arHalluc.screenRect = { 20, 40, 360, 66 };
        arHalluc.words = {
            { "CIS-WI", { 20,  40, 110, 66 } },
            { "ISj",    { 120, 40, 170, 66 } },
            { "Jl",     { 180, 40, 220, 66 } },
            { "cISjJl", { 230, 40, 340, 66 } }
        };
        EXPECT_TRUE(!extractHoveredWordAndSentence({ arHalluc }, 60, 52, 96, smallDict).found);
        EXPECT_TRUE(!extractHoveredWordAndSentence({ arHalluc }, 145, 52, 96, smallDict).found);
        EXPECT_TRUE(!extractHoveredWordAndSentence({ arHalluc }, 200, 52, 96, smallDict).found);
        EXPECT_TRUE(!extractHoveredWordAndSentence({ arHalluc }, 285, 52, 96, smallDict).found);

        // Real acronyms & hyphenated prose stay intact
        OcrLineBox realLine;
        realLine.screenRect = { 20, 80, 620, 104 };
        realLine.words = {
            { "HWND",       { 20,  80, 80,  104 } },
            { "UTF-8",      { 96,  80, 160, 104 } },
            { "co-op",      { 176, 80, 240, 104 } },
            { "NON-LINEAR", { 256, 80, 360, 104 } },
            { "CI-CD",      { 376, 80, 440, 104 } },
            { "pipeline",   { 456, 80, 550, 104 } }
        };
        EXPECT_EQ(extractHoveredWordAndSentence({ realLine }, 50, 92, 96, smallDict).word, std::string("HWND"));
        EXPECT_EQ(extractHoveredWordAndSentence({ realLine }, 128, 92, 96, smallDict).word, std::string("UTF"));
        EXPECT_EQ(extractHoveredWordAndSentence({ realLine }, 208, 92, 96, smallDict).word, std::string("co-op"));
        EXPECT_EQ(extractHoveredWordAndSentence({ realLine }, 308, 92, 96, smallDict).word, std::string("NON-LINEAR"));
        EXPECT_EQ(extractHoveredWordAndSentence({ realLine }, 408, 92, 96, smallDict).word, std::string("CI-CD"));
    }
}

void testMultilingualAiParsingAndHighlighting() {
    // 1) Turkish highlighting & case-folding (İ/i, I/ı, ç, ö, ü, ş)
    auto trHl = highlightWordInSentence("Aksili\xC4\x9F" "e ra\xC4\x9Fmen diren\xC3\xA7li kald\xC4\xB1.", "D\xC4\xB0REN\xC3\x87L\xC4\xB0");
    EXPECT_EQ(trHl.highlights.size(), static_cast<size_t>(1));
    EXPECT_EQ(trHl.text.substr(trHl.highlights[0].start, trHl.highlights[0].length), std::string("diren\xC3\xA7li"));

    // 2) Chinese highlighting inside sentence
    auto zhHl = highlightWordInSentence("\xE6\x88\x91\xE4\xBB\xAC\xE5\x9C\xA8\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C\xE5\xBB\xBA\xE6\xA8\xA1\xE4\xB8\xAD\xE5\x8F\x96\xE5\xBE\x97\xE4\xBA\x86\xE7\xAA\x81\xE7\xA0\xB4\xE3\x80\x82",
                                        "\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C");
    EXPECT_EQ(zhHl.highlights.size(), static_cast<size_t>(1));
    EXPECT_EQ(zhHl.text.substr(zhHl.highlights[0].start, zhHl.highlights[0].length),
              std::string("\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C"));

    // 3) Arabic highlighting inside sentence
    auto arHl = highlightWordInSentence("\xD9\x8A\xD8\xB9\xD8\xAA\xD9\x85\xD8\xAF \xD8\xA7\xD9\x84\xD8\xB0\xD9\x83\xD8\xA7\xD8\xA1 \xD8\xA7\xD9\x84\xD8\xA7\xD8\xB5\xD8\xB7\xD9\x86\xD8\xA7\xD8\xB9\xD9\x8A.",
                                        "\xD8\xA7\xD9\x84\xD8\xB0\xD9\x83\xD8\xA7\xD8\xA1");
    EXPECT_EQ(arHl.highlights.size(), static_cast<size_t>(1));

    // 4) Provisional single CJK character expands to full AI compound word
    DictEntry missing;
    EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("\xE7\xA5\x9E", missing,
                                               "\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C",
                                               "\xE6\x88\x91\xE4\xBB\xAC\xE5\x9C\xA8\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C\xE5\xBB\xBA\xE6\xA8\xA1\xE4\xB8\xAD\xE3\x80\x82"));

    // 5) Turkish OCR missing diacritic gets corrected to exact Turkish word
    EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("cozumleme", missing,
                                               "\xC3\xA7\xC3\xB6z\xC3\xBCmleme",
                                               "Bu algoritma \xC3\xA7\xC3\xB6z\xC3\xBCmleme yapar."));

    // 6) Non-CJK target JSON parsing (English -> Turkish) with fallback highlight matching
    OcrHit enHit;
    enHit.found = true;
    enHit.word = "resilient";
    enHit.sentence = "She remained resilient despite the setback.";
    AiExplainResult trRes;
    EXPECT_TRUE(parseAiExplainJson(
        R"({"word":"resilient","sentence":"She remained resilient despite the setback.","translation":"Aksiliğe rağmen dirençli kaldı.","highlight_in_translation":"","context_meaning":"dirençli; zorluklara karşı dayanıklı"})",
        enHit, trRes));
    EXPECT_TRUE(trRes.ok);
    EXPECT_EQ(trRes.translation.highlights.size(), static_cast<size_t>(1));
    EXPECT_EQ(trRes.translation.text.substr(trRes.translation.highlights[0].start, trRes.translation.highlights[0].length),
              std::string("diren\xC3\xA7li"));
}

static void testContextualUiAndNonSentenceHandling() {
    // 1) Sentence vs standalone UI / button / menu-bar detection
    EXPECT_TRUE(!textLooksLikeSentenceContext("Play", "Play"));
    EXPECT_TRUE(!textLooksLikeSentenceContext("Play.", "Play"));
    EXPECT_TRUE(!textLooksLikeSentenceContext("New Game", "Game"));
    EXPECT_TRUE(!textLooksLikeSentenceContext("Load Game", "Load"));
    EXPECT_TRUE(!textLooksLikeSentenceContext("Adobe Acrobat", "Acrobat"));
    EXPECT_TRUE(!textLooksLikeSentenceContext("Pull requests", "Pull"));
    EXPECT_TRUE(!textLooksLikeSentenceContext("Add to Queue", "Queue"));
    EXPECT_TRUE(!textLooksLikeSentenceContext("File Edit View Selection Go Run Terminal Help", "Run"));
    EXPECT_TRUE(!textLooksLikeSentenceContext("Continue Play Load Game Settings Quit", "Play"));
    EXPECT_TRUE(!textLooksLikeSentenceContext("\xE5\xBC\x80\xE5\xA7\x8B\xE6\xB8\xB8\xE6\x88\x8F", "\xE5\xBC\x80\xE5\xA7\x8B")); // 开始游戏

    EXPECT_TRUE(textLooksLikeSentenceContext("The ephemeral beauty fades.", "ephemeral"));
    EXPECT_TRUE(textLooksLikeSentenceContext("Press F to interact with the merchant.", "interact"));
    EXPECT_TRUE(textLooksLikeSentenceContext("Save changes?", "Save"));
    EXPECT_TRUE(textLooksLikeSentenceContext("that representations work.", "representations"));
    EXPECT_TRUE(textLooksLikeSentenceContext("\xE6\xBA\x90\xE7\x9A\x84Protenix\xE4\xB9\x8B\xE4\xB8\x8A\xE3\x80\x82", "Protenix")); // 源的Protenix之上。
    EXPECT_TRUE(textLooksLikeSentenceContext("result = dictMgr_.compute_gradient(loss_tensor);", "gradient"));
    EXPECT_TRUE(textLooksLikeSentenceContext("L(\xCE\xB8) = \xCE\xA3_i \xCE\xB1_i log p(y_i|x_i) defines the regularized objective.", "regularized"));
    EXPECT_TRUE(textLooksLikeSentenceContext("\xD8\xA7\xD9\x84\xD8\xB0\xD9\x83\xD8\xA7\xD8\xA1 \xD8\xA7\xD9\x84\xD8\xA7\xD8\xB5\xD8\xB7\xD9\x86\xD8\xA7\xD8\xB9\xD9\x8A \xD9\x8A\xD8\xBA\xD9\x8A\xD8\xB1 \xD8\xA7\xD9\x84\xD8\xB9\xD8\xA7\xD9\x84\xD9\x85.", "\xD8\xA7\xD9\x84\xD8\xB0\xD9\x83\xD8\xA7\xD8\xA1"));
    EXPECT_TRUE(textLooksLikeSentenceContext("PRESS F TO INTERACT", "INTERACT"));

    // 2) Vertically stacked game menu buttons must NOT be glued into a fake sentence,
    //    and sibling buttons must populate `nearbyUiTexts` as rich context clues!
    {
        std::vector<OcrLineBox> menuLines;
        menuLines.push_back({ "ELDEN RING", { { "ELDEN", { 120, 80, 220, 120 } }, { "RING", { 232, 80, 310, 120 } } }, { 120, 80, 310, 120 } });
        menuLines.push_back({ "Continue",   { { "Continue", { 140, 180, 230, 204 } } }, { 140, 180, 230, 204 } });
        menuLines.push_back({ "Play",       { { "Play", { 140, 224, 195, 248 } } }, { 140, 224, 195, 248 } });
        menuLines.push_back({ "Load Game",  { { "Load", { 140, 268, 192, 292 } }, { "Game", { 200, 268, 258, 292 } } }, { 140, 268, 258, 292 } });
        menuLines.push_back({ "Settings",   { { "Settings", { 140, 312, 224, 336 } } }, { 140, 312, 224, 336 } });
        menuLines.push_back({ "Quit",       { { "Quit", { 140, 356, 188, 380 } } }, { 140, 356, 188, 380 } });

        OcrHit menuHit = extractHoveredWordAndSentence(menuLines, 165, 236, 96);
        EXPECT_TRUE(menuHit.found);
        EXPECT_EQ(menuHit.word, std::string("Play"));
        EXPECT_TRUE(!menuHit.hasSentenceContext);
        EXPECT_EQ(menuHit.sentence, std::string("Play"));
        EXPECT_TRUE(menuHit.nearbyUiTexts.size() >= 3);
        bool sawContinue = false, sawSettings = false;
        for (const auto& s : menuHit.nearbyUiTexts) {
            if (s.find("Continue") != std::string::npos) sawContinue = true;
            if (s.find("Settings") != std::string::npos) sawSettings = true;
        }
        EXPECT_TRUE(sawContinue && sawSettings);
    }

    // 3) Screen context formatting for Desktop, Fullscreen Game, and Music App
    {
        ScreenContext desk;
        desk.surfaceKind = "desktop";
        desk.windowTitle = "Windows Desktop";
        desk.processName = "explorer.exe";
        std::string df = formatScreenContextForPrompt(&desk, { "Adobe Acrobat", "Recycle Bin" });
        EXPECT_TRUE(df.find("Windows Desktop") != std::string::npos);
        EXPECT_TRUE(df.find("Adobe Acrobat") != std::string::npos);

        ScreenContext game;
        game.surfaceKind = "fullscreen";
        game.windowTitle = "Elden Ring";
        game.processName = "eldenring.exe";
        std::string gf = formatScreenContextForPrompt(&game, { "Continue", "Load Game", "Settings" });
        EXPECT_TRUE(gf.find("Fullscreen app") != std::string::npos);
        EXPECT_TRUE(gf.find("Elden Ring") != std::string::npos);
        EXPECT_TRUE(gf.find("eldenring.exe") != std::string::npos);
        EXPECT_TRUE(gf.find("Load Game") != std::string::npos);
    }

    // 4) parseAiExplainJson cleanly omits sentence & translation components when not in a sentence
    {
        OcrHit uiHit;
        uiHit.found = true;
        uiHit.word = "Play";
        uiHit.sentence = "Play";
        uiHit.hasSentenceContext = false;

        // (a) Explicit in_sentence=false (game menu)
        AiExplainResult gameRes;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"Play","in_sentence":false,"sentence":"","translation":"","highlight_in_translation":"","context_meaning":"开始游戏（游戏主菜单中的启动按钮）"})",
            uiHit, gameRes));
        EXPECT_TRUE(gameRes.ok);
        EXPECT_EQ(gameRes.word, std::string("Play"));
        EXPECT_TRUE(!gameRes.hasSentence());
        EXPECT_TRUE(gameRes.sentence.text.empty());
        EXPECT_TRUE(gameRes.translation.text.empty());
        EXPECT_TRUE(gameRes.contextMeaning.find("\xE5\xBC\x80\xE5\xA7\x8B\xE6\xB8\xB8\xE6\x88\x8F") != std::string::npos);

        // (b) Explicit in_sentence=false even if model leaked text into sentence/translation
        AiExplainResult leakRes;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"Play","in_sentence":false,"sentence":"Play","translation":"[[播放]]","context_meaning":"播放（音乐播放器中的播放控制按钮）"})",
            uiHit, leakRes));
        EXPECT_TRUE(leakRes.ok && !leakRes.hasSentence());
        EXPECT_TRUE(leakRes.contextMeaning.find("\xE6\x92\xAD\xE6\x94\xBE") != std::string::npos);

        // (c) Safety promotion: in_sentence=false with empty context_meaning promotes translation to contextMeaning
        AiExplainResult promoRes;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"Play","in_sentence":false,"sentence":"","translation":"[[播放]]","context_meaning":""})",
            uiHit, promoRes));
        EXPECT_TRUE(promoRes.ok && !promoRes.hasSentence());
        EXPECT_EQ(promoRes.contextMeaning, std::string("\xE6\x92\xAD\xE6\x94\xBE"));

        // (d) Guardrail when model forgot in_sentence=false and echoed a single word or 2-word button as "sentence"
        AiExplainResult echoRes;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"Play","in_sentence":true,"sentence":"Play","translation":"[[开始游戏]]","context_meaning":"开始游戏（游戏主菜单按钮）"})",
            uiHit, echoRes));
        EXPECT_TRUE(echoRes.ok && !echoRes.hasSentence());

        OcrHit loadHit;
        loadHit.found = true;
        loadHit.word = "Load";
        loadHit.sentence = "Load Game";
        loadHit.hasSentenceContext = false;
        AiExplainResult btnRes;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"Load","in_sentence":true,"sentence":"Load Game","translation":"[[加载]]游戏","context_meaning":"加载游戏存档"})",
            loadHit, btnRes));
        EXPECT_TRUE(btnRes.ok && !btnRes.hasSentence());

        // (e) Real sentence with in_sentence=true preserves full sentence & highlighted translation
        OcrHit proseHit;
        proseHit.found = true;
        proseHit.word = "Play";
        proseHit.sentence = "Press Play to start a new campaign.";
        proseHit.hasSentenceContext = true;
        AiExplainResult sentRes;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"Play","in_sentence":true,"sentence":"Press Play to start a new campaign.","translation":"按下[[开始游戏]]以开启新战役。","highlight_in_translation":"开始游戏","context_meaning":"开始游戏（此处指启动新战役的按钮）"})",
            proseHit, sentRes));
        EXPECT_TRUE(sentRes.ok && sentRes.hasSentence());
        EXPECT_EQ(sentRes.sentence.text, std::string("Press Play to start a new campaign."));
        EXPECT_EQ(sentRes.translation.highlights.size(), static_cast<size_t>(1));
    }
}

static void testHighlightReconciliationGeneralFix() {
    auto extractHl = [](const HighlightedText& ht) -> std::string {
        if (ht.highlights.empty()) return {};
        const auto& sp = ht.highlights[0];
        return ht.text.substr(sp.start, sp.length);
    };

    // 1) Exact regression from real-world bug report: cross-lingual word-order inversion caused LLM
    //    to highlight adjacent "选择性" ("selective") instead of "任务 - 结果" ("task-outcome")!
    {
        OcrHit hit;
        hit.found = true;
        hit.word = "task-outcome";
        hit.sentence = "Surprisingly, among synapses with the poorest population coupling, a second population of coactive synapses was discovered that was also associated with tuft spikes and functionally selective for task-outcome.";
        hit.hasSentenceContext = true;

        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"task-outcome","sentence":"Surprisingly, among synapses with the poorest population coupling, a second population of coactive synapses was discovered that was also associated with tuft spikes and functionally selective for task-outcome.","translation":"令人惊讶的是，在具有最差群体耦合度的突触中，发现了一个第二组协同突触，该突触也与树突棘相关，并且在功能上具有任务 - 结果的[[选择性]]。","highlight_in_translation":"选择性","context_meaning":"任务 - 结果（此处指与特定任务执行相关的神经活动结果）"})",
            hit, res));
        EXPECT_TRUE(res.ok && res.hasSentence());
        EXPECT_EQ(extractHl(res.sentence), std::string("task-outcome"));
        EXPECT_EQ(res.translation.highlights.size(), static_cast<size_t>(1));
        EXPECT_EQ(extractHl(res.translation), std::string("\xE4\xBB\xBB\xE5\x8A\xA1 - \xE7\xBB\x93\xE6\x9E\x9C")); // 任务 - 结果
    }

    // 2) Flexible spacing/hyphen matching: context_meaning says "任务结果" (no hyphen/spaces) while
    //    translation writes "任务 - 结果" and wrongly highlights "[[选择性]]" -> still repairs to "任务 - 结果"!
    {
        OcrHit hit;
        hit.found = true;
        hit.word = "task-outcome";
        hit.sentence = "Synapses were functionally selective for task-outcome.";
        hit.hasSentenceContext = true;

        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"task-outcome","context_meaning":"任务结果（与任务执行相关的结果）","in_sentence":true,"sentence":"Synapses were functionally selective for [[task-outcome]].","translation":"突触在功能上具有任务 - 结果的[[选择性]]。","highlight_in_translation":"选择性"})",
            hit, res));
        EXPECT_EQ(extractHl(res.translation), std::string("\xE4\xBB\xBB\xE5\x8A\xA1 - \xE7\xBB\x93\xE6\x9E\x9C"));
    }

    // 3) CJK modifier stem repair: context_meaning says "转瞬即逝的" while translation writes "转瞬即逝" (no 的)
    //    and wrongly highlights neighboring "[[消逝]]" -> repairs cleanly to "转瞬即逝"!
    {
        OcrHit hit;
        hit.found = true;
        hit.word = "ephemeral";
        hit.sentence = "The ephemeral beauty fades within days.";
        hit.hasSentenceContext = true;

        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"ephemeral","context_meaning":"转瞬即逝的（形容极其短暂）","in_sentence":true,"sentence":"The [[ephemeral]] beauty fades within days.","translation":"这份美转瞬即逝，在几天内便会[[消逝]]。","highlight_in_translation":"消逝"})",
            hit, res));
        EXPECT_EQ(extractHl(res.translation), std::string("\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D")); // 转瞬即逝

        AiExplainResult resWithDe;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"ephemeral","context_meaning":"转瞬即逝的（形容极其短暂）","in_sentence":true,"sentence":"The [[ephemeral]] beauty fades within days.","translation":"转瞬即逝的美在几天内便会[[消逝]]。","highlight_in_translation":"消逝"})",
            hit, resWithDe));
        EXPECT_EQ(extractHl(resWithDe.translation), std::string("\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D\xE7\x9A\x84")); // 转瞬即逝的
    }

    // 4) Bloated over-highlight tightening: "[[具有任务 - 结果的选择性]]" -> tightens to "任务 - 结果"
    {
        OcrHit hit;
        hit.found = true;
        hit.word = "task-outcome";
        hit.sentence = "Synapses were functionally selective for task-outcome.";
        hit.hasSentenceContext = true;

        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"task-outcome","context_meaning":"任务 - 结果（此处指神经活动结果）","in_sentence":true,"sentence":"Synapses were functionally selective for [[task-outcome]].","translation":"突触在功能上[[具有任务 - 结果的选择性]]。","highlight_in_translation":"具有任务 - 结果的选择性"})",
            hit, res));
        EXPECT_EQ(extractHl(res.translation), std::string("\xE4\xBB\xBB\xE5\x8A\xA1 - \xE7\xBB\x93\xE6\x9E\x9C"));
    }

    // 5) Split multi-marker repair: "[[任务]] - [[结果]]" -> consolidated cleanly into "任务 - 结果"
    {
        OcrHit hit;
        hit.found = true;
        hit.word = "task-outcome";
        hit.sentence = "Synapses were functionally selective for task-outcome.";
        hit.hasSentenceContext = true;

        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"task-outcome","context_meaning":"任务结果","in_sentence":true,"sentence":"Synapses were functionally selective for [[task-outcome]].","translation":"突触在功能上具有[[任务]] - [[结果]]的选择性。","highlight_in_translation":"任务 - 结果"})",
            hit, res));
        EXPECT_EQ(res.translation.highlights.size(), static_cast<size_t>(1));
        EXPECT_EQ(extractHl(res.translation), std::string("\xE4\xBB\xBB\xE5\x8A\xA1 - \xE7\xBB\x93\xE6\x9E\x9C"));
    }

    // 6) Zero false positives on valid contextual synonyms not verbatim in context_meaning (e.g. "遍布" for "ubiquitous")
    {
        OcrHit hit;
        hit.found = true;
        hit.word = "ubiquitous";
        hit.sentence = "High-speed fiber networks have become ubiquitous across major cities.";
        hit.hasSentenceContext = true;

        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"ubiquitous","context_meaning":"无所不在的；普遍存在的（此处指高速光纤网络已广泛覆盖各大城市）","in_sentence":true,"sentence":"High-speed fiber networks have become [[ubiquitous]] across major cities.","translation":"高速光纤网络已[[遍布]]各大城市。","highlight_in_translation":"遍布"})",
            hit, res));
        EXPECT_EQ(extractHl(res.translation), std::string("\xE9\x81\x8D\xE5\xB8\x83")); // 遍布
    }

    // 7) Disagreement between inline [[...]] and highlight_in_translation: prefers the one matching context_meaning
    {
        OcrHit hit;
        hit.found = true;
        hit.word = "resilient";
        hit.sentence = "She remained resilient despite the setback.";
        hit.hasSentenceContext = true;

        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"resilient","context_meaning":"dirençli; zorluklara karşı dayanıklı","in_sentence":true,"sentence":"She remained [[resilient]] despite the setback.","translation":"Aksiliğe rağmen dirençli [[kaldı]].","highlight_in_translation":"dirençli"})",
            hit, res));
        EXPECT_EQ(extractHl(res.translation), std::string("diren\xC3\xA7li"));
    }

    // 8) Misaligned inline [[...]] in source sentence itself is repaired to match `word`,
    //    AND repeated words honor cursor relative position (2nd occurrence of "population")!
    {
        std::string s = "Among synapses with the poorest population coupling, a second population was discovered.";
        size_t secondPos = s.rfind("population");
        OcrHit hit;
        hit.found = true;
        hit.word = "population";
        hit.sentence = s;
        hit.wordOffsetInSentence = secondPos;
        hit.wordLenInSentence = 10;
        hit.hasSentenceContext = true;

        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainJson(
            R"({"word":"population","context_meaning":"群体；种群","in_sentence":true,"sentence":"Among synapses with the poorest population coupling, a second population was discovered.","translation":"在群体耦合度最差的突触中，发现了第二组[[群体]]。","highlight_in_translation":"群体"})",
            hit, res));
        EXPECT_EQ(res.sentence.highlights.size(), static_cast<size_t>(1));
        EXPECT_EQ(res.sentence.highlights[0].start, secondPos);
    }
}

static void testLayoutEngineInvariants() {
    auto nearEq = [](float a, float b) { return std::fabs(a - b) < 0.01f; };

    // 1) VStack: zero leading gap, exact inter-item gap, zero trailing gap
    ui::VStack vs(20.0f, 100.0f, 400.0f, 12.0f);
    RectF r1 = vs.take(30.0f);
    RectF r2 = vs.take(40.0f);
    RectF r3 = vs.take(20.0f, 16.0f);
    EXPECT_TRUE(nearEq(r1.top, 100.0f) && nearEq(r1.bottom, 130.0f));
    EXPECT_TRUE(nearEq(r2.top, 142.0f) && nearEq(r2.bottom, 182.0f));
    EXPECT_TRUE(nearEq(r3.top, 198.0f) && nearEq(r3.bottom, 218.0f));
    EXPECT_TRUE(nearEq(vs.bottom(), 218.0f));

    // 2) HStack: left + right + exact remaining middle
    ui::HStack hs({ 10.0f, 50.0f, 510.0f, 90.0f }, 10.0f);
    RectF left = hs.takeLeft(100.0f, 30.0f, ui::VAlign::Center);
    RectF right = hs.takeRight(80.0f, 30.0f, ui::VAlign::Center);
    RectF mid = hs.takeRemaining();
    EXPECT_TRUE(nearEq(left.left, 10.0f) && nearEq(left.right, 110.0f) && nearEq(left.top, 55.0f));
    EXPECT_TRUE(nearEq(right.left, 430.0f) && nearEq(right.right, 510.0f) && nearEq(right.top, 55.0f));
    EXPECT_TRUE(nearEq(mid.left, 120.0f) && nearEq(mid.right, 420.0f));

    // 3) splitColumns & Grid: exact outer edge lock even for prime widths (517px / 4 cols)
    RectF row{ 24.0f, 0.0f, 541.0f, 32.0f };
    auto cols = ui::splitColumns(row, 4, 10.0f);
    EXPECT_EQ(cols.size(), static_cast<size_t>(4));
    EXPECT_TRUE(nearEq(cols.front().left, row.left));
    EXPECT_TRUE(nearEq(cols.back().right, row.right));
    for (size_t i = 1; i < cols.size(); ++i) {
        EXPECT_TRUE(nearEq(cols[i].left - cols[i - 1].right, 10.0f));
    }

    ui::Grid grid(24.0f, 10.0f, 517.0f, 4, 32.0f, 8.0f, 8.0f);
    EXPECT_TRUE(nearEq(grid.cell(0).left, 24.0f));
    EXPECT_TRUE(nearEq(grid.cell(3).right, 24.0f + 517.0f));
    EXPECT_TRUE(nearEq(grid.totalHeight(12), 3.0f * 32.0f + 2.0f * 8.0f));

    // 4) CardBuilder: guaranteed symmetric padding on all 4 sides
    ui::VStack page(28.0f, 120.0f, 600.0f, 16.0f);
    ui::CardBuilder card(page, 20.0f, 18.0f, 12.0f);
    RectF hdr = card.addSectionHeader(16.0f);
    RectF bodyRow = card.body().take(48.0f);
    RectF cardR = card.finish();
    EXPECT_TRUE(nearEq(hdr.top - cardR.top, 18.0f));
    EXPECT_TRUE(nearEq(cardR.bottom - bodyRow.bottom, 18.0f));
    EXPECT_TRUE(nearEq(bodyRow.left - cardR.left, 20.0f));
    EXPECT_TRUE(nearEq(cardR.right - bodyRow.right, 20.0f));

    // 5) TwoLineSlot & SegmentedLayout: exact optical vertical & concentric symmetry
    RectF box{ 0.0f, 10.0f, 300.0f, 74.0f };
    ui::TwoLineSlot tl = ui::layoutTwoLines(box, 20.0f, 16.0f, 4.0f);
    EXPECT_TRUE(nearEq(tl.line1.top - box.top, box.bottom - tl.line2.bottom));

    RectF segTrack{ 40.0f, 100.0f, 340.0f, 134.0f };
    ui::SegmentedLayout seg = ui::layoutSegmented(segTrack, 3, 3.0f, 2.0f);
    EXPECT_EQ(seg.items.size(), static_cast<size_t>(3));
    EXPECT_TRUE(nearEq(seg.items.front().left - segTrack.left, 3.0f));
    EXPECT_TRUE(nearEq(segTrack.right - seg.items.back().right, 3.0f));
    EXPECT_TRUE(nearEq(seg.items.front().top - segTrack.top, 3.0f));
    EXPECT_TRUE(nearEq(segTrack.bottom - seg.items.front().bottom, 3.0f));
}

static void testWordHighlightCoreAndContentLoss() {
    // 1) Fade-in pacing within user's holdMs (both prefetch hold-wait & non-prefetch modes)
    {
        // Default 200ms hold, OCR completes at 45ms -> fades smoothly over remaining 155ms!
        float d1 = computeHighlightFadeInMs(200, 45.0f, true);
        EXPECT_TRUE(std::fabs(d1 - 155.0f) < 0.5f);

        // User-configured 500ms hold, OCR completes at 55ms -> fades smoothly over remaining 445ms!
        float d2 = computeHighlightFadeInMs(500, 55.0f, true);
        EXPECT_TRUE(std::fabs(d2 - 445.0f) < 0.5f);

        // Late OCR arrival near/after holdMs -> smooth floor (never snaps to 0ms!)
        float d3 = computeHighlightFadeInMs(200, 215.0f, true);
        EXPECT_TRUE(d3 >= 90.0f && d3 <= 100.0f);

        // Very short holdMs = 70ms -> clamped cleanly to holdMs
        float d4 = computeHighlightFadeInMs(70, 50.0f, true);
        EXPECT_TRUE(d4 >= 65.0f && d4 <= 75.0f);

        // Non-prefetch trigger -> crisp smooth fade synced to holdMs within [110..260]
        EXPECT_TRUE(std::fabs(computeHighlightFadeInMs(200, 0.0f, false) - 200.0f) < 0.5f);
        EXPECT_TRUE(std::fabs(computeHighlightFadeInMs(80,  0.0f, false) - 110.0f) < 0.5f);
        EXPECT_TRUE(std::fabs(computeHighlightFadeInMs(600, 0.0f, false) - 260.0f) < 0.5f);
    }

    // 2) Natural stroke geometry: determinism, proportions, high-DPI, monitor edge clamping
    {
        RectI mon{ 0, 0, 2560, 1440 };
        RectI word{ 420, 310, 530, 334 };
        NaturalStrokeSpec s1 = buildNaturalStrokeSpec(word, mon, 96);
        NaturalStrokeSpec s2 = buildNaturalStrokeSpec(word, mon, 96);
        EXPECT_TRUE(s1.valid && s2.valid);
        EXPECT_EQ(s1.surfaceWidthPx, s2.surfaceWidthPx);
        EXPECT_EQ(s1.surfaceHeightPx, s2.surfaceHeightPx);
        EXPECT_TRUE(std::fabs(s1.topCtrl1.y - s2.topCtrl1.y) < 1e-5f);
        // Surface generously wraps word without clipping the natural stroke or underline
        EXPECT_TRUE(s1.surfaceLeftPx < word.left);
        EXPECT_TRUE(s1.surfaceTopPx < word.top);
        EXPECT_TRUE(s1.surfaceLeftPx + s1.surfaceWidthPx > word.right);
        EXPECT_TRUE(s1.surfaceTopPx + s1.surfaceHeightPx > word.bottom);
        // Chisel slant: top edge shifted right relative to bottom edge
        EXPECT_TRUE(s1.topStart.x > s1.botStart.x);
        EXPECT_TRUE(s1.topEnd.x > s1.botEnd.x);
        EXPECT_TRUE(s1.inkRightDip > s1.inkLeftDip);

        // High DPI (150%): pixel surface scales properly while staying valid
        NaturalStrokeSpec hi = buildNaturalStrokeSpec({ 600, 400, 765, 436 }, mon, 144);
        EXPECT_TRUE(hi.valid);
        EXPECT_TRUE(std::fabs(hi.dpiScale - 1.5f) < 0.01f);
        EXPECT_TRUE(hi.surfaceWidthPx > hi.wordLocalDip.width());

        // Word touching top-left corner of monitor -> clamps safely inside monitor bounds
        NaturalStrokeSpec edge = buildNaturalStrokeSpec({ 0, 0, 60, 20 }, mon, 96);
        EXPECT_TRUE(edge.valid);
        EXPECT_EQ(edge.surfaceLeftPx, 0);
        EXPECT_EQ(edge.surfaceTopPx, 0);
    }

    // Helper to synthesize realistic BGRA test images with crisp bitmap text-like glyph bars
    auto makeSyntheticWordImg = [](int w, int h,
                                   uint8_t bgR, uint8_t bgG, uint8_t bgB,
                                   uint8_t fgR, uint8_t fgG, uint8_t fgB,
                                   const std::vector<RectI>& strokes,
                                   int bgGradientDelta = 0) -> CapturedImage {
        CapturedImage img;
        img.width = w;
        img.height = h;
        img.screenX = 100;
        img.screenY = 100;
        img.dpi = 96;
        img.bgra.resize(static_cast<size_t>(w) * h * 4);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                int delta = (bgGradientDelta * x) / std::max(1, w);
                auto clampU8 = [](int v) -> uint8_t { return static_cast<uint8_t>(std::max(0, std::min(255, v))); };
                size_t idx = (static_cast<size_t>(y) * w + x) * 4;
                img.bgra[idx + 0] = clampU8(bgB + delta);
                img.bgra[idx + 1] = clampU8(bgG + delta);
                img.bgra[idx + 2] = clampU8(bgR + delta);
                img.bgra[idx + 3] = 255;
            }
        }
        for (const auto& s : strokes) {
            for (int y = std::max(0, s.top); y < std::min(h, s.bottom); ++y) {
                for (int x = std::max(0, s.left); x < std::min(w, s.right); ++x) {
                    size_t idx = (static_cast<size_t>(y) * w + x) * 4;
                    img.bgra[idx + 0] = fgB;
                    img.bgra[idx + 1] = fgG;
                    img.bgra[idx + 2] = fgR;
                    img.bgra[idx + 3] = 255;
                }
            }
        }
        return img;
    };

    // Word A glyph pattern inside image coords [20..120, 20..44] (screen coords [120..220, 120..144])
    const RectI wordScreen{ 120, 120, 220, 144 };
    const std::vector<RectI> wordAStrokes = {
        { 24, 24, 28, 40 }, { 28, 36, 36, 40 }, { 36, 24, 40, 40 }, // U
        { 46, 22, 50, 40 }, { 50, 28, 58, 32 }, { 50, 36, 58, 40 }, { 58, 28, 62, 40 }, // b
        { 68, 22, 72, 25 }, { 68, 28, 72, 40 }, // i
        { 78, 28, 82, 40 }, { 82, 28, 92, 31 }, { 92, 28, 96, 43 }, // q
        { 102, 24, 106, 40 }, { 106, 36, 114, 40 }, { 114, 24, 118, 40 } // u
    };

    // Word B: completely different glyph layout at the EXACT same bounding box
    const std::vector<RectI> wordBStrokes = {
        { 22, 26, 38, 29 }, { 22, 32, 34, 35 }, { 22, 38, 38, 41 }, // E
        { 44, 26, 48, 41 }, { 48, 26, 60, 29 }, { 56, 29, 60, 41 }, // n
        { 66, 24, 82, 27 }, { 72, 27, 76, 41 },                     // T
        { 88, 26, 102, 29 }, { 95, 29, 99, 41 }, { 88, 38, 102, 41 }, // Z-like
        { 108, 22, 112, 41 }
    };

    // 3) Backdrop luminance & blue-surface hue adaptation
    {
        CapturedImage lightPaper = makeSyntheticWordImg(160, 70, 248, 250, 253, 18, 24, 36, wordAStrokes);
        WordBackdropStyle stL = analyzeWordBackdrop(lightPaper, wordScreen);
        EXPECT_TRUE(!stL.isDarkBackdrop);
        EXPECT_TRUE(!stL.isBlueTintedBackdrop);
        EXPECT_TRUE(stL.luminance > 0.90f);

        CapturedImage darkGame = makeSyntheticWordImg(160, 70, 18, 22, 30, 240, 244, 250, wordAStrokes);
        WordBackdropStyle stD = analyzeWordBackdrop(darkGame, wordScreen);
        EXPECT_TRUE(stD.isDarkBackdrop);
        EXPECT_TRUE(!stD.isBlueTintedBackdrop);
        EXPECT_TRUE(stD.luminance < 0.20f);

        CapturedImage blueBtn = makeSyntheticWordImg(160, 70, 26, 95, 226, 255, 255, 255, wordAStrokes);
        WordBackdropStyle stB = analyzeWordBackdrop(blueBtn, wordScreen);
        EXPECT_TRUE(stB.isBlueTintedBackdrop);
    }

    // 4) General & smart content-loss verification across all real-world scenarios!
    {
        CapturedImage refImg = makeSyntheticWordImg(160, 70, 20, 24, 34, 242, 245, 252, wordAStrokes);
        WordContentSignature refSig = extractWordContentSignature(refImg, wordScreen);
        EXPECT_TRUE(refSig.valid);
        EXPECT_TRUE(refSig.stdLum > 25.0f);
        EXPECT_TRUE(refSig.inkPolarity > 0.5f);

        // (a) Identical content -> Intact
        WordContentMatchResult mSame = evaluateWordContentMatch(refSig, extractWordContentSignature(refImg, wordScreen));
        EXPECT_EQ(mSame.verdict, ContentMatchVerdict::Intact);
        EXPECT_TRUE(mSame.zncc > 0.99f);

        // (b) Subtle window focus dimming / brightness shift (same word) -> Intact
        CapturedImage dimImg = makeSyntheticWordImg(160, 70, 38, 42, 52, 205, 208, 214, wordAStrokes);
        WordContentMatchResult mDim = evaluateWordContentMatch(refSig, extractWordContentSignature(dimImg, wordScreen));
        EXPECT_EQ(mDim.verdict, ContentMatchVerdict::Intact);
        EXPECT_TRUE(mDim.zncc > 0.95f);

        // (c) Moving / brightening 3D game background behind static white subtitle -> Intact!
        CapturedImage movingBgImg = makeSyntheticWordImg(160, 70, 50, 78, 92, 245, 248, 252, wordAStrokes, 45);
        WordContentMatchResult mGameBg = evaluateWordContentMatch(refSig, extractWordContentSignature(movingBgImg, wordScreen));
        EXPECT_EQ(mGameBg.verdict, ContentMatchVerdict::Intact);

        // (d) Scrolled vertically by 7px (half-line scroll) -> Lost!
        std::vector<RectI> scrolled7 = wordAStrokes;
        for (auto& s : scrolled7) { s.top -= 7; s.bottom -= 7; }
        CapturedImage scroll7Img = makeSyntheticWordImg(160, 70, 20, 24, 34, 242, 245, 252, scrolled7);
        WordContentMatchResult mScroll7 = evaluateWordContentMatch(refSig, extractWordContentSignature(scroll7Img, wordScreen));
        EXPECT_TRUE(mScroll7.verdict != ContentMatchVerdict::Intact);

        // (e) Scrolled vertically by 22px (word moved out of box) -> Lost immediately!
        std::vector<RectI> scrolled22 = wordAStrokes;
        for (auto& s : scrolled22) { s.top -= 22; s.bottom -= 22; }
        CapturedImage scroll22Img = makeSyntheticWordImg(160, 70, 20, 24, 34, 242, 245, 252, scrolled22);
        WordContentMatchResult mScroll22 = evaluateWordContentMatch(refSig, extractWordContentSignature(scroll22Img, wordScreen));
        EXPECT_EQ(mScroll22.verdict, ContentMatchVerdict::Lost);

        // (f) Word replaced by a different word at exact same position & font -> Lost!
        CapturedImage replacedImg = makeSyntheticWordImg(160, 70, 20, 24, 34, 242, 245, 252, wordBStrokes);
        WordContentMatchResult mReplaced = evaluateWordContentMatch(refSig, extractWordContentSignature(replacedImg, wordScreen));
        EXPECT_TRUE(mReplaced.verdict != ContentMatchVerdict::Intact);

        // (g) Game subtitle vanished completely into dark scene -> Lost immediately!
        CapturedImage vanishedImg = makeSyntheticWordImg(160, 70, 22, 26, 36, 22, 26, 36, {});
        WordContentMatchResult mVanished = evaluateWordContentMatch(refSig, extractWordContentSignature(vanishedImg, wordScreen));
        EXPECT_EQ(mVanished.verdict, ContentMatchVerdict::Lost);
    }

    // 5) Config serialization round-trip for highlight_picked_word (defaults to true for legacy files)
    {
        wchar_t tmpDir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmpDir);
        std::wstring cfgPath = std::wstring(tmpDir) + L"hoverdict_hl_cfg_test.json";

        AppConfig defCfg;
        EXPECT_TRUE(defCfg.highlightPickedWord);

        defCfg.highlightPickedWord = false;
        EXPECT_TRUE(saveConfig(cfgPath, defCfg));
        AppConfig loadedFalse;
        EXPECT_TRUE(loadConfig(cfgPath, loadedFalse));
        EXPECT_TRUE(!loadedFalse.highlightPickedWord);

        defCfg.highlightPickedWord = true;
        EXPECT_TRUE(saveConfig(cfgPath, defCfg));
        AppConfig loadedTrue;
        EXPECT_TRUE(loadConfig(cfgPath, loadedTrue));
        EXPECT_TRUE(loadedTrue.highlightPickedWord);

        DeleteFileW(cfgPath.c_str());
    }
}

void testScientificIdentifiersAndSentencePreservation() {
    // 1) Biomedical / scientific / mixed-case identifiers must NEVER trigger mojibake rejection
    EXPECT_TRUE(!looksLikeMojibakeToken("iGluSnFR3"));
    EXPECT_TRUE(!looksLikeMojibakeToken("iGluSnR3"));
    EXPECT_TRUE(!looksLikeMojibakeToken("(pAAV9-hSyn-FLEX-"));
    EXPECT_TRUE(!looksLikeMojibakeToken("iGluSnFR3-v857-SGZ"));
    EXPECT_TRUE(!looksLikeMojibakeToken("pAAV1-Syn-Flex-NES-jRGECO1a-WPRE-SV40"));
    EXPECT_TRUE(!looksLikeMojibakeToken("jRGECO1a"));
    EXPECT_TRUE(!looksLikeMojibakeToken("GCaMP6s"));
    EXPECT_TRUE(!looksLikeMojibakeToken("jGCaMP8m"));
    EXPECT_TRUE(!looksLikeMojibakeToken("mCherry"));
    EXPECT_TRUE(!looksLikeMojibakeToken("eGFP"));
    EXPECT_TRUE(!looksLikeMojibakeToken("mRNA"));
    EXPECT_TRUE(!looksLikeMojibakeToken("cDNA"));
    EXPECT_TRUE(!looksLikeMojibakeToken("dCas9"));
    EXPECT_TRUE(!looksLikeMojibakeToken("iPhone16"));

    // True cross-script OCR hallucinations must STILL be rejected
    EXPECT_TRUE(looksLikeMojibakeToken("fN3A\xC3\x85-}\xC3\xA4Yyf+Z"));
    EXPECT_TRUE(looksLikeMojibakeToken("bE9LlCu"));
    EXPECT_TRUE(looksLikeMojibakeToken("eJ12Jl"));
    EXPECT_TRUE(looksLikeMojibakeToken("CIS-iJl"));
    EXPECT_TRUE(looksLikeMojibakeToken("rsor*QWi"));

    // 2) Full prose sentences containing scientific identifiers (or even one exotic ASCII code) stay non-garbled
    const std::string sent1 =
        "Cre-dependent adeno-associated viral vectors (pAAV9-hSyn-FLEX-iGluSnFR3-v857-SGZ 175182, "
        "pAAV1-Syn-Flex-NES-jRGECO1a-WPRE-SV40 100853; Addgene) were injected into ALM.";
    const std::string sent2 =
        "Two mice (n = 12 sessions) were only injected with iGluSnFR3 and were included in some analyses.";
    EXPECT_TRUE(!looksLikeGarbledOcrText(sent1));
    EXPECT_TRUE(!looksLikeGarbledOcrText(sent2));
    EXPECT_TRUE(!looksLikeGarbledOcrText(
        "Two mice (n = 12 sessions) were only injected with bE9LlCu and were included in some analyses."));
    EXPECT_TRUE(looksLikeGarbledOcrText("eJ12Jl Jl CIS-iJl"));

    // 3) Sub-token preservation for scientific identifiers with single-letter prefixes and version/isoform suffixes
    EXPECT_EQ(cleanLookupToken("iGluSnFR3"), std::string("iGluSnFR3"));
    EXPECT_EQ(cleanLookupToken("jRGECO1a"), std::string("jRGECO1a"));
    EXPECT_EQ(cleanLookupToken("GCaMP6s"), std::string("GCaMP6s"));
    EXPECT_EQ(cleanLookupToken("pAAV9"), std::string("pAAV9"));
    EXPECT_EQ(cleanLookupToken("mCherry"), std::string("mCherry"));
    EXPECT_EQ(cleanLookupToken("eGFP"), std::string("eGFP"));
    EXPECT_EQ(cleanLookupToken("mRNA"), std::string("mRNA"));
    EXPECT_EQ(cleanLookupToken("AlphaFold3"), std::string("AlphaFold3"));
    EXPECT_EQ(cleanLookupToken("analyses2"), std::string("analyses"));
    EXPECT_EQ(cleanLookupToken("UTF-8"), std::string("UTF"));

    // 4) Hover pickup on the exact neuroscience paper paragraph (including line-break hyphenated vector names)
    {
        auto smallDict = [](const std::string& w) {
            std::string lo = toLowerAscii(w);
            return lo == "viral" || lo == "vectors" || lo == "were" || lo == "injected" ||
                   lo == "into" || lo == "two" || lo == "mice" || lo == "sessions" ||
                   lo == "only" || lo == "with" || lo == "and" || lo == "included" ||
                   lo == "some" || lo == "analyses";
        };
        OcrLineBox l1;
        l1.screenRect = { 20, 20, 620, 44 };
        l1.words = {
            { "Cre-dependent",    { 20,  20, 145, 44 } },
            { "adeno-associated", { 155, 20, 300, 44 } },
            { "viral",            { 310, 20, 355, 44 } },
            { "vectors",          { 365, 20, 430, 44 } },
            { "(pAAV9-hSyn-FLEX-",{ 440, 20, 620, 44 } }
        };
        OcrLineBox l2;
        l2.screenRect = { 20, 50, 620, 74 };
        l2.words = {
            { "iGluSnFR3-v857-SGZ",          { 20,  50, 210, 74 } },
            { "175182,",                     { 220, 50, 290, 74 } },
            { "pAAV1-Syn-Flex-NES-jRGECO1a-",{ 300, 50, 620, 74 } }
        };
        OcrLineBox l3;
        l3.screenRect = { 20, 80, 620, 104 };
        l3.words = {
            { "WPRE-SV40", { 20,  80, 130, 104 } },
            { "100853;",   { 140, 80, 210, 104 } },
            { "Addgene)",  { 220, 80, 305, 104 } },
            { "were",      { 315, 80, 360, 104 } },
            { "injected",  { 370, 80, 440, 104 } },
            { "into",      { 450, 80, 488, 104 } },
            { "ALM.",      { 498, 80, 545, 104 } },
            { "Two",       { 555, 80, 595, 104 } },
            { "mice",      { 600, 80, 645, 104 } }
        };
        OcrLineBox l4;
        l4.screenRect = { 20, 110, 645, 134 };
        l4.words = {
            { "(n",        { 20,  110, 42,  134 } },
            { "=",         { 48,  110, 62,  134 } },
            { "12",        { 68,  110, 92,  134 } },
            { "sessions)", { 98,  110, 185, 134 } },
            { "were",      { 195, 110, 240, 134 } },
            { "only",      { 250, 110, 290, 134 } },
            { "injected",  { 300, 110, 370, 134 } },
            { "with",      { 380, 110, 420, 134 } },
            { "iGluSnFR3", { 430, 110, 520, 134 } },
            { "and",       { 530, 110, 565, 134 } },
            { "were",      { 575, 110, 615, 134 } },
            { "included",  { 620, 110, 695, 134 } }
        };
        OcrLineBox l5;
        l5.screenRect = { 20, 140, 200, 164 };
        l5.words = {
            { "in",        { 20,  140, 40,  164 } },
            { "some",      { 48,  140, 96,  164 } },
            { "analyses.", { 104, 140, 195, 164 } }
        };
        std::vector<OcrLineBox> para = { l1, l2, l3, l4, l5 };

        // Hovering "iGluSnFR3" on line 4 picks intact "iGluSnFR3" with full sentence context!
        OcrHit hGlu = extractHoveredWordAndSentence(para, 475, 122, 96, smallDict);
        EXPECT_TRUE(hGlu.found);
        EXPECT_EQ(hGlu.word, std::string("iGluSnFR3"));
        EXPECT_TRUE(hGlu.hasSentenceContext);
        EXPECT_EQ(hGlu.sentence, sent2);

        // Hovering "included" on line 4 keeps full sentence context!
        OcrHit hInc = extractHoveredWordAndSentence(para, 655, 122, 96, smallDict);
        EXPECT_TRUE(hInc.found);
        EXPECT_EQ(hInc.word, std::string("included"));
        EXPECT_TRUE(hInc.hasSentenceContext);
        EXPECT_EQ(hInc.sentence, sent2);

        // Hovering "iGluSnFR3" inside line-break hyphenated "(pAAV9-hSyn-FLEX-" + "iGluSnFR3-v857-SGZ"
        // preserves "iGluSnFR3" (does NOT steal to "pAAV9") and retains the hyphen in sentence text!
        OcrHit hVec = extractHoveredWordAndSentence(para, 65, 62, 96, smallDict);
        EXPECT_TRUE(hVec.found);
        EXPECT_EQ(hVec.word, std::string("iGluSnFR3"));
        EXPECT_TRUE(hVec.hasSentenceContext);
        EXPECT_TRUE(hVec.sentence.find("pAAV9-hSyn-FLEX-iGluSnFR3-v857-SGZ") != std::string::npos);

        // Hovering "jRGECO1a" inside multi-part hyphenated "pAAV1-Syn-Flex-NES-jRGECO1a-" picks "jRGECO1a"
        OcrHit hRgeco = extractHoveredWordAndSentence(para, 575, 62, 96, smallDict);
        EXPECT_TRUE(hRgeco.found);
        EXPECT_EQ(hRgeco.word, std::string("jRGECO1a"));

        // Standalone biomedical acronyms like "mRNA" / "eGFP" are not rejected as Arabic OCR hallucinations
        OcrLineBox bioHdr;
        bioHdr.screenRect = { 20, 20, 200, 44 };
        bioHdr.words = { { "mRNA", { 20, 20, 90, 44 } }, { "eGFP", { 110, 20, 180, 44 } } };
        EXPECT_EQ(extractHoveredWordAndSentence({ bioHdr }, 55, 32, 96, smallDict).word, std::string("mRNA"));
        EXPECT_EQ(extractHoveredWordAndSentence({ bioHdr }, 145, 32, 96, smallDict).word, std::string("eGFP"));
    }

    // 5) parseAiExplainJson must NEVER drop a valid LLM sentence & translation containing technical identifiers
    {
        OcrHit hint;
        hint.word = "iGluSnFR3";
        hint.sentence = sent2;
        hint.hasSentenceContext = true;
        std::string raw =
            R"({"word":"iGluSnFR3","context_meaning":"第三代谷氨酸荧光指示剂（一种基因编码的神经递质传感器）","in_sentence":true,)"
            R"("sentence":"Two mice (n = 12 sessions) were only injected with [[iGluSnFR3]] and were included in some analyses.",)"
            R"("translation":"有两只小鼠（n = 12次实验）仅注射了[[iGluSnFR3]]，并被纳入了部分分析中。",)"
            R"("highlight_in_translation":"iGluSnFR3"})";
        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainJson(raw, hint, res));
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(res.hasSentence());
        EXPECT_EQ(res.word, std::string("iGluSnFR3"));
        EXPECT_EQ(res.sentence.text, sent2);
        EXPECT_TRUE(!res.translation.text.empty());
        EXPECT_EQ(res.translation.highlights.size(), static_cast<size_t>(1));
        EXPECT_EQ(res.translation.text.substr(res.translation.highlights[0].start, res.translation.highlights[0].length),
                  std::string("iGluSnFR3"));
    }

    // Even if the LLM outputs an exotic ASCII code in a valid sentence, checkOcrGarbled=false preserves it
    {
        OcrHit hint;
        hint.word = "bE9LlCu";
        std::string raw =
            R"({"word":"bE9LlCu","context_meaning":"实验样本编码","in_sentence":true,)"
            R"("sentence":"Sample [[bE9LlCu]] passed validation.",)"
            R"("translation":"样本[[bE9LlCu]]通过了验证。",)"
            R"("highlight_in_translation":"bE9LlCu"})";
        AiExplainResult res;
        EXPECT_TRUE(parseAiExplainJson(raw, hint, res));
        EXPECT_TRUE(res.hasSentence());
        EXPECT_EQ(res.sentence.text, std::string("Sample bE9LlCu passed validation."));
        EXPECT_TRUE(!res.translation.text.empty());
    }
}

int main() {
    testJson();
    testLemmatizer();
    testSentenceExtraction();
    testMixedCjkOcrAndHoverPrecision();
    testHighlightAndLlmParsing();
    testPopupDynamicExpansionAndPrefetchDefaults();
    testStarDictAndMdxRoundTrip();
    testRealHdictIfPresent();
    testHotkeyMonitorReliability();
    testSpeakerControllerBehavior();
    testAsyncHttpInstantCancel();
    testModelCatalogAndManager();
    testExclusiveProvidersAndHardwareAccel();
    testTypographyInvariants();
    testLayoutEngineInvariants();
    testNonBlockingUiSourceInvariants();
    testNonBlockingRuntimeHelpers();
    testI18nAndDefaults();
    testMultilingualConfigRoundTrip();
    testStartupConfigAndRegistry();
    testDictDownloaderBuilders();
    testMultilingualCodeMathAndFallbackOcr();
    testMultilingualAiParsingAndHighlighting();
    testContextualUiAndNonSentenceHandling();
    testHighlightReconciliationGeneralFix();
    testWordHighlightCoreAndContentLoss();
    testScientificIdentifiersAndSentencePreservation();

    if (gFailures == 0) {
        std::cout << "ALL HOVERDICT CORE TESTS PASSED!\n";
        return 0;
    }
    std::cerr << gFailures << " test(s) FAILED.\n";
    return 1;
}
