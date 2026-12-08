#include "test_harness.h"

#include "common/utf8.h"
#include "ocr/sentence_extractor.h"

#include <string>
#include <vector>

using namespace hoverdict;

void testSentenceExtraction() {
    EXPECT_EQ(cleanLookupToken("\"ephemeral,\""), std::string("ephemeral"));
    EXPECT_EQ(cleanLookupToken("author's."), std::string("author"));
    EXPECT_EQ(cleanLookupToken("(well-known)"), std::string("well-known"));

    std::vector<OcrLineBox> lines;
    OcrLineBox l1;
    l1.screenRect = { 100, 200, 420, 220 };
    l1.words = {
        { "Dr.",   { 100, 200, 130, 220 } }, { "Smith", { 136, 200, 190, 220 } },
        { "noted", { 196, 200, 250, 220 } }, { "that",  { 256, 200, 298, 220 } },
        { "the",   { 304, 200, 340, 220 } }
    };
    lines.push_back(l1);

    OcrLineBox l2;
    l2.screenRect = { 100, 228, 430, 248 };
    l2.words = {
        { "ephemeral", { 100, 228, 210, 248 } }, { "glow",  { 216, 228, 260, 248 } },
        { "fades",     { 266, 228, 320, 248 } }, { "fast.", { 326, 228, 372, 248 } },
        { "Next",      { 380, 228, 430, 248 } }
    };
    lines.push_back(l2);

    OcrLineBox sidebar;
    sidebar.screenRect = { 650, 200, 880, 220 };
    sidebar.words = { { "SIDEBAR", { 650, 200, 740, 220 } }, { "NOTES", { 748, 200, 820, 220 } } };
    lines.push_back(sidebar);

    OcrHit hit = extractHoveredWordAndSentence(lines, 145, 238, 96);
    EXPECT_TRUE(hit.found);
    EXPECT_EQ(hit.word, std::string("ephemeral"));
    EXPECT_EQ(hit.sentence, std::string("Dr. Smith noted that the ephemeral glow fades fast."));
    EXPECT_TRUE(hit.sentence.find("SIDEBAR") == std::string::npos);
    EXPECT_TRUE(!hit.paragraphRect.empty());

    OcrLineBox hl1{ "", { { "suggesting", { 100, 300, 210, 320 } }, { "that", { 218, 300, 260, 320 } }, { "repre-", { 540, 300, 620, 320 } } }, { 100, 300, 620, 320 } };
    OcrLineBox hl2{ "", { { "sentations", { 100, 328, 200, 348 } }, { "change", { 208, 328, 280, 348 } }, { "in", { 288, 328, 310, 348 } }, { "compartment-", { 480, 328, 620, 348 } } }, { 100, 328, 620, 348 } };
    OcrLineBox hl3{ "", { { "specific", { 100, 356, 180, 376 } }, { "ways.", { 188, 356, 250, 376 } } }, { 100, 356, 360, 376 } };
    std::vector<OcrLineBox> hLines = { hl1, hl2, hl3 };

    auto fakeDict = [](const std::string& w) -> bool {
        std::string l = toLowerAscii(w);
        return l == "representations" || l == "representation" || l == "compartment" || l == "specific";
    };

    OcrHit hFirst = extractHoveredWordAndSentence(hLines, 575, 310, 96, fakeDict);
    EXPECT_TRUE(hFirst.found);
    EXPECT_EQ(hFirst.word, std::string("representations"));
    EXPECT_EQ(hFirst.sentence, std::string("suggesting that representations change in compartment-specific ways."));

    OcrHit hSecond = extractHoveredWordAndSentence(hLines, 140, 338, 96, fakeDict);
    EXPECT_TRUE(hSecond.found);
    EXPECT_EQ(hSecond.word, std::string("representations"));

    OcrHit hComp = extractHoveredWordAndSentence(hLines, 530, 338, 96, fakeDict);
    EXPECT_TRUE(hComp.found);
    EXPECT_EQ(hComp.word, std::string("compartment-specific"));

    std::vector<OcrLineBox> hSplit = {
        { "", { { "that", { 100, 400, 140, 420 } }, { "repre", { 150, 400, 200, 420 } }, { "-", { 202, 400, 210, 420 } } }, { 100, 400, 210, 420 } },
        { "", { { "sentations", { 100, 428, 200, 448 } }, { "work.", { 208, 428, 260, 448 } } }, { 100, 428, 260, 448 } }
    };
    OcrHit hSplitHit = extractHoveredWordAndSentence(hSplit, 175, 410, 96, fakeDict);
    EXPECT_TRUE(hSplitHit.found);
    EXPECT_EQ(hSplitHit.word, std::string("representations"));
    EXPECT_EQ(hSplitHit.sentence, std::string("that representations work."));
}

