#include "test_harness.h"

#include "common/fs_utils.h"
#include "common/utf8.h"
#include "ocr/cjk_glyph_matcher.h"
#include "ocr/ocr_internal.h"
#include "ocr/sentence_extractor.h"

#ifdef _WIN32
#include <windows.h>
#endif
#include <cstring>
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

    // Social/web feed post: author/@handle header, UI action ("Translate post"), and metric bar ("12 45 890 15K")
    // must NOT be glued into the hovered sentence, while multi-line prose preserves `sentenceLines` for LLM cleanup.
    {
        std::vector<OcrLineBox> feedLines = {
            { "History Insights @HistInsights · 3h", {
                { "History", { 100, 100, 165, 120 } }, { "Insights", { 172, 100, 240, 120 } },
                { "@HistInsights", { 248, 100, 360, 120 } }, { "\xC2\xB7", { 366, 100, 374, 120 } },
                { "3h", { 380, 100, 405, 120 } }
            }, { 100, 100, 405, 120 } },
            { "Confucianism shaped Japanese governance", {
                { "Confucianism", { 100, 128, 220, 148 } }, { "shaped", { 228, 128, 290, 148 } },
                { "Japanese", { 298, 128, 375, 148 } }, { "governance", { 382, 128, 480, 148 } }
            }, { 100, 128, 480, 148 } },
            { "during the Edo period.", {
                { "during", { 100, 154, 158, 174 } }, { "the", { 166, 154, 195, 174 } },
                { "Edo", { 202, 154, 236, 174 } }, { "period.", { 244, 154, 304, 174 } }
            }, { 100, 154, 304, 174 } },
            { "Translate post", {
                { "Translate", { 100, 182, 175, 202 } }, { "post", { 182, 182, 220, 202 } }
            }, { 100, 182, 220, 202 } },
            { "12 45 890 15K", {
                { "12", { 100, 210, 125, 230 } }, { "45", { 160, 210, 185, 230 } },
                { "890", { 220, 210, 255, 230 } }, { "15K", { 290, 210, 325, 230 } }
            }, { 100, 210, 325, 230 } }
        };
        OcrHit fHit = extractHoveredWordAndSentence(feedLines, 150, 138, 96);
        EXPECT_TRUE(fHit.found && fHit.hasSentenceContext);
        EXPECT_EQ(fHit.word, std::string("Confucianism"));
        EXPECT_EQ(fHit.sentence, std::string("Confucianism shaped Japanese governance during the Edo period."));
        EXPECT_EQ(fHit.sentenceLines, std::string("Confucianism shaped Japanese governance\nduring the Edo period."));
    }

    // Paragraph gap jump + large heading + bullet list isolation (unpunctuated lines must not bleed across boundaries)
    {
        std::vector<OcrLineBox> paraBreak = {
            { "East Asian Thought", {
                { "East", { 100, 50, 165, 84 } }, { "Asian", { 175, 50, 255, 84 } }, { "Thought", { 265, 50, 380, 84 } }
            }, { 100, 50, 380, 84 } },
            { "First paragraph without ending period", {
                { "First", { 100, 96, 145, 116 } }, { "paragraph", { 152, 96, 240, 116 } },
                { "without", { 248, 96, 315, 116 } }, { "ending", { 322, 96, 380, 116 } },
                { "period", { 388, 96, 445, 116 } }
            }, { 100, 96, 445, 116 } },
            { "Confucianism influenced Japanese schools", {
                { "Confucianism", { 100, 136, 220, 156 } }, { "influenced", { 228, 136, 320, 156 } },
                { "Japanese", { 328, 136, 408, 156 } }, { "schools", { 416, 136, 480, 156 } }
            }, { 100, 136, 480, 156 } },
            { "across multiple centuries.", {
                { "across", { 100, 162, 155, 182 } }, { "multiple", { 162, 162, 232, 182 } },
                { "centuries.", { 240, 162, 325, 182 } }
            }, { 100, 162, 325, 182 } }
        };
        OcrHit pHit = extractHoveredWordAndSentence(paraBreak, 155, 146, 96);
        EXPECT_TRUE(pHit.found && pHit.hasSentenceContext);
        EXPECT_EQ(pHit.sentence, std::string("Confucianism influenced Japanese schools across multiple centuries."));
    }

    {
        std::vector<OcrLineBox> bullets = {
            { "- First bullet without period", {
                { "-", { 100, 100, 108, 120 } }, { "First", { 116, 100, 158, 120 } },
                { "bullet", { 166, 100, 215, 120 } }, { "without", { 222, 100, 288, 120 } },
                { "period", { 295, 100, 350, 120 } }
            }, { 100, 100, 350, 120 } },
            { "- Confucianism shaped civic duty", {
                { "-", { 100, 126, 108, 146 } }, { "Confucianism", { 116, 126, 236, 146 } },
                { "shaped", { 244, 126, 306, 146 } }, { "civic", { 314, 126, 356, 146 } },
                { "duty", { 364, 126, 405, 146 } }
            }, { 100, 126, 405, 146 } },
            { "- Third bullet item", {
                { "-", { 100, 152, 108, 172 } }, { "Third", { 116, 152, 164, 172 } },
                { "bullet", { 172, 152, 220, 172 } }, { "item", { 228, 152, 270, 172 } }
            }, { 100, 152, 270, 172 } }
        };
        OcrHit bHit = extractHoveredWordAndSentence(bullets, 170, 136, 96);
        EXPECT_TRUE(bHit.found);
        EXPECT_EQ(bHit.word, std::string("Confucianism"));
        EXPECT_TRUE(bHit.sentence.find("First") == std::string::npos);
        EXPECT_TRUE(bHit.sentence.find("Third") == std::string::npos);
        EXPECT_TRUE(bHit.sentence.find("Confucianism shaped civic duty") != std::string::npos);
    }

    // Dotted inline code inside parentheses & OCR-split filenames must NOT chop off sentence prefix
    {
        // Case A: Tightly touching WinRT boxes "(cr." + "truncated" rejoin cleanly without a bogus space
        std::vector<OcrLineBox> tightCodeLines = {
            { "Added strict truncation retry (cr. truncated / salvaged JSON) plus", {
                { "Added", { 100, 100, 148, 120 } }, { "strict", { 155, 100, 195, 120 } },
                { "truncation", { 202, 100, 278, 120 } }, { "retry", { 285, 100, 322, 120 } },
                { "(cr.", { 329, 100, 355, 120 } }, { "truncated", { 356, 100, 430, 120 } },
                { "/", { 437, 100, 444, 120 } }, { "salvaged", { 451, 100, 518, 120 } },
                { "JSON)", { 525, 100, 572, 120 } }, { "plus", { 579, 100, 612, 120 } }
            }, { 100, 100, 612, 120 } },
            { "completeness guard so partial translations are never saved.", {
                { "completeness", { 100, 126, 200, 146 } }, { "guard", { 207, 126, 250, 146 } },
                { "so", { 257, 126, 275, 146 } }, { "partial", { 282, 126, 332, 146 } },
                { "translations", { 339, 126, 430, 146 } }, { "are", { 437, 126, 462, 146 } },
                { "never", { 469, 126, 512, 146 } }, { "saved.", { 519, 126, 568, 146 } }
            }, { 100, 126, 568, 146 } }
        };
        OcrHit sHit = extractHoveredWordAndSentence(tightCodeLines, 480, 110, 96);
        EXPECT_TRUE(sHit.found && sHit.hasSentenceContext);
        EXPECT_EQ(sHit.word, std::string("salvaged"));
        EXPECT_EQ(sHit.sentence, std::string("Added strict truncation retry (cr.truncated / salvaged JSON) plus completeness guard so partial translations are never saved."));

        // Case B: Wrapped across line break ("(cr." at end of line 1, "truncated / salvaged JSON)" on line 2)
        std::vector<OcrLineBox> wrappedCodeLines = {
            { "- Added strict truncation retry (cr.", {
                { "-", { 86, 100, 94, 120 } }, { "Added", { 100, 100, 148, 120 } },
                { "strict", { 155, 100, 195, 120 } }, { "truncation", { 202, 100, 278, 120 } },
                { "retry", { 285, 100, 322, 120 } }, { "(cr.", { 329, 100, 355, 120 } }
            }, { 86, 100, 355, 120 } },
            { "truncated / salvaged JSON) plus completeness guard.", {
                { "truncated", { 100, 126, 174, 146 } }, { "/", { 181, 126, 188, 146 } },
                { "salvaged", { 195, 126, 262, 146 } }, { "JSON)", { 269, 126, 316, 146 } },
                { "plus", { 323, 126, 356, 146 } }, { "completeness", { 363, 126, 462, 146 } },
                { "guard.", { 469, 126, 518, 146 } }
            }, { 100, 126, 518, 146 } }
        };
        OcrHit wHit = extractHoveredWordAndSentence(wrappedCodeLines, 225, 136, 96);
        EXPECT_TRUE(wHit.found && wHit.hasSentenceContext);
        EXPECT_EQ(wHit.word, std::string("salvaged"));
        EXPECT_TRUE(wHit.sentence.find("Added strict truncation retry") != std::string::npos);
        EXPECT_TRUE(wHit.sentence.find("completeness guard.") != std::string::npos);

        // Case C: Number+unit sentence end ("1.5s. I left...") MUST terminate sentence cleanly (not treated as initial 's.')
        std::vector<OcrLineBox> unitEndLines = {
            { "Latency stayed around 0.9s-1.5s. I left config.json untouched.", {
                { "Latency", { 100, 100, 158, 120 } }, { "stayed", { 165, 100, 215, 120 } },
                { "around", { 222, 100, 276, 120 } }, { "0.9s-1.5s.", { 283, 100, 362, 120 } },
                { "I", { 370, 100, 378, 120 } }, { "left", { 385, 100, 412, 120 } },
                { "config.json", { 419, 100, 500, 120 } }, { "untouched.", { 507, 100, 588, 120 } }
            }, { 100, 100, 588, 120 } }
        };
        OcrHit uHit1 = extractHoveredWordAndSentence(unitEndLines, 125, 110, 96);
        EXPECT_EQ(uHit1.sentence, std::string("Latency stayed around 0.9s-1.5s."));
        OcrHit uHit2 = extractHoveredWordAndSentence(unitEndLines, 540, 110, 96);
        EXPECT_EQ(uHit2.sentence, std::string("I left config.json untouched."));

        // Case D: Casual all-lowercase sentences & standalone parenthesized sentence still split cleanly
        std::vector<OcrLineBox> casualLines = {
            { "i tried it. it worked great.", {
                { "i", { 100, 100, 108, 120 } }, { "tried", { 115, 100, 150, 120 } },
                { "it.", { 157, 100, 175, 120 } }, { "it", { 183, 100, 196, 120 } },
                { "worked", { 203, 100, 258, 120 } }, { "great.", { 265, 100, 312, 120 } }
            }, { 100, 100, 312, 120 } }
        };
        OcrHit cHit = extractHoveredWordAndSentence(casualLines, 225, 110, 96);
        EXPECT_EQ(cHit.sentence, std::string("it worked great."));

        std::vector<OcrLineBox> parenSentLines = {
            { "First sentence. (Second sentence.) Third sentence.", {
                { "First", { 100, 100, 136, 120 } }, { "sentence.", { 143, 100, 215, 120 } },
                { "(Second", { 223, 100, 285, 120 } }, { "sentence.)", { 292, 100, 372, 120 } },
                { "Third", { 380, 100, 422, 120 } }, { "sentence.", { 429, 100, 502, 120 } }
            }, { 100, 100, 502, 120 } }
        };
        OcrHit p3Hit = extractHoveredWordAndSentence(parenSentLines, 400, 110, 96);
        EXPECT_EQ(p3Hit.sentence, std::string("Third sentence."));

        // Case E: Exact 'clustering' regression — OCR misreads "0.72" as "( o. 72" and wraps "0.65," on line 2
        std::vector<OcrLineBox> clusteringLines = {
            { "\xE2\x80\xA2 Slightly relaxed lower line-height clustering ratio ( o. 72 \xE2\x86\x92", {
                { "\xE2\x80\xA2", { 84, 100, 94, 120 } }, { "Slightly", { 100, 100, 155, 120 } },
                { "relaxed", { 162, 100, 218, 120 } }, { "lower", { 225, 100, 268, 120 } },
                { "line-height", { 275, 100, 358, 120 } }, { "clustering", { 365, 100, 442, 120 } },
                { "ratio", { 449, 100, 486, 120 } }, { "(", { 492, 100, 498, 120 } },
                { "o.", { 504, 100, 518, 120 } }, { "72", { 524, 100, 542, 120 } },
                { "\xE2\x86\x92", { 548, 100, 562, 120 } }
            }, { 84, 100, 562, 120 } },
            { "0. 65, keeping upper bound 1.35) so short lines stay attached.", {
                { "0.", { 100, 126, 116, 146 } }, { "65,", { 122, 126, 146, 146 } },
                { "keeping", { 153, 126, 212, 146 } }, { "upper", { 219, 126, 262, 146 } },
                { "bound", { 269, 126, 316, 146 } }, { "1.35)", { 323, 126, 362, 146 } },
                { "so", { 369, 126, 386, 146 } }, { "short", { 393, 126, 434, 146 } },
                { "lines", { 441, 126, 478, 146 } }, { "stay", { 485, 126, 518, 146 } },
                { "attached.", { 525, 126, 595, 146 } }
            }, { 100, 126, 595, 146 } }
        };
        OcrHit clHit = extractHoveredWordAndSentence(clusteringLines, 400, 110, 96);
        EXPECT_TRUE(clHit.found && clHit.hasSentenceContext);
        EXPECT_EQ(clHit.word, std::string("clustering"));
        EXPECT_TRUE(clHit.sentence.rfind("Slightly relaxed", 0) == 0); // Leading "• " bullet stripped cleanly
        EXPECT_TRUE(clHit.sentence.find("stay attached.") != std::string::npos);
        EXPECT_TRUE(!hasSuspiciousOcrSentenceBoundary(clHit));

        // Case F: Universal structural integrity detector catches ANY broken/unbalanced/truncated OCR fragment
        OcrHit brokenOpen;
        brokenOpen.found = true; brokenOpen.word = "clustering"; brokenOpen.hasSentenceContext = true;
        brokenOpen.sentence = "Slightly relaxed lower line-height clustering ratio ( o.";
        EXPECT_TRUE(hasSuspiciousOcrSentenceBoundary(brokenOpen));

        OcrHit brokenClose;
        brokenClose.found = true; brokenClose.word = "salvaged"; brokenClose.hasSentenceContext = true;
        brokenClose.sentence = "truncated / salvaged JSON) plus completeness guard.";
        EXPECT_TRUE(hasSuspiciousOcrSentenceBoundary(brokenClose));

        OcrHit clampedHit;
        clampedHit.found = true; clampedHit.word = "thinking"; clampedHit.hasSentenceContext = true;
        clampedHit.sentence = "Note on config.json: latency spikes occurred";
        clampedHit.sentenceTruncated = true;
        EXPECT_TRUE(hasSuspiciousOcrSentenceBoundary(clampedHit));

        OcrHit cleanNumList;
        cleanNumList.found = true; cleanNumList.word = "resilient"; cleanNumList.hasSentenceContext = true;
        cleanNumList.sentence = "1) She remained resilient (even after setbacks).";
        EXPECT_TRUE(!hasSuspiciousOcrSentenceBoundary(cleanNumList));

        // Mixed-case vowelless OCR hallucination ("SJl") on an ungrounded non-Latin line defers even if
        // an ALL-CAPS acronym ("SJL") matches case-insensitively in the offline dictionary.
        std::vector<OcrLineBox> arHallucLines = {
            { "SJl clalli", {
                { "SJl", { 100, 100, 140, 120 } }, { "clalli", { 150, 100, 210, 120 } }
            }, { 100, 100, 210, 120 } }
        };
        auto dictWithSjl = [](const std::string& w) { return toLowerAscii(w) == "sjl"; };
        EXPECT_TRUE(!extractHoveredWordAndSentence(arHallucLines, 120, 110, 96, dictWithSjl).found);
    }

    // Regression: Parenthetical period + abbreviations ("In Physics (esp. in fluid mech.) we're trying...")
    {
        std::vector<OcrLineBox> physLines = {
            { "In Physics (esp. in fluid mech.) we're trying to model details", {
                { "In", { 100, 100, 118, 120 } }, { "Physics", { 125, 100, 185, 120 } },
                { "(esp.", { 192, 100, 232, 120 } }, { "in", { 239, 100, 255, 120 } },
                { "fluid", { 262, 100, 298, 120 } }, { "mech.)", { 305, 100, 358, 120 } },
                { "we're", { 365, 100, 408, 120 } }, { "trying", { 415, 100, 462, 120 } },
                { "to", { 469, 100, 486, 120 } }, { "model", { 493, 100, 542, 120 } },
                { "details", { 549, 100, 602, 120 } }
            }, { 100, 100, 602, 120 } },
            { "such as turbulences, vortices, correct spectra/phases.", {
                { "such", { 100, 126, 136, 146 } }, { "as", { 143, 126, 162, 146 } },
                { "turbulences,", { 169, 126, 268, 146 } }, { "vortices,", { 275, 126, 342, 146 } },
                { "correct", { 349, 126, 405, 146 } }, { "spectra/phases.", { 412, 126, 535, 146 } }
            }, { 100, 126, 535, 146 } }
        };
        OcrHit vHit = extractHoveredWordAndSentence(physLines, 305, 136, 96);
        EXPECT_TRUE(vHit.found && vHit.hasSentenceContext);
        EXPECT_EQ(vHit.word, std::string("vortices"));
        EXPECT_EQ(vHit.sentence, std::string("In Physics (esp. in fluid mech.) we're trying to model details such as turbulences, vortices, correct spectra/phases."));
        EXPECT_TRUE(!hasSuspiciousOcrSentenceBoundary(vHit));
    }

    // Regression: Spatial multi-line paragraphContext preserves screen '\n' line breaks for LLM semantic cleanup,
    // while geometric punctuation/ellipsis boundaries split distinct sentences without hardcoded UI phrase lists.
    {
        std::vector<OcrLineBox> tearedFeed = {
            { "Alenky @AlenkyNew", {
                { "Alenky", { 100, 72, 160, 92 } }, { "@AlenkyNew", { 168, 72, 275, 92 } }
            }, { 100, 72, 275, 92 } },
            { "O Translated from Russian Show original", {
                { "O", { 100, 100, 114, 118 } }, { "Translated", { 122, 100, 204, 118 } },
                { "from", { 210, 100, 246, 118 } }, { "Russian", { 252, 100, 312, 118 } },
                { "Show", { 320, 100, 362, 118 } }, { "original", { 368, 100, 428, 118 } }
            }, { 100, 100, 428, 118 } },
            { "I teared up...", {
                { "I", { 100, 126, 108, 146 } }, { "teared", { 115, 126, 172, 146 } },
                { "up...", { 179, 126, 218, 146 } }
            }, { 100, 126, 218, 146 } },
            { "This is literally a test of how well-off you are", {
                { "This", { 100, 152, 135, 172 } }, { "is", { 142, 152, 156, 172 } },
                { "literally", { 163, 152, 224, 172 } }, { "a", { 231, 152, 242, 172 } },
                { "test", { 249, 152, 282, 172 } }, { "of", { 289, 152, 306, 172 } },
                { "how", { 313, 152, 346, 172 } }, { "well-off", { 353, 152, 418, 172 } },
                { "you", { 425, 152, 455, 172 } }, { "are", { 462, 152, 490, 172 } }
            }, { 100, 152, 490, 172 } }
        };
        OcrHit tearHit = extractHoveredWordAndSentence(tearedFeed, 140, 136, 96);
        EXPECT_TRUE(tearHit.found && tearHit.hasSentenceContext);
        EXPECT_EQ(tearHit.word, std::string("teared"));
        EXPECT_TRUE(tearHit.paragraphContext.find('\n') != std::string::npos);
        EXPECT_TRUE(tearHit.paragraphContext.find("I teared up...") != std::string::npos);
        EXPECT_TRUE(tearHit.sentence.find("This is literally") == std::string::npos);
        EXPECT_TRUE(!hasSuspiciousOcrSentenceBoundary(tearHit));
        EXPECT_TRUE(!textLooksLikeSentenceContext("Save As...", "Save"));
        EXPECT_TRUE(!textLooksLikeSentenceContext("Open Recent File...", "Recent"));

        OcrHit wellHit = extractHoveredWordAndSentence(tearedFeed, 380, 162, 96);
        EXPECT_TRUE(wellHit.found && wellHit.hasSentenceContext);
        EXPECT_EQ(wellHit.word, std::string("well-off"));
        EXPECT_EQ(wellHit.sentence, std::string("This is literally a test of how well-off you are"));

        // Mid-sentence ellipsis followed by lowercase continuation must stay intact
        std::vector<OcrLineBox> midEllipsis = {
            { "He paused... and then smiled quietly.", {
                { "He", { 100, 100, 122, 120 } }, { "paused...", { 129, 100, 202, 120 } },
                { "and", { 210, 100, 240, 120 } }, { "then", { 247, 100, 282, 120 } },
                { "smiled", { 289, 100, 342, 120 } }, { "quietly.", { 349, 100, 412, 120 } }
            }, { 100, 100, 412, 120 } }
        };
        EXPECT_EQ(extractHoveredWordAndSentence(midEllipsis, 315, 110, 96).sentence,
                  std::string("He paused... and then smiled quietly."));

        std::vector<OcrLineBox> realTranslatedProse = {
            { "Translated from Russian, the novel became a classic.", {
                { "Translated", { 100, 100, 182, 120 } }, { "from", { 189, 100, 224, 120 } },
                { "Russian,", { 231, 100, 296, 120 } }, { "the", { 303, 100, 330, 120 } },
                { "novel", { 337, 100, 380, 120 } }, { "became", { 387, 100, 448, 120 } },
                { "a", { 455, 100, 466, 120 } }, { "classic.", { 473, 100, 532, 120 } }
            }, { 100, 100, 532, 120 } }
        };
        EXPECT_EQ(extractHoveredWordAndSentence(realTranslatedProse, 355, 110, 96).sentence,
                  std::string("Translated from Russian, the novel became a classic."));
    }

    // Regression: Horizontal same-row OcrLineBox fragmentation across inline `code` pills & camelCase 'l'->'1'
    {
        EXPECT_TRUE(!looksLikeMojibakeToken("queryOver1ayWindowIds()"));
        EXPECT_TRUE(!looksLikeMojibakeToken("runSmartC1oudHoverPipe1ine"));
        EXPECT_TRUE(!looksLikeMojibakeToken("WinHttpGetDefau1tProxyConfiguration"));

        std::vector<OcrLineBox> splitRowLines = {
            { "Compounding Timeout Multiplication:", {
                { "Compounding", { 100, 100, 205, 120 } }, { "Timeout", { 212, 100, 275, 120 } },
                { "Multiplication:", { 282, 100, 395, 120 } }
            }, { 100, 100, 395, 120 } },
            { "executeChatComp1etionStream", {
                { "executeChatComp1etionStream", { 406, 99, 625, 121 } }
            }, { 406, 99, 625, 121 } },
            { "previously passed 100% of budgetMs into", {
                { "previously", { 636, 100, 712, 120 } }, { "passed", { 719, 100, 772, 120 } },
                { "100%", { 779, 100, 818, 120 } }, { "of", { 825, 100, 842, 120 } },
                { "budgetMs", { 849, 100, 922, 120 } }, { "into", { 929, 100, 960, 120 } }
            }, { 636, 100, 960, 120 } },
            { "fallback, 4xx downgrade, and thinking-truncation retry.", {
                { "fallback,", { 100, 128, 172, 148 } }, { "4xx", { 179, 128, 208, 148 } },
                { "downgrade,", { 215, 128, 305, 148 } }, { "and", { 312, 128, 342, 148 } },
                { "thinking-truncation", { 349, 128, 502, 148 } }, { "retry.", { 509, 128, 558, 148 } }
            }, { 100, 128, 558, 148 } }
        };
        OcrHit multHit = extractHoveredWordAndSentence(splitRowLines, 330, 110, 96);
        EXPECT_TRUE(multHit.found && multHit.hasSentenceContext);
        EXPECT_EQ(multHit.word, std::string("Multiplication"));
        EXPECT_EQ(multHit.sentence, std::string(
            "Compounding Timeout Multiplication: executeChatComp1etionStream previously passed 100% of budgetMs into "
            "fallback, 4xx downgrade, and thinking-truncation retry."));
    }

    // Regression: Adversarial staggered-Y OCR lines that formed a strict cycle (C < B < A < C) under
    // naive `abs(cyA - cyB) <= minH/2 ? leftA < leftB : cyA < cyB` comparators must sort deterministically.
    {
        std::vector<OcrLineBox> staggered = {
            { "right",  { { "right",  { 300,  90, 360, 110 } } }, { 300,  90, 360, 110 } }, // cy = 100
            { "middle", { { "middle", { 180,  96, 250, 116 } } }, { 180,  96, 250, 116 } }, // cy = 106
            { "left",   { { "left",   {  60, 102, 110, 122 } } }, {  60, 102, 110, 122 } }, // cy = 112
            { "nextRow",{ { "nextRow",{  60, 134, 140, 154 } } }, {  60, 134, 140, 154 } }  // cy = 144
        };
        auto ord = ocr_detail::sortOcrLineIndicesByReadingOrder(staggered);
        EXPECT_EQ(ord.size(), static_cast<size_t>(4));
        EXPECT_EQ(ord[3], 3); // Lower row strictly after upper row(s)
        OcrHit stHit = extractHoveredWordAndSentence(staggered, 210, 106, 96);
        EXPECT_TRUE(stHit.found);
        EXPECT_EQ(stHit.word, std::string("middle"));
    }

    // Regression: >340-byte unspaced CJK sentence containing embedded English words must NOT snap across
    // 100+ CJK bytes to an interior ASCII space and chop away surrounding CJK clauses.
    {
        const std::string cjkLead =
            "\xE5\x9C\xA8\xE7\x8E\xB0\xE4\xBB\xA3\xE5\xA4\xA7\xE8\xA7\x84\xE6\xA8\xA1\xE5\x88\x86\xE5\xB8\x83\xE5\xBC\x8F"
            "\xE5\xAD\x98\xE5\x82\xA8\xE4\xB8\x8E\xE5\xAE\xB9\xE9\x94\x99\xE5\xA4\x8D\xE5\x88\xB6\xE7\xB3\xBB\xE7\xBB\x9F"
            "\xE7\x9A\x84\xE5\xB7\xA5\xE7\xA8\x8B\xE5\xAE\x9E\xE8\xB7\xB5\xE5\xBD\x93\xE4\xB8\xAD\xEF\xBC\x8C\xE4\xB8\xBA"
            "\xE4\xBA\x86\xE5\x9C\xA8\xE7\xBD\x91\xE7\xBB\x9C\xE5\x88\x86\xE5\x8C\xBA\xE5\x92\x8C\xE8\x8A\x82\xE7\x82\xB9"
            "\xE6\x95\x85\xE9\x9A\x9C\xE6\x9C\x9F\xE9\x97\xB4\xE4\xBE\x9D\xE7\x84\xB6\xE4\xBF\x9D\xE8\xAF\x81\xE7\x8A\xB6"
            "\xE6\x80\x81\xE6\x9C\xBA\xE6\x97\xA5\xE5\xBF\x97\xE7\x9A\x84\xE4\xB8\xA5\xE6\xA0\xBC\xE7\xBA\xBF\xE6\x80\xA7"
            "\xE4\xB8\x80\xE8\x87\xB4\xE6\x80\xA7\xE4\xB8\x8E\xE8\xB7\xA8\xE5\x9C\xB0\xE5\x9F\x9F\xE5\xA4\x9A\xE5\x89\xAF"
            "\xE6\x9C\xAC\xE9\xAB\x98\xE5\x8F\xAF\xE7\x94\xA8\xE5\xAE\xB9\xE7\x81\xBE\xE8\x83\xBD\xE5\x8A\x9B\xEF\xBC\x8C";
        const std::string cjkTail =
            "\xE9\x80\x9A\xE8\xBF\x87\xE4\xBB\xBB\xE6\x9C\x9F\xE9\x80\x89\xE4\xB8\xBE\xE4\xB8\x8E\xE5\xA4\x9A\xE6\x95\xB0"
            "\xE6\xB4\xBE\xE6\x97\xA5\xE5\xBF\x97\xE6\x8F\x90\xE4\xBA\xA4\xE6\x9C\xBA\xE5\x88\xB6\xE7\xA1\xAE\xE4\xBF\x9D"
            "\xE6\xAF\x8F\xE4\xB8\xAA\xE5\x89\xAF\xE6\x9C\xAC\xE6\x8C\x89\xE7\x9B\xB8\xE5\x90\x8C\xE9\xA1\xBA\xE5\xBA\x8F"
            "\xE5\xBA\x94\xE7\x94\xA8\xE6\x89\x80\xE6\x9C\x89\xE5\xB7\xB2\xE6\x8F\x90\xE4\xBA\xA4\xE7\x9A\x84\xE7\x8A\xB6"
            "\xE6\x80\x81\xE5\x8F\x98\xE6\x9B\xB4\xE6\x8C\x87\xE4\xBB\xA4\xE5\xB9\xB6\xE9\x81\xBF\xE5\x85\x8D\xE8\x84\x91"
            "\xE8\xA3\x82\xE9\xA3\x8E\xE9\x99\xA9\xE4\xBB\xA5\xE5\x8F\x8A\xE9\x99\x88\xE6\x97\xA7\xE9\xA2\x86\xE5\xAF\xBC"
            "\xE8\x80\x85\xE8\x8A\x82\xE7\x82\xB9\xE7\x9A\x84\xE8\x84\x8F\xE8\xAF\xBB\xE8\xAF\xB7\xE6\xB1\x82\xE3\x80\x82";
        std::vector<OcrLineBox> longCjk = {
            { cjkLead + " Raft consensus " + cjkTail, {
                { cjkLead,     { 100, 100, 420, 122 } },
                { "Raft",      { 426, 100, 466, 122 } },
                { "consensus", { 473, 100, 555, 122 } },
                { cjkTail,     { 561, 100, 920, 122 } }
            }, { 100, 100, 920, 122 } }
        };
        OcrHit rHit = extractHoveredWordAndSentence(longCjk, 510, 110, 96);
        EXPECT_TRUE(rHit.found && rHit.sentenceTruncated);
        EXPECT_EQ(rHit.word, std::string("consensus"));
        EXPECT_TRUE(rHit.wordOffsetInSentence >= 80u); // Leading CJK context before "Raft consensus" is preserved!
        EXPECT_TRUE(rHit.sentence.size() >= rHit.wordOffsetInSentence + rHit.wordLenInSentence + 80u);
    }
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

