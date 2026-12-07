#include "common/config.h"
#include "common/json_lite.h"
#include "common/types.h"
#include "common/utf8.h"
#include "ai/ai_client.h"
#include "ai/http_client.h"
#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "common/log.h"
#include "dict/dict_manager.h"
#include "dict/hdict_reader.h"
#include "dict/lemmatizer.h"
#include "dict/mdx_reader.h"
#include "dict/stardict_reader.h"
#include "input/hotkey_monitor.h"
#include "ocr/sentence_extractor.h"
#include "ui/popup_layout.h"
#include "ui/speaker_controller.h"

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

int main() {
    testJson();
    testLemmatizer();
    testSentenceExtraction();
    testHighlightAndLlmParsing();
    testPopupDynamicExpansionAndPrefetchDefaults();
    testStarDictAndMdxRoundTrip();
    testRealHdictIfPresent();
    testHotkeyMonitorReliability();
    testSpeakerControllerBehavior();
    testAsyncHttpInstantCancel();
    testModelCatalogAndManager();
    testExclusiveProvidersAndHardwareAccel();

    if (gFailures == 0) {
        std::cout << "ALL HOVERDICT CORE TESTS PASSED!\n";
        return 0;
    }
    std::cerr << gFailures << " test(s) FAILED.\n";
    return 1;
}