void testMixedCjkOcrAndHoverPrecision() {
    EXPECT_TRUE(looksLikeMojibakeToken("fN3A\xC3\x85-}\xC3\xA4Yyf+Z"));
    EXPECT_TRUE(looksLikeMojibakeToken("GPT\xC3\xA4" "5\xC3\xA4\xC3\xA6,G/z\xC3\x84\xC3\xA4LF70"));
    EXPECT_TRUE(looksLikeMojibakeToken("bE9LlCu"));
    EXPECT_TRUE(looksLikeMojibakeToken("rsor*QWi"));
    EXPECT_TRUE(looksLikeMojibakeToken("rf%\xC3\x9F\xC3\xBC\xC3\x9FMCPihik0"));

    EXPECT_EQ(cleanLookupToken("fN3A\xC3\x85-}\xC3\xA4Yyf+Z"), std::string(""));
    EXPECT_EQ(cleanLookupToken("GPT\xC3\xA4" "5\xC3\xA4\xC3\xA6,G/z\xC3\x84\xC3\xA4LF70"), std::string(""));
    EXPECT_EQ(cleanLookupToken("E7,"), std::string(""));
    EXPECT_EQ(cleanLookupToken("3D"), std::string(""));
    EXPECT_EQ(cleanLookupToken("bE9LlCu"), std::string(""));
    EXPECT_EQ(cleanLookupToken("rsor*QWi"), std::string(""));

    EXPECT_TRUE(!looksLikeMojibakeToken("Poincar\xC3\xA9"));
    EXPECT_TRUE(!looksLikeMojibakeToken("Schr\xC3\xB6" "dinger"));
    EXPECT_TRUE(!looksLikeMojibakeToken("r\xC3\xA9sum\xC3\xA9"));
    EXPECT_TRUE(!looksLikeMojibakeToken("na\xC3\xAFve"));
    EXPECT_TRUE(!looksLikeMojibakeToken("Mercor\\"));
    EXPECT_TRUE(!looksLikeMojibakeToken("Surge*"));
    EXPECT_TRUE(!looksLikeMojibakeToken("Windsurf%"));
    EXPECT_TRUE(!looksLikeMojibakeToken("AlphaFold3"));
    EXPECT_TRUE(!looksLikeMojibakeToken("Qwen3-VL-4B"));
    EXPECT_TRUE(!looksLikeMojibakeToken("Astra\xE5\xBB\xBA\xE6\xA8\xA1"));
    EXPECT_EQ(cleanLookupToken("Poincar\xC3\xA9"), std::string("Poincar\xC3\xA9"));
    EXPECT_EQ(cleanLookupToken("Mercor\\"), std::string("Mercor"));
    EXPECT_EQ(cleanLookupToken("Surge*"), std::string("Surge"));
    EXPECT_EQ(cleanLookupToken("Windsurf%"), std::string("Windsurf"));
    EXPECT_EQ(cleanLookupToken("Astra\xE5\xBB\xBA\xE6\xA8\xA1"), std::string("Astra"));
    EXPECT_EQ(cleanLookupToken("status:active"), std::string("status"));
    EXPECT_EQ(cleanLookupToken("a"), std::string("a"));
    EXPECT_EQ(cleanLookupToken("I"), std::string("I"));

    EXPECT_TRUE(looksLikeGarbledOcrText("Show translation E7, 6.3 fN3A\xC3\x85-}\xC3\xA4Yyf+Z"));
    EXPECT_TRUE(looksLikeGarbledOcrText("r a n e r L L R e a son i"));
    EXPECT_TRUE(!looksLikeGarbledOcrText("Dr. Smith noted that the ephemeral glow fades fast."));
    EXPECT_TRUE(!looksLikeGarbledOcrText("\xE7\xA0\xB4\xE6\xA1\x88\xE4\xBA\x86\xEF\xBC\x8C" "6.3 Astra\xE5\xBB\xBA\xE6\xA8\xA1"));

    {
        OcrLineBox showLine{ "", { { "Show", { 52, 85, 102, 100 } }, { "translation", { 107, 85, 203, 100 } } }, { 52, 85, 203, 100 } };
        OcrLineBox garbledLine{ "", { { "E", { 20, 116, 70, 140 } }, { "7", { 73, 118, 93, 140 } }, { ",", { 99, 132, 105, 141 } }, { "6.3", { 123, 120, 158, 138 } } }, { 20, 116, 158, 141 } };
        std::vector<OcrLineBox> enLines = { showLine, garbledLine };

        EXPECT_TRUE(!extractHoveredWordAndSentence(enLines, 185, 122, 144).found);
        EXPECT_TRUE(!extractHoveredWordAndSentence(enLines, 195, 129, 144).found);

        OcrHit transHit = extractHoveredWordAndSentence(enLines, 150, 92, 144);
        EXPECT_TRUE(transHit.found);
        EXPECT_EQ(transHit.word, std::string("translation"));
        EXPECT_EQ(transHit.sentence, std::string("Show translation"));
    }

    {
        OcrLineBox shat{ "", {
            { "r", { 82, 141, 88, 152 } }, { "a", { 90, 141, 99, 152 } }, { "n", { 104, 141, 114, 152 } },
            { "e", { 175, 141, 185, 152 } }, { "r", { 188, 141, 194, 152 } }, { "L", { 264, 136, 273, 152 } },
            { "L", { 275, 136, 284, 152 } }, { "R", { 330, 136, 342, 152 } }, { "e", { 344, 141, 354, 152 } },
            { "a", { 357, 141, 366, 152 } }, { "son", { 370, 141, 404, 152 } }, { "i", { 406, 135, 409, 152 } }
        }, { 82, 135, 409, 152 } };
        EXPECT_TRUE(!extractHoveredWordAndSentence({ shat }, 385, 146, 96).found);
    }

    {
        auto fakeDict = [](const std::string& w) -> bool {
            std::string l = toLowerAscii(w);
            return l == "show" || l == "translation" || l == "handshake" || l == "ai" || l == "g" || l == "pt";
        };
        OcrLineBox showCjk{ "", { { "Show", { 44, 36, 89, 50 } }, { "transl", { 94, 36, 139, 50 } }, { "ation", { 142, 36, 183, 50 } } }, { 44, 36, 183, 50 } };
        OcrLineBox astraCjk{ "", {
            { "\xE7\xA0\xB4", { 20, 116, 44, 140 } }, { "\xE6\xA1\x88", { 46, 116, 70, 140 } },
            { "\xE4\xBA\x86", { 73, 118, 93, 140 } }, { "\xEF\xBC\x8C", { 99, 132, 105, 141 } },
            { "6", { 123, 120, 136, 138 } }, { "\xEF\xBC\x8E", { 138, 134, 142, 138 } },
            { "3", { 145, 120, 158, 138 } }, { "Astra", { 165, 120, 226, 138 } },
            { "\xE5\xBB\xBA", { 228, 116, 251, 140 } }, { "\xE6\xA8\xA1", { 254, 116, 277, 140 } },
            { "\xE3\x80\x82", { 279, 132, 286, 140 } }
        }, { 20, 116, 301, 141 } };
        OcrLineBox gptCjk{ "", {
            { "G", { 25, 156, 40, 173 } }, { "PT", { 43, 156, 68, 173 } },
            { "\xE7\x9A\x84", { 70, 152, 91, 176 } }, { "\xE5\xAE\xA1", { 93, 152, 114, 176 } },
            { "\xE7\xBE\x8E", { 116, 152, 138, 176 } }, { "\xE3\x80\x82", { 140, 168, 147, 176 } }
        }, { 25, 152, 160, 176 } };

        std::vector<OcrLineBox> cjkLines = { showCjk, astraCjk, gptCjk };
        mergeTightSplitAsciiWords(cjkLines, fakeDict);
        EXPECT_EQ(cjkLines[0].words.size(), static_cast<size_t>(2));
        EXPECT_EQ(cjkLines[0].words[1].text, std::string("translation"));
        EXPECT_EQ(cjkLines[2].words[0].text, std::string("GPT"));

        OcrHit astraHit = extractHoveredWordAndSentence(cjkLines, 195, 129, 144, fakeDict);
        EXPECT_TRUE(astraHit.found);
        EXPECT_EQ(astraHit.word, std::string("Astra"));
        EXPECT_EQ(astraHit.sentence, std::string("\xE7\xA0\xB4\xE6\xA1\x88\xE4\xBA\x86\xEF\xBC\x8C" "6.3 Astra\xE5\xBB\xBA\xE6\xA8\xA1\xE3\x80\x82"));

        OcrHit gptHit = extractHoveredWordAndSentence(cjkLines, 50, 164, 144, fakeDict);
        EXPECT_TRUE(gptHit.found);
        EXPECT_EQ(gptHit.word, std::string("GPT"));
        EXPECT_EQ(gptHit.sentence, std::string("GPT\xE7\x9A\x84\xE5\xAE\xA1\xE7\xBE\x8E\xE3\x80\x82"));

        EXPECT_TRUE(!extractHoveredWordAndSentence(cjkLines, 231, 128, 144, fakeDict).found);
    }

    {
        auto fakeDict = [](const std::string& w) -> bool {
            std::string l = toLowerAscii(w);
            return l == "handshake" || l == "reasoning";
        };
        OcrHit enMiss, cjkAstra;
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
        EXPECT_EQ(chooseBetterOcrHit(enGarbled, cjkClean, fakeDict).sentence, cjkClean.sentence);
    }
}