#ifdef _WIN32
namespace {

bool hasGdiCjkFont(const wchar_t* faceName) {
    HDC hdc = CreateCompatibleDC(nullptr);
    if (!hdc) return false;
    HFONT hf = CreateFontW(-24, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                           ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, faceName);
    if (!hf) {
        DeleteDC(hdc);
        return false;
    }
    HGDIOBJ old = SelectObject(hdc, hf);
    const wchar_t sample = L'\x82F6'; // 苶 (rare CJK glyph present in full GB2312/CJK fonts)
    WORD gid = 0;
    bool ok = (GetGlyphIndicesW(hdc, &sample, 1, &gid, GGI_MARK_NONEXISTING_GLYPHS) == 1 && gid != 0xFFFF);
    SelectObject(hdc, old);
    DeleteObject(hf);
    DeleteDC(hdc);
    return ok;
}

CapturedImage renderTestTextBitmap(int w, int h, COLORREF bg, COLORREF fg,
                                   const wchar_t* fontName, int fontPx, int weight,
                                   const std::wstring& text, bool darkOutline,
                                   uint32_t dpi = 96) {
    CapturedImage img;
    img.width = w;
    img.height = h;
    img.dpi = dpi;
    img.bgra.resize(static_cast<size_t>(w) * h * 4, 255);

    HDC hdc = CreateCompatibleDC(nullptr);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP hbmp = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ oldBmp = SelectObject(hdc, hbmp);

    HBRUSH br = CreateSolidBrush(bg);
    RECT rc{ 0, 0, w, h };
    FillRect(hdc, &rc, br);
    DeleteObject(br);

    HFONT hf = CreateFontW(-fontPx, 0, 0, 0, weight, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, fontName);
    HGDIOBJ oldFont = SelectObject(hdc, hf);
    SetBkMode(hdc, TRANSPARENT);

    SIZE sz{};
    GetTextExtentPoint32W(hdc, text.c_str(), static_cast<int>(text.size()), &sz);
    const int x0 = (w - sz.cx) / 2;
    const int y0 = (h - sz.cy) / 2;

    if (darkOutline) {
        SetTextColor(hdc, RGB(12, 12, 12));
        for (int dy = -3; dy <= 3; ++dy) {
            for (int dx = -3; dx <= 3; ++dx) {
                if (dx * dx + dy * dy > 10) continue;
                TextOutW(hdc, x0 + dx, y0 + dy, text.c_str(), static_cast<int>(text.size()));
            }
        }
    }
    SetTextColor(hdc, fg);
    TextOutW(hdc, x0, y0, text.c_str(), static_cast<int>(text.size()));

    std::memcpy(img.bgra.data(), bits, img.bgra.size());
    for (size_t i = 3; i < img.bgra.size(); i += 4) img.bgra[i] = 255;

    SelectObject(hdc, oldFont);
    DeleteObject(hf);
    SelectObject(hdc, oldBmp);
    DeleteObject(hbmp);
    DeleteDC(hdc);
    return img;
}

} // namespace
#endif

