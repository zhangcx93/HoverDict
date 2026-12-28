#include "test_harness.h"
#include "test_ocr_fixtures.h"

#include "common/types.h"
#include "common/utf8.h"
#include "ocr/sentence_extractor.h"
#include "ui/word_highlight_core.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

using namespace hoverdict;
using namespace hoverdict::test_ocr;

namespace {

HighlightedText makeHighlightedSpan(const std::string& text, const std::string& target) {
    HighlightedText ht{ text, {} };
    const size_t pos = text.find(target);
    if (pos != std::string::npos) ht.highlights.push_back({ pos, target.size() });
    return ht;
}

} // namespace

void testWordLocatorSyntheticAndRefinementInvariants() {
    // 1. Cross-platform shouldRefineHighlightRectForCorrection table (Latin + CJK + cross-script)
    {
        const RectI box{ 1410, 1213, 1474, 1232 };
        struct RefineCase { const char* ocrWord; const char* corrected; RectI rect; bool prov; bool expected; };
        const RefineCase cases[] = {
            { "Autogef", "Autogefühl", box, false, true },   { "Autogefü", "Autogefühl", box, false, true },
            { "Autogefüh", "Autogefühl", box, false, true }, { "Autogef訃", "Autogefühl", box, false, true },
            { "Proten", "Protenix", box, false, true },      { "facilitat", "facilitating", box, false, true },
            { "ififiPr", "Protenix", box, false, true },     { "神", "神经网络", box, true, true },
            { "神经", "神经网络", box, false, true },         { "神经网络建模", "神经网络", box, false, true },
            { "machine", "machine learning", box, false, true }, { "Autogef", "Autogefühl", RectI{}, false, true },
            { "YKpaiH1", "України", box, false, true },      { "ueHT", "Президент", box, false, true },
            { "BOJIOA", "Володимир", box, false, true },     { "ISj", "الذكاء", box, false, true },
            { "oH", "한국어", box, false, true },             { "EOvIKo", "Εθνικό", box, false, true },
            { "reader", "render", box, false, false },       { "cozumleme", "çözümleme", box, false, false },
            { "闫", "闻", box, true, false },                { "protenIx", "Protenix", box, false, false },
            { "Autogefühl", "Autogefühl", box, false, false },
        };
        for (const auto& tc : cases) {
            EXPECT_EQ(shouldRefineHighlightRectForCorrection(tc.ocrWord, tc.corrected, tc.rect, tc.prov), tc.expected);
        }
    }

    // 2. refineOcrWordRectToInk: tight ink trimming + sub-token slicing inside mixed CJK+Latin OCR box
    {
        CapturedImage padImg;
        padImg.screenX = 100; padImg.screenY = 200; padImg.width = 320; padImg.height = 80; padImg.dpi = 96;
        padImg.bgra.assign(static_cast<size_t>(padImg.width) * padImg.height * 4, 255);
        fillBoxBgra(padImg, 0, 0, padImg.width, padImg.height, 250, 250, 252);
        auto padSpans = drawRealisticLine(padImg, 30, 26, 18, 18, 20, 22, 26, 250, 250, 252, "The Protenix model");
        const RectI padProt = unionSpans(padSpans, 3, 10);

        OcrHit bloated;
        bloated.found = true; bloated.word = bloated.rawToken = "Protenix";
        bloated.wordRect = { padProt.left - 6, padProt.top - 7, padProt.right + 6, padProt.bottom + 7 };
        RectI rTight = refineOcrWordRectToInk(padImg, bloated);
        EXPECT_TRUE(std::abs(rTight.left - padProt.left) <= 2 && std::abs(rTight.right - padProt.right) <= 2);
        EXPECT_TRUE(std::abs(rTight.top - padProt.top) <= 2 && std::abs(rTight.bottom - padProt.bottom) <= 2);

        CapturedImage img;
        img.screenX = 100; img.screenY = 200; img.width = 320; img.height = 80; img.dpi = 96;
        img.bgra.assign(static_cast<size_t>(img.width) * img.height * 4, 255);
        fillBoxBgra(img, 0, 0, img.width, img.height, 250, 250, 252);
        auto spans = drawRealisticLine(img, 30, 26, 18, 6, 20, 22, 26, 250, 250, 252, "源的Protenix之上");
        const RectI trueProt = unionSpans(spans, 2, 9), fullBox = unionSpans(spans, 0, 11);

        OcrHit subHit;
        subHit.found = true; subHit.word = "Protenix"; subHit.rawToken = "源的Protenix之上";
        subHit.wordRect = trueProt; subHit.lineWords = { { "源的Protenix之上", fullBox } };
        RectI rSliced = refineOcrWordRectToInk(img, subHit);
        EXPECT_TRUE(std::abs(rSliced.left - trueProt.left) <= 3 && std::abs(rSliced.right - trueProt.right) <= 3);
    }

    // 3. 1px-bordered "Play" button and blank-image allowSyntheticFallback false/true
    {
        CapturedImage btn;
        btn.screenX = 50; btn.screenY = 50; btn.width = 240; btn.height = 100; btn.dpi = 96;
        btn.bgra.assign(static_cast<size_t>(btn.width) * btn.height * 4, 255);
        fillBoxBgra(btn, 0, 0, 240, 100, 18, 22, 30);
        fillBoxBgra(btn, 60, 28, 176, 72, 240, 244, 250);
        fillBoxBgra(btn, 62, 30, 174, 70, 32, 102, 224);
        for (int x = 92; x < 142; x += 7) fillBoxBgra(btn, x, 42, x + 5, 58, 255, 255, 255);
        btn.cursorX = btn.screenX + 115; btn.cursorY = btn.screenY + 50;
        RectI rPlay = locateWordRectAtCursor(btn, "Play");
        EXPECT_TRUE(!rPlay.empty() && rPlay.left >= btn.screenX + 88 && rPlay.right <= btn.screenX + 146);

        CapturedImage blank;
        blank.screenX = 100; blank.screenY = 100; blank.dpi = 96; blank.width = 200; blank.height = 100;
        blank.cursorX = 180; blank.cursorY = 140;
        blank.bgra.assign(static_cast<size_t>(blank.width) * blank.height * 4, 240);
        WordLocateHint noSynth; noSynth.allowSyntheticFallback = false;
        EXPECT_TRUE(locateWordRectAtCursor(blank, "hello", noSynth).empty());
        RectI synth = locateWordRectAtCursor(blank, "hello");
        EXPECT_TRUE(!synth.empty() && synth.contains(blank.cursorX, blank.cursorY));
    }

    // 4. Unspaced CJK+Latin "油管百万博主Autogefühl的主持人Thomas试驾理想L8" across 5 degradation modes
    {
        const std::string lineStr = "油管百万博主Autogefühl的主持人Thomas试驾理想L8";
        CapturedImage img;
        img.screenX = 1300; img.screenY = 1180; img.width = 560; img.height = 110; img.dpi = 96;
        img.bgra.assign(static_cast<size_t>(img.width) * img.height * 4, 255);
        fillBoxBgra(img, 0, 0, img.width, img.height, 250, 250, 252);
        drawRealisticLine(img, 20, 14, 18, 5, 22, 24, 28, 250, 250, 252, "Previous dense line directly above target");
        auto spans = drawRealisticLine(img, 20, 38, 18, 5, 18, 20, 24, 250, 250, 252, lineStr);
        drawRealisticLine(img, 20, 62, 18, 5, 22, 24, 28, 250, 250, 252, "Following dense line directly below target");

        const RectI trueAutogef = unionSpans(spans, 6, 12), trueUhl = unionSpans(spans, 13, 15);
        const RectI trueFull = unionSpans(spans, 6, 15), boxZhu = spans[5].screenRect, boxDe = spans[16].screenRect;
        img.cursorX = (trueAutogef.left + trueAutogef.right) / 2 + 8;
        img.cursorY = (trueAutogef.top + trueAutogef.bottom) / 2;

        OcrLineBox ocrLine;
        ocrLine.text = lineStr;
        for (size_t i = 0; i <= 5; ++i) ocrLine.words.push_back({ spans[i].text, spans[i].screenRect });
        ocrLine.words.push_back({ "Autogef", trueAutogef });
        ocrLine.words.push_back({ "訃", unionSpans(spans, 13, 14) });
        ocrLine.words.push_back({ "《", spans[15].screenRect });
        for (size_t i = 16; i <= 19; ++i) ocrLine.words.push_back({ spans[i].text, spans[i].screenRect });
        ocrLine.words.push_back({ "Thomas", unionSpans(spans, 20, 25) });
        ocrLine.screenRect = unionSpans(spans, 0, spans.size() - 1);

        OcrHit hit = extractHoveredWordAndSentence({ ocrLine }, img.cursorX, img.cursorY, 96, nullptr, { { "en", "zh" } });
        EXPECT_TRUE(hit.found && hit.word == "Autogef");

        WordLocateHint hintFull;
        hintFull.knownCharRect = hit.wordRect; hintFull.knownText = hit.word; hintFull.lineWords = hit.lineWords;
        attachSentenceContextToLocateHint(makeHighlightedSpan(lineStr, "Autogefühl"), "Autogefühl", hintFull);
        hintFull.allowSyntheticFallback = false;

        RectI rA = locateWordRectAtCursor(img, "Autogefühl", hintFull);
        EXPECT_TRUE(!rA.empty() && std::abs(rA.left - trueFull.left) <= 3 && std::abs(rA.right - trueFull.right) <= 3);
        EXPECT_TRUE(rA.left >= boxZhu.right - 1 && rA.right <= boxDe.left + 1);
        EXPECT_TRUE(rA.top >= trueFull.top - 2 && rA.bottom <= trueFull.bottom + 2);

        WordLocateHint hintAnchor;
        hintAnchor.knownCharRect = trueAutogef; hintAnchor.knownText = "Autogef"; hintAnchor.allowSyntheticFallback = false;
        RectI rB = locateWordRectAtCursor(img, "Autogefühl", hintAnchor);
        EXPECT_TRUE(!rB.empty() && std::abs(rB.left - trueFull.left) <= 3 && std::abs(rB.right - trueFull.right) <= 5);
        EXPECT_TRUE(rB.right > trueAutogef.right + (trueUhl.width() / 2) && rB.right <= boxDe.left + 2);

        WordLocateHint hintFakeDe = hintFull;
        hintFakeDe.lineWords[7].text = "的";
        RectI rC = locateWordRectAtCursor(img, "Autogefühl", hintFakeDe);
        EXPECT_TRUE(!rC.empty() && std::abs(rC.left - trueFull.left) <= 3 && std::abs(rC.right - trueFull.right) <= 3);

        WordLocateHint hintMerged = hintFull;
        hintMerged.lineWords.erase(hintMerged.lineWords.begin() + 8);
        hintMerged.lineWords[8] = { "《的", unionSpans(spans, 15, 16) };
        RectI rD = locateWordRectAtCursor(img, "Autogefühl", hintMerged);
        EXPECT_TRUE(!rD.empty() && std::abs(rD.left - trueFull.left) <= 3 && std::abs(rD.right - trueFull.right) <= 5);

        WordLocateHint hintNone; hintNone.allowSyntheticFallback = false;
        RectI rE = locateWordRectAtCursor(img, "Autogefühl", hintNone);
        EXPECT_TRUE(!rE.empty() && rE.width() >= trueFull.width() * 65 / 100 && rE.width() <= trueFull.width() * 145 / 100);
    }

    // 5. Tight 5px English spaces ("facilitating") + 2nd-occurrence "dog" disambiguation
    {
        CapturedImage img;
        img.screenX = 200; img.screenY = 300; img.width = 420; img.height = 90; img.dpi = 96;
        img.bgra.assign(static_cast<size_t>(img.width) * img.height * 4, 255);
        fillBoxBgra(img, 0, 0, img.width, img.height, 248, 250, 252);
        auto sp = drawRealisticLine(img, 24, 34, 16, 5, 20, 24, 30, 248, 250, 252, "Tools facilitating rapid learning.");
        const RectI rTools = unionSpans(sp, 0, 4), rFacil = unionSpans(sp, 5, 9), rFull = unionSpans(sp, 5, 16);
        const RectI rSuf = unionSpans(sp, 11, 16), rRapid = unionSpans(sp, 17, 21);

        img.cursorX = (rFull.left + rFull.right) / 2; img.cursorY = (rFull.top + rFull.bottom) / 2;
        RectI rVis = locateWordRectAtCursor(img, "facilitating");
        EXPECT_TRUE(!rVis.empty() && std::abs(rVis.left - rFull.left) <= 2 && std::abs(rVis.right - rFull.right) <= 2);

        WordLocateHint hPref; hPref.knownCharRect = rFacil; hPref.knownText = "facil"; hPref.allowSyntheticFallback = false;
        img.cursorX = (rFacil.left + rFacil.right) / 2;
        RectI rP = locateWordRectAtCursor(img, "facilitating", hPref);
        EXPECT_TRUE(!rP.empty() && std::abs(rP.left - rFull.left) <= 2 && std::abs(rP.right - rFull.right) <= 3);

        WordLocateHint hSuf; hSuf.knownCharRect = rSuf; hSuf.knownText = "tating"; hSuf.allowSyntheticFallback = false;
        img.cursorX = (rSuf.left + rSuf.right) / 2;
        RectI rS = locateWordRectAtCursor(img, "facilitating", hSuf);
        EXPECT_TRUE(!rS.empty() && std::abs(rS.left - rFull.left) <= 3 && std::abs(rS.right - rFull.right) <= 2);

        WordLocateHint hSplit; hSplit.knownCharRect = rFacil; hSplit.knownText = "facil";
        hSplit.lineWords = { { "Tools", rTools }, { "facil", rFacil }, { "itating", unionSpans(sp, 10, 16) }, { "rapid", rRapid } };
        img.cursorX = (rFacil.left + rFacil.right) / 2;
        RectI rSp = locateWordRectAtCursor(img, "facilitating", hSplit);
        EXPECT_TRUE(!rSp.empty() && std::abs(rSp.left - rFull.left) <= 2 && std::abs(rSp.right - rFull.right) <= 2);

        CapturedImage dImg;
        dImg.screenX = 100; dImg.screenY = 100; dImg.width = 440; dImg.height = 80; dImg.dpi = 96;
        dImg.bgra.assign(static_cast<size_t>(dImg.width) * dImg.height * 4, 250);
        auto dsp = drawRealisticLine(dImg, 20, 30, 16, 5, 20, 20, 24, 250, 250, 250, "The dog near the dog saw the dog.");
        const RectI dog1 = unionSpans(dsp, 3, 5), dog2 = unionSpans(dsp, 13, 15), do2 = unionSpans(dsp, 13, 14), dog3 = unionSpans(dsp, 22, 24);
        dImg.cursorX = (do2.left + do2.right) / 2; dImg.cursorY = (do2.top + do2.bottom) / 2;
        WordLocateHint hRep; hRep.knownCharRect = do2; hRep.knownText = "do";
        hRep.leftContext = "The dog near the "; hRep.rightContext = " saw the dog.";
        hRep.lineWords = {
            { "The", unionSpans(dsp, 0, 2) }, { "dog", dog1 }, { "near", unionSpans(dsp, 6, 9) },
            { "the", unionSpans(dsp, 10, 12) }, { "do", do2 }, { "g", dsp[15].screenRect },
            { "saw", unionSpans(dsp, 16, 18) }, { "the", unionSpans(dsp, 19, 21) }, { "dog.", unionSpans(dsp, 22, 25) }
        };
        RectI rDog = locateWordRectAtCursor(dImg, "dog", hRep);
        EXPECT_TRUE(!rDog.empty() && std::abs(rDog.left - dog2.left) <= 2 && std::abs(rDog.right - dog2.right) <= 2);
        EXPECT_TRUE(rDog.left > dog1.right + 10 && rDog.right < dog3.left - 10);
    }

    // 6. CJK "神经网络" expand/shrink/garbled-middle/anchoredSubChar, dark Retina 2x "Protenix", and "machine learning"
    {
        CapturedImage img;
        img.screenX = 50; img.screenY = 50; img.width = 340; img.height = 80; img.dpi = 96;
        img.bgra.assign(static_cast<size_t>(img.width) * img.height * 4, 248);
        auto sp = drawRealisticLine(img, 24, 28, 18, 5, 22, 24, 28, 248, 248, 248, "在神经网络建模中");
        const RectI rPre = unionSpans(sp, 1, 2), rTarget = unionSpans(sp, 1, 4), rOver = unionSpans(sp, 1, 6);

        img.cursorX = (rPre.left + rPre.right) / 2; img.cursorY = (rPre.top + rPre.bottom) / 2;
        WordLocateHint hExp; hExp.knownCharRect = rPre; hExp.knownText = "神经"; hExp.allowSyntheticFallback = false;
        RectI rExp = locateWordRectAtCursor(img, "神经网络", hExp);
        EXPECT_TRUE(!rExp.empty() && std::abs(rExp.left - rTarget.left) <= 3 && std::abs(rExp.right - rTarget.right) <= 4);

        img.cursorX = (rTarget.left + rTarget.right) / 2;
        WordLocateHint hShr; hShr.knownCharRect = rOver; hShr.knownText = "神经网络建模"; hShr.allowSyntheticFallback = false;
        RectI rShr = locateWordRectAtCursor(img, "神经网络", hShr);
        EXPECT_TRUE(!rShr.empty() && std::abs(rShr.left - rTarget.left) <= 3 && std::abs(rShr.right - rTarget.right) <= 4);

        WordLocateHint hSub; hSub.knownCharRect = sp[2].screenRect; hSub.anchoredSubChar = "经"; hSub.allowSyntheticFallback = false;
        img.cursorX = (sp[2].screenRect.left + sp[2].screenRect.right) / 2;
        RectI rSub = locateWordRectAtCursor(img, "神经网络", hSub);
        EXPECT_TRUE(!rSub.empty() && std::abs(rSub.left - rTarget.left) <= 4 && std::abs(rSub.right - rTarget.right) <= 4);

        WordLocateHint hGarb; hGarb.knownCharRect = sp[1].screenRect; hGarb.knownText = "神";
        hGarb.leftContext = "在"; hGarb.rightContext = "建模中";
        for (size_t i = 0; i < sp.size(); ++i) hGarb.lineWords.push_back({ (i == 3) ? "冈" : sp[i].text, sp[i].screenRect });
        img.cursorX = (sp[1].screenRect.left + sp[1].screenRect.right) / 2;
        RectI rGarb = locateWordRectAtCursor(img, "神经网络", hGarb);
        EXPECT_TRUE(!rGarb.empty() && std::abs(rGarb.left - rTarget.left) <= 3 && std::abs(rGarb.right - rTarget.right) <= 3);

        CapturedImage ret;
        ret.screenX = 100; ret.screenY = 200; ret.dpi = 96; ret.pixelScale = 2.0f; ret.width = 560; ret.height = 140;
        ret.bgra.assign(static_cast<size_t>(ret.width) * ret.height * 4, 255);
        fillBoxBgra(ret, 0, 0, ret.width, ret.height, 16, 18, 24);
        auto rsp = drawRealisticLine(ret, 24, 26, 16, 5, 236, 240, 248, 16, 18, 24, "源的Protenix之上。");
        const RectI rProt = unionSpans(rsp, 2, 9), rPr = unionSpans(rsp, 2, 6);
        ret.cursorX = (rPr.left + rPr.right) / 2; ret.cursorY = (rPr.top + rPr.bottom) / 2;
        WordLocateHint hRet; hRet.knownCharRect = rPr; hRet.knownText = "Prote"; hRet.allowSyntheticFallback = false;
        RectI rOut = locateWordRectAtCursor(ret, "Protenix", hRet);
        EXPECT_TRUE(!rOut.empty() && std::abs(rOut.left - rProt.left) <= 3 && std::abs(rOut.right - rProt.right) <= 4);

        CapturedImage mImg;
        mImg.width = 420; mImg.height = 80; mImg.dpi = 96;
        mImg.bgra.assign(static_cast<size_t>(mImg.width) * mImg.height * 4, 250);
        auto msp = drawRealisticLine(mImg, 20, 30, 16, 6, 22, 24, 28, 250, 250, 250, "Deep machine learning models work.");
        const RectI rMach = unionSpans(msp, 4, 10), rPhrase = unionSpans(msp, 4, 18);
        mImg.cursorX = (rMach.left + rMach.right) / 2; mImg.cursorY = (rMach.top + rMach.bottom) / 2;
        WordLocateHint hPhr; hPhr.knownCharRect = rMach; hPhr.knownText = "machine";
        hPhr.lineWords = { { "Deep", unionSpans(msp, 0, 3) }, { "machine", rMach }, { "learning", unionSpans(msp, 11, 18) }, { "models", unionSpans(msp, 19, 24) } };
        RectI rPhr = locateWordRectAtCursor(mImg, "machine learning", hPhr);
        EXPECT_TRUE(!rPhr.empty() && std::abs(rPhr.left - rPhrase.left) <= 2 && std::abs(rPhr.right - rPhrase.right) <= 2);
    }

    // 7. Cyrillic "Президент України" 4px П-р kerning gap, "/" exclusion, and Retina 2x stroked glyphs
    {
        CapturedImage img;
        img.screenX = 1500; img.screenY = 1500; img.width = 420; img.height = 90; img.dpi = 144; img.pixelScale = 1.0f;
        img.bgra.assign(static_cast<size_t>(img.width) * img.height * 4, 255);
        const int yTop = 30, yBot = 51;
        fillBoxBgra(img, 20, yTop, 27, yBot, 20, 24, 30);
        fillBoxBgra(img, 36, yTop, 48, yBot, 20, 24, 30);
        const int presRuns[][2] = { {52,62}, {64,73}, {76,84}, {87,96}, {98,109}, {112,120}, {123,132}, {135,142} };
        for (const auto& r : presRuns) fillBoxBgra(img, r[0], yTop + 4, r[1] + 1, yBot, 20, 24, 30);
        const int ukrRuns[][2] = { {149,160}, {163,171}, {174,183}, {186,195}, {198,202}, {205,214}, {217,226} };
        for (const auto& r : ukrRuns) fillBoxBgra(img, r[0], yTop, r[1] + 1, yBot, 20, 24, 30);

        const RectI truePres{ img.screenX + 36, img.screenY + yTop, img.screenX + 143, img.screenY + yBot };
        const RectI trueUkr{ img.screenX + 149, img.screenY + yTop, img.screenX + 227, img.screenY + yBot };
        img.cursorX = img.screenX + 115; img.cursorY = img.screenY + 40;

        RectI rVis = locateWordRectAtCursor(img, "Президент");
        EXPECT_TRUE(!rVis.empty() && std::abs(rVis.left - truePres.left) <= 2 && std::abs(rVis.right - truePres.right) <= 2);

        WordLocateHint hCross;
        hCross.knownCharRect = { img.screenX + 98, img.screenY + yTop + 4, img.screenX + 143, img.screenY + yBot - 4 };
        hCross.knownText = "ueHT"; hCross.allowSyntheticFallback = false;
        RectI rCross = locateWordRectAtCursor(img, "Президент", hCross);
        EXPECT_TRUE(!rCross.empty() && std::abs(rCross.left - truePres.left) <= 2 && std::abs(rCross.top - truePres.top) <= 2);

        WordLocateHint hSlash = hCross;
        hSlash.leftContext = "Ukraine / "; hSlash.rightContext = " України";
        hSlash.lineWords = {
            { "Ukraine", { img.screenX + 2, img.screenY + yTop, img.screenX + 12, img.screenY + yBot } },
            { "/",       { img.screenX + 20, img.screenY + yTop, img.screenX + 27, img.screenY + yBot } },
            { "npe3'.ueHT", truePres }, { "України", trueUkr }
        };
        RectI rSlash = locateWordRectAtCursor(img, "Президент", hSlash);
        EXPECT_TRUE(!rSlash.empty() && std::abs(rSlash.left - truePres.left) <= 2 && std::abs(rSlash.right - truePres.right) <= 2);

        CapturedImage retImg;
        retImg.screenX = 800; retImg.screenY = 600; retImg.width = 760; retImg.height = 180; retImg.dpi = 96; retImg.pixelScale = 2.0f;
        retImg.bgra.assign(static_cast<size_t>(retImg.width) * retImg.height * 4, 255);
        auto drawStroked = [&](int gl, int gt, int gr, int gb) {
            fillBoxBgra(retImg, gl, gt, gl + 4, gb, 20, 24, 30);
            fillBoxBgra(retImg, gr - 4, gt, gr, gb, 20, 24, 30);
            fillBoxBgra(retImg, gl, gt, gr, gt + 4, 20, 24, 30);
            fillBoxBgra(retImg, gl, gb - 4, gr, gb, 20, 24, 30);
        };
        drawStroked(72, 60, 96, 102);
        for (const auto& r : presRuns) drawStroked(r[0] * 2, 68, (r[1] + 1) * 2, 102);
        for (const auto& r : ukrRuns) drawStroked(r[0] * 2 + 2, 60, (r[1] + 1) * 2 + 2, 102);
        for (int gx = 40; gx < 480; gx += 22) { drawStroked(gx, 20, gx + 14, 50); drawStroked(gx, 112, gx + 14, 142); }
        retImg.cursorX = retImg.screenX + 115; retImg.cursorY = retImg.screenY + 40;
        RectI rRet = locateWordRectAtCursor(retImg, "Президент");
        EXPECT_TRUE(!rRet.empty() && std::abs(rRet.left - (retImg.screenX + 36)) <= 2 && std::abs(rRet.right - (retImg.screenX + 143)) <= 2);
        EXPECT_TRUE(rRet.top >= retImg.screenY + 28 && rRet.bottom <= retImg.screenY + 53);
    }
}