void testCjkGlyphMatcherAndLookAlikes() {
    // Build a fast representative CJK subset (1,100+ chars including all tricky rare/look-alike pairs)
    // and test both cold build and binary disk cache reload!
    static constexpr uint32_t kSpecialCps[] = {
        0x71A5, // 熥
        0x826E, // 艮
        0x8585, // 薅
        0x76B4, // 皴
        0x82F6, // 苶
        0x8336, // 茶
        0x837C, // 荼
        0x95FB, // 闻
        0x95AB, // 闫
        0x81ED, // 臭
        0x7687, // 皇
        0x672A, // 未
        0x672B, // 末
        0x5DF1, // 己
        0x5DF2, // 已
        0x5DF3, // 巳
        0x620A, // 戊
        0x620C, // 戌
        0x620D, // 戍
        0x8FA8, // 辨
        0x8FA9, // 辩
        0x74E3, // 瓣
        0x7136, // 然
        0x75B2, // 疲
        0x5F79, // 役
        0x4E0D, // 不
        0x6C7D  // 汽
    };
    auto inTestPool = [](const std::string& u8) -> bool {
        size_t pos = 0;
        uint32_t cp = decodeUtf8Codepoint(u8, pos);
        if (pos != u8.size()) return false;
        if (cp >= 0x4E00 && cp < 0x5280) return true; // 1,152 common BMP CJK chars
        for (uint32_t sp : kSpecialCps) if (cp == sp) return true;
        return false;
    };

    const std::wstring cacheFile = tempTestDirW() + L"hoverdict_test_cjk_def_v1.bin";
    removeFileIfExistsW(cacheFile);

#ifdef _WIN32
    const bool hasYaHei   = hasGdiCjkFont(L"Microsoft YaHei");
    const bool hasYaHeiUi = hasGdiCjkFont(L"Microsoft YaHei UI");
    const bool hasSimSun  = hasGdiCjkFont(L"SimSun");
    const bool hasAnyCjkFont = hasYaHei || hasYaHeiUi || hasSimSun;
#else
    const bool hasAnyCjkFont = true;
#endif

    CjkGlyphMatcher matcher;
    matcher.buildSync(inTestPool, cacheFile);
    CjkGlyphMatcher cachedMatcher;
    if (hasAnyCjkFont) {
        EXPECT_TRUE(matcher.isReady());
        EXPECT_TRUE(matcher.indexedCharCount() >= 1150);

        // Reload from disk cache to verify binary persistence
        cachedMatcher.buildSync(inTestPool, cacheFile);
        EXPECT_TRUE(cachedMatcher.isReady());
        EXPECT_EQ(cachedMatcher.indexedCharCount(), matcher.indexedCharCount());
    } else {
        std::cout << "[INFO] Skipping CJK glyph index assertions (OS image has no East Asian CJK fonts installed).\n";
    }
    removeFileIfExistsW(cacheFile);

#ifdef _WIN32
    // 1. Stylized outlined video characters on beige backdrop (苶 vs 茶/荼, 熥, 艮, 薅, 皴)
    if (hasYaHei && cachedMatcher.isReady()) {
        struct OutlinedCase { const wchar_t* wch; const char* utf8; COLORREF fill; };
        const OutlinedCase cases[] = {
            { L"\x82F6", "\xE8\x8B\xB6", RGB(236, 86, 86)  }, // Red outlined 苶
            { L"\x71A5", "\xE7\x86\xA5", RGB(252, 244, 130) }, // Yellow outlined 熥
            { L"\x826E", "\xE8\x89\xAE", RGB(252, 244, 130) }, // Yellow outlined 艮
            { L"\x8585", "\xE8\x96\x85", RGB(252, 244, 130) }, // Yellow outlined 薅
            { L"\x76B4", "\xE7\x9A\xB4", RGB(252, 244, 130) }  // Yellow outlined 皴
        };
        for (const auto& c : cases) {
            CapturedImage img = renderTestTextBitmap(
                180, 140, RGB(206, 194, 175), c.fill, L"Microsoft YaHei", 48, FW_BOLD, c.wch, true, 144);
            img.cursorX = 90;
            img.cursorY = 70;
            CjkGlyphMatch m = cachedMatcher.matchAtCursor(img);
            EXPECT_TRUE(m.valid);
            EXPECT_TRUE(m.outlinedText);
            EXPECT_EQ(m.topCharUtf8, std::string(c.utf8));
            EXPECT_TRUE(m.isStrong);
        }

        // Verify 苶 decisively beats visual look-alikes 茶 and 荼 on exact stroke pixels!
        CapturedImage nieImg = renderTestTextBitmap(
            180, 140, RGB(206, 194, 175), RGB(236, 86, 86), L"Microsoft YaHei", 48, FW_BOLD, L"\x82F6", true, 144);
        nieImg.cursorX = 90;
        nieImg.cursorY = 70;
        CjkGlyphMatch nieM = cachedMatcher.matchAtCursor(nieImg);
        const float chaSc = cachedMatcher.scoreCandidate(nieM, "\xE8\x8C\xB6"); // 茶
        const float tuSc  = cachedMatcher.scoreCandidate(nieM, "\xE8\x8D\xBC"); // 荼
        EXPECT_TRUE(nieM.topScore > chaSc + 0.05f);
        EXPECT_TRUE(nieM.topScore > tuSc + 0.08f);

        DictEntry nieDict;
        nieDict.found = true;
        nieDict.headword = "\xE8\x8B\xB6";
        nieDict.phonetic = "ni\xC3\xA9";
        nieDict.senses.push_back({ "", "\xE7\x96\xB2\xE6\x83\xAB", "tired; exhausted" });
        std::string hint = CjkGlyphMatcher::formatVisualHint(nieM, &nieDict);
        EXPECT_TRUE(hint.find("\xE8\x8B\xB6") != std::string::npos);
        EXPECT_TRUE(hint.find("ni\xC3\xA9") != std::string::npos);
        EXPECT_TRUE(hint.find("\xE8\x8C\xB6") == std::string::npos); // Never names losing look-alike 茶!
    } else if (!hasYaHei) {
        std::cout << "[INFO] Skipping Microsoft YaHei CJK look-alike test (font not installed on OS image).\n";
    }

    // 2. Small 14px chat look-alike ('闻' vs '闫') with OCR wordRect
    if (hasYaHeiUi && cachedMatcher.isReady()) {
        CapturedImage img = renderTestTextBitmap(
            140, 80, RGB(243, 243, 243), RGB(25, 25, 25), L"Microsoft YaHei UI", 14, FW_NORMAL,
            L"\x4E0D\x95FB\x6C7D", false, 96);
        img.cursorX = 70;
        img.cursorY = 40;
        RectI knownBox{ 63, 33, 77, 47 };
        CjkGlyphMatch m = cachedMatcher.matchAtCursor(img, &knownBox);
        EXPECT_TRUE(m.valid);
        const float wenSc = cachedMatcher.scoreCandidate(m, "\xE9\x97\xBB"); // 闻
        const float yanSc = cachedMatcher.scoreCandidate(m, "\xE9\x97\xAB"); // 闫
        EXPECT_TRUE(wenSc > yanSc + 0.05f);

        // 2b. Retina/HiDPI pixelScale=2.0 with logical screen-point knownCharScreenRect & non-zero screen origin
        CapturedImage retina = renderTestTextBitmap(
            280, 160, RGB(243, 243, 243), RGB(25, 25, 25), L"Microsoft YaHei UI", 28, FW_NORMAL,
            L"\x4E0D\x95FB\x6C7D", false, 96);
        retina.pixelScale = 2.0f;
        retina.screenX = 100;
        retina.screenY = 50;
        retina.cursorX = 170;
        retina.cursorY = 90;
        RectI retinaKnownBox{ 163, 83, 177, 97 };
        CjkGlyphMatch rm = cachedMatcher.matchAtCursor(retina, &retinaKnownBox);
        EXPECT_TRUE(rm.valid);
        EXPECT_TRUE(rm.glyphScreenRect.left >= 160 && rm.glyphScreenRect.right <= 180);
        EXPECT_TRUE(rm.glyphScreenRect.top >= 80 && rm.glyphScreenRect.bottom <= 100);
        const float rWenSc = cachedMatcher.scoreCandidate(rm, "\xE9\x97\xBB"); // 闻
        const float rYanSc = cachedMatcher.scoreCandidate(rm, "\xE9\x97\xAB"); // 闫
        EXPECT_TRUE(rWenSc > rYanSc + 0.05f);
    } else if (!hasYaHeiUi) {
        std::cout << "[INFO] Skipping Microsoft YaHei UI CJK look-alike test (font not installed on OS image).\n";
    }

    // 3. SimSun serif look-alike pairs (未/末, 苶/茶/荼, 戊/戌/戍) flanked by neighbors
    if (hasSimSun && cachedMatcher.isReady()) {
        struct SerifPair { const wchar_t* text; const char* expectUtf8; };
        const SerifPair pairs[] = {
            { L"\x4E0D\x672A\x6C7D", "\xE6\x9C\xAA" }, // 未
            { L"\x4E0D\x672B\x6C7D", "\xE6\x9C\xAB" }, // 末
            { L"\x4E0D\x82F6\x6C7D", "\xE8\x8B\xB6" }, // 苶
            { L"\x4E0D\x8336\x6C7D", "\xE8\x8C\xB6" }, // 茶
            { L"\x4E0D\x837C\x6C7D", "\xE8\x8D\xBC" }, // 荼
            { L"\x4E0D\x620A\x6C7D", "\xE6\x88\x8A" }, // 戊
            { L"\x4E0D\x620C\x6C7D", "\xE6\x88\x8C" }, // 戌
            { L"\x4E0D\x620D\x6C7D", "\xE6\x88\x8D" }  // 戍
        };
        for (const auto& p : pairs) {
            CapturedImage img = renderTestTextBitmap(
                140, 80, RGB(250, 250, 250), RGB(20, 20, 20), L"SimSun", 22, FW_NORMAL, p.text, false, 96);
            img.cursorX = 70;
            img.cursorY = 40;
            CjkGlyphMatch m = cachedMatcher.matchAtCursor(img);
            EXPECT_TRUE(m.valid);
            EXPECT_EQ(m.topCharUtf8, std::string(p.expectUtf8));
        }
    } else if (!hasSimSun) {
        std::cout << "[INFO] Skipping SimSun CJK serif look-alike test (font not installed on OS image).\n";
    }

    // 4. Negative tests: solid blank patch, English word 'ubiquitous', and Korean Hangul ('트럼프', '지금')
    //    must NOT produce false strong CJK Hanzi matches (e.g. Hangul '트'/'프' -> '旦')!
    if (cachedMatcher.isReady()) {
        CapturedImage eng = renderTestTextBitmap(
            240, 80, RGB(255, 255, 255), RGB(20, 20, 20), L"Segoe UI", 22, FW_NORMAL, L"ubiquitous", false, 96);
        eng.cursorX = 120; eng.cursorY = 40;
        CjkGlyphMatch engM = cachedMatcher.matchAtCursor(eng);
        EXPECT_TRUE(!engM.isStrong);

        for (const wchar_t* koWord : { L"\xD2B8\xB7FC\xD504", L"\xC9C0\xAE08", L"\xCD9C\xAD6D\xAE08\xC9C0" }) {
            CapturedImage koImg = renderTestTextBitmap(
                220, 80, RGB(255, 255, 255), RGB(20, 20, 20), L"Malgun Gothic", 22, FW_NORMAL, koWord, false, 144);
            koImg.cursorX = 110; koImg.cursorY = 40;
            CjkGlyphMatch koM = cachedMatcher.matchAtCursor(koImg);
            EXPECT_TRUE(!koM.isStrong);
        }
    }
#endif
    {
        CapturedImage blank;
        blank.width = 120; blank.height = 100; blank.dpi = 96;
        blank.cursorX = 60; blank.cursorY = 50;
        blank.bgra.assign(static_cast<size_t>(120) * 100 * 4, 240);
        EXPECT_TRUE(!cachedMatcher.matchAtCursor(blank).valid);
    }
}