void testWordLocatorMultilingualClearTypeInvariants() {
#ifdef _WIN32
    struct TargetCheck { size_t wordIdx; std::string utf8; int trimRightPx = 0; };
    struct ClearTypeLocatorCase {
        const char* tag; const wchar_t* font; int px; int weight; bool italic; uint32_t dpi;
        COLORREF bg; COLORREF fg; bool rtl; int tol;
        std::vector<std::wstring> words; std::vector<TargetCheck> checks;
    };

    const ClearTypeLocatorCase table[] = {
        { "UK-100L", L"Segoe UI", 16, FW_NORMAL, false, 96,  RGB(255,255,255), RGB(15,20,25), false, 5,
          { L"Volodymyr", L"Zelenskyy", L"/", L"Володимир", L"Зеленський" }, { { 3, "Володимир" }, { 4, "Зеленський" } } },
        { "UK-150B", L"Segoe UI", 21, FW_BOLD,   false, 144, RGB(255,255,255), RGB(15,20,25), false, 5,
          { L"President", L"of", L"Ukraine", L"/", L"Президент", L"України" }, { { 4, "Президент" }, { 5, "України" } } },
        { "UK-150D", L"Segoe UI", 21, FW_NORMAL, false, 144, RGB(20,24,32),    RGB(235,238,242), false, 5,
          { L"Volodymyr", L"Zelenskyy", L"/", L"Володимир", L"Зеленський" }, { { 3, "Володимир" }, { 4, "Зеленський" } } },
        { "UK-200D", L"Arial",    24, FW_BOLD,   false, 192, RGB(15,18,24),    RGB(240,242,245), false, 6,
          { L"President", L"of", L"Ukraine", L"/", L"Президент", L"України" }, { { 4, "Президент" }, { 5, "України" } } },
        { "UK-18I",  L"Segoe UI", 18, FW_NORMAL, true,  96,  RGB(250,250,252), RGB(20,24,30), false, 5,
          { L"President", L"of", L"Ukraine", L"/", L"Президент", L"України" }, { { 4, "Президент" }, { 5, "України" } } },
        { "RU",      L"Segoe UI", 18, FW_NORMAL, false, 96,  RGB(255,255,255), RGB(20,24,30), false, 5,
          { L"Современное", L"программирование", L"меняет", L"государство." },
          { { 0, "Современное" }, { 1, "программирование" }, { 2, "меняет" }, { 3, "государство", 4 } } },
        { "EN-13",   L"Segoe UI", 13, FW_NORMAL, false, 96,  RGB(255,255,255), RGB(20,24,30), false, 5,
          { L"This", L"well-off", L"non-interactive", L"overlay." }, { { 1, "well-off" }, { 2, "non-interactive" } } },
        { "EN-21B",  L"Segoe UI", 21, FW_BOLD,   false, 144, RGB(255,255,255), RGB(20,24,30), false, 5,
          { L"This", L"well-off", L"non-interactive", L"overlay." }, { { 1, "well-off" }, { 2, "non-interactive" } } },
        { "DE",      L"Segoe UI", 17, FW_NORMAL, false, 96,  RGB(255,255,255), RGB(20,24,30), false, 5,
          { L"Überraschung", L"und", L"Fußball", L"auf", L"Straße" }, { { 0, "Überraschung" }, { 2, "Fußball" } } },
        { "FR",      L"Segoe UI", 17, FW_NORMAL, false, 96,  RGB(255,255,255), RGB(20,24,30), false, 5,
          { L"L'intelligence", L"artificielle", L"révolutionne", L"l'économie" }, { { 1, "artificielle" }, { 2, "révolutionne" } } },
        { "ES",      L"Segoe UI", 17, FW_NORMAL, false, 96,  RGB(255,255,255), RGB(20,24,30), false, 5,
          { L"La", L"programación", L"científica", L"rápidamente" }, { { 1, "programación" }, { 3, "rápidamente" } } },
        { "TR",      L"Segoe UI", 17, FW_NORMAL, false, 96,  RGB(255,255,255), RGB(20,24,30), false, 5,
          { L"Modern", L"yapay", L"algoritmaları", L"hızla", L"çözümleyebilir" }, { { 2, "algoritmaları" }, { 4, "çözümleyebilir" } } },
        { "PL",      L"Segoe UI", 17, FW_NORMAL, false, 96,  RGB(255,255,255), RGB(20,24,30), false, 5,
          { L"Łatwo", L"zauważyć", L"mały", L"błąd" }, { { 0, "Łatwo" }, { 1, "zauważyć" } } },
        { "VI",      L"Segoe UI", 17, FW_NORMAL, false, 96,  RGB(255,255,255), RGB(20,24,30), false, 5,
          { L"Trí", L"tuệ", L"nhân", L"tạo", L"thay", L"đổi" }, { { 1, "tuệ" }, { 5, "đổi" } } },
        { "GR",      L"Segoe UI", 18, FW_NORMAL, false, 96,  RGB(24,28,36),    RGB(236,240,248), false, 5,
          { L"Η", L"τεχνητή", L"νοημοσύνη", L"αλλάζει", L"κόσμο" },
          { { 1, "τεχνητή" }, { 2, "νοημοσύνη" }, { 3, "αλλάζει" }, { 4, "κόσμο" } } },
        { "KO-96",   L"Malgun Gothic", 16, FW_NORMAL, false, 96,  RGB(255,255,255), RGB(20,24,30), false, 5,
          { L"현대", L"인공지능", L"알고리즘을", L"분석합니다" },
          { { 0, "현대" }, { 1, "인공지능" }, { 2, "알고리즘을" }, { 3, "분석합니다" } } },
        { "KO-144",  L"Malgun Gothic", 22, FW_NORMAL, false, 144, RGB(255,255,255), RGB(20,24,30), false, 6,
          { L"현대", L"인공지능", L"알고리즘을", L"분석합니다" }, { { 1, "인공지능" }, { 2, "알고리즘을" } } },
        { "AR-Segoe",L"Segoe UI", 20, FW_NORMAL, false, 96,  RGB(255,255,255), RGB(20,24,30), true,  6,
          { L"الذكاء", L"الاصطناعي", L"يغير", L"العالم" },
          { { 0, "الذكاء" }, { 1, "الاصطناعي" }, { 2, "يغير" }, { 3, "العالم" } } },
        { "AR-Arial",L"Arial",    20, FW_NORMAL, false, 96,  RGB(255,255,255), RGB(20,24,30), true,  6,
          { L"الذكاء", L"الاصطناعي", L"يغير", L"العالم" }, { { 0, "الذكاء" }, { 1, "الاصطناعي" } } },
        { "HE-RTL",  L"Segoe UI", 18, FW_NORMAL, false, 96,  RGB(255,255,255), RGB(20,24,30), true,  5,
          { L"בינה", L"מלאכותית", L"משנה", L"העולם" },
          { { 0, "בינה" }, { 1, "מלאכותית" }, { 2, "משנה" }, { 3, "העולם" } } },
        { "HI",      L"Nirmala UI", 20, FW_NORMAL, false, 96, RGB(255,255,255), RGB(20,24,30), false, 6,
          { L"आधुनिक", L"कृत्रिम", L"दुनिया", L"बदलती" },
          { { 0, "आधुनिक" }, { 1, "कृत्रिम" }, { 2, "दुनिया" }, { 3, "बदलती" } } },
        { "SOLO-RU", L"Segoe UI", 18, FW_NORMAL, false, 96,  RGB(255,255,255), RGB(20,24,30), false, 6, { L"меняет" }, { { 0, "меняет" } } },
        { "SOLO-UK", L"Segoe UI", 18, FW_NORMAL, false, 96,  RGB(255,255,255), RGB(20,24,30), false, 6, { L"слово" }, { { 0, "слово" } } },
        { "SOLO-EN", L"Segoe UI", 16, FW_NORMAL, false, 96,  RGB(255,255,255), RGB(20,24,30), false, 6, { L"common" }, { { 0, "common" } } },
        { "SOLO-HE", L"Segoe UI", 18, FW_NORMAL, false, 96,  RGB(255,255,255), RGB(20,24,30), true,  6, { L"משנה" }, { { 0, "משנה" } } },
        { "SOLO-AR", L"Segoe UI", 20, FW_NORMAL, false, 96,  RGB(255,255,255), RGB(20,24,30), true,  6, { L"الاصطناعي" }, { { 0, "الاصطناعي" } } },
        { "SOLO-KO", L"Malgun Gothic", 18, FW_NORMAL, false, 96, RGB(255,255,255), RGB(20,24,30), false, 6, { L"인공지능" }, { { 0, "인공지능" } } },
        { "1CHAR",   L"Segoe UI", 18, FW_NORMAL, false, 96,  RGB(255,255,255), RGB(20,24,30), false, 4,
          { L"мир", L"и", L"в", L"a", L"model" }, { { 1, "и" }, { 2, "в" }, { 3, "a" } } },
        { "MIX-KO",  L"Malgun Gothic", 18, FW_NORMAL, false, 96, RGB(255,255,255), RGB(20,24,30), false, 5,
          { L"Python", L"한국어", L"모델" }, { { 0, "Python" }, { 1, "한국어" }, { 2, "모델" } } },
    };

    for (const auto& c : table) {
        CapturedImage img;
        std::vector<RectI> rects;
        EXPECT_TRUE(renderRealFontWordsWin(c.font, c.px, c.weight, c.italic, c.dpi, c.bg, c.fg, c.words, L" ", img, rects, c.rtl));
        for (const auto& chk : c.checks) {
            RectI truth = rects[chk.wordIdx];
            truth.right -= chk.trimRightPx;
            verifyWordAtPositions(c.tag, img, chk.utf8, truth, c.tol);
        }
        if (std::string(c.tag) == "UK-100L") {
            WordLocateHint hBoj;
            hBoj.knownCharRect = { rects[3].left, rects[3].top + 2, rects[3].left + rects[3].width() * 52 / 100, rects[3].bottom - 2 };
            hBoj.knownText = "BOJIOA";
            verifyWordAtPositions("UK-BOJIOA-hint", img, "Володимир", rects[3], c.tol, hBoj);
        } else if (std::string(c.tag) == "UK-150B") {
            WordLocateHint hUeht;
            hUeht.knownCharRect = { rects[4].left + rects[4].width() * 55 / 100, rects[4].top + 2, rects[4].right, rects[4].bottom - 2 };
            hUeht.knownText = "ueHT";
            verifyWordAtPositions("UK-ueHT-hint", img, "Президент", rects[4], c.tol, hUeht);
        }
    }

    CapturedImage thImg;
    std::vector<RectI> thRects;
    EXPECT_TRUE(renderRealFontWordsWin(L"Leelawadee UI", 20, FW_NORMAL, false, 96, RGB(255,255,255), RGB(20,24,30),
                                       { L"ความต่างของแต่ล่ะ", L"เชื้อชาติ", L"สุดๆ" }, L"", thImg, thRects));
    const RectI rThai = thRects[1];
    thImg.cursorX = (rThai.left + rThai.right) / 2; thImg.cursorY = (rThai.top + rThai.bottom) / 2;
    WordLocateHint hTh; hTh.allowSyntheticFallback = false;
    RectI gotTh = locateWordRectAtCursor(thImg, "เชื้อชาติ", hTh);
    EXPECT_TRUE(!gotTh.empty() && gotTh.width() >= rThai.width() * 60 / 100 && gotTh.width() <= rThai.width() * 145 / 100);

    struct MultiFontCase { const wchar_t* font; const wchar_t* cjkFont; int px; uint32_t dpi; COLORREF bg; COLORREF fg; };
    const MultiFontCase mfCases[] = {
        { L"Microsoft YaHei UI", L"",             16, 96,  RGB(255,255,255), RGB(15,20,25) },
        { L"Microsoft YaHei UI", L"",             22, 144, RGB(0,0,0),       RGB(231,233,234) },
        { L"Segoe UI",           L"",             18, 96,  RGB(24,28,36),    RGB(236,240,248) },
        { L"Segoe UI",           L"MS UI Gothic", 18, 96,  RGB(24,28,36),    RGB(236,240,248) },
        { L"Segoe UI",           L"SimSun",       18, 96,  RGB(24,28,36),    RGB(236,240,248) },
        { L"Arial",              L"SimSun",       22, 144, RGB(0,0,0),       RGB(231,233,234) },
    };
    for (const auto& fc : mfCases) {
        CapturedImage img;
        std::vector<RectI> segs;
        const bool ok = renderRealFontLineWin(
            fc.font, fc.px, fc.dpi, fc.bg, fc.fg,
            { L"油管百万博主", L"Autogef", L"\x00FChl", L"的主持人", L"Thomas试驾理想L8" }, img, segs, fc.cjkFont);
        if (!ok || segs.size() != 5) continue;
        const RectI rOcr = segs[1], rTail = segs[2], rPost = segs[3];
        const RectI rTrue{ rOcr.left, std::min(rOcr.top, rTail.top), rTail.right, std::max(rOcr.bottom, rTail.bottom) };
        img.cursorX = (rOcr.left + rOcr.right) / 2; img.cursorY = (rOcr.top + rOcr.bottom) / 2;

        WordLocateHint hFull;
        hFull.knownCharRect = rOcr; hFull.knownText = "Autogef";
        hFull.leftContext = "油管百万博主"; hFull.rightContext = "的主持人Thomas";
        hFull.lineWords = { { "油管百万博主", segs[0] }, { "Autogef", rOcr }, { "訃《", rTail }, { "的主持人", rPost }, { "Thomas", segs[4] } };
        hFull.allowSyntheticFallback = false;
        RectI rA = locateWordRectAtCursor(img, "Autogefühl", hFull);
        EXPECT_TRUE(!rA.empty() && std::abs(rA.left - rTrue.left) <= 5 && std::abs(rA.right - rTrue.right) <= 5);

        WordLocateHint hAnch; hAnch.knownCharRect = rOcr; hAnch.knownText = "Autogef"; hAnch.allowSyntheticFallback = false;
        RectI rB = locateWordRectAtCursor(img, "Autogefühl", hAnch);
        EXPECT_TRUE(!rB.empty() && std::abs(rB.left - rTrue.left) <= 5 && std::abs(rB.right - rTrue.right) <= 7);

        img.cursorX = (rTrue.left + rTrue.right) / 2;
        WordLocateHint hNone; hNone.allowSyntheticFallback = false;
        RectI rC = locateWordRectAtCursor(img, "Autogefühl", hNone);
        EXPECT_TRUE(!rC.empty() && rC.width() >= rTrue.width() * 65 / 100 && rC.width() <= rTrue.width() * 145 / 100);
    }

    struct PrefixExpandCase {
        const wchar_t* font; int px; COLORREF bg; COLORREF fg;
        std::vector<std::wstring> segs; const char* known; const char* target; int tol;
    };
    const PrefixExpandCase pCases[] = {
        { L"Segoe UI", 13, RGB(255,255,255), RGB(20,24,30), { L"Tools ", L"facil", L"itating", L" rapid learning." }, "facil", "facilitating", 5 },
        { L"Segoe UI", 16, RGB(255,255,255), RGB(20,24,30), { L"Bu algoritma ", L"çözüm", L"leme", L" yapar." }, "cozum", "çözümleme", 5 },
        { L"Microsoft YaHei UI", 18, RGB(24,28,36), RGB(236,240,248), { L"深度学习中的", L"神经", L"网络", L"建模大幅提升" }, "神经", "神经网络", 6 },
    };
    for (const auto& pc : pCases) {
        CapturedImage img;
        std::vector<RectI> segs;
        EXPECT_TRUE(renderRealFontLineWin(pc.font, pc.px, 96, pc.bg, pc.fg, pc.segs, img, segs));
        const RectI rFull{ segs[1].left, segs[1].top, segs[2].right, segs[1].bottom };
        img.cursorX = (segs[1].left + segs[1].right) / 2; img.cursorY = (segs[1].top + segs[1].bottom) / 2;
        WordLocateHint hP; hP.knownCharRect = segs[1]; hP.knownText = pc.known; hP.allowSyntheticFallback = false;
        RectI got = locateWordRectAtCursor(img, pc.target, hP);
        EXPECT_TRUE(!got.empty() && std::abs(got.left - rFull.left) <= pc.tol && std::abs(got.right - rFull.right) <= pc.tol);
    }
#endif
}
