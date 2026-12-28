#include "test_harness.h"

#include "capture/screen_capture.h"
#include "common/i18n.h"
#include "common/types.h"
#include "platform/platform.h"
#include "ui/dict_view_model.h"
#include "ui/layout.h"
#include "ui/popup_layout.h"
#include "ui/theme_tokens.h"
#include "ui/typography.h"
#include "ui/word_highlight_core.h"
#ifdef _WIN32
#include "platform/win/win32_window_utils.h"
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

using namespace hoverdict;

void testPopupPlacementAndTransitions() {
    // 1. Word-anchored popup placement & dynamic smooth-expansion decisions
    const RectI mon2k{ 0, 0, 2560, 1440 }, work2k{ 0, 0, 2560, 1400 };
    const RectI wordTop{ 500, 300, 590, 322 };
    const auto pTop = computePopupPlacement(wordTop, mon2k, work2k, false, 96, 396.0f, 96.0f, 440.0f, 140.0f);
    EXPECT_TRUE(pTop.placedBelow && pTop.cardTopPx >= wordTop.bottom && pTop.maxExpandHeightDip > 600.0f);
    EXPECT_EQ(pTop.initialHeightDip, 140.0f);

    const auto dMed = decideOnlineTransition(pTop, pTop.initialHeightDip, 520.0f);
    EXPECT_TRUE(dMed.shouldAnimateExpand);
    EXPECT_EQ(dMed.targetHeightDip, 520.0f);
    EXPECT_EQ(dMed.maxScrollDip, 0.0f);

    const auto dHuge = decideOnlineTransition(pTop, pTop.initialHeightDip, 980.0f);
    EXPECT_TRUE(dHuge.shouldAnimateExpand && dHuge.maxScrollDip > 200.0f);
    EXPECT_EQ(dHuge.targetHeightDip, pTop.maxExpandHeightDip);

    const RectI wordLower{ 500, 980, 590, 1002 };
    const auto pLow = computePopupPlacement(wordLower, mon2k, work2k, false, 96, 396.0f, 96.0f, 440.0f, 140.0f);
    EXPECT_TRUE(pLow.placedBelow && pLow.maxExpandHeightDip < pTop.maxExpandHeightDip);
    const auto dLow = decideOnlineTransition(pLow, pLow.initialHeightDip, 600.0f);
    EXPECT_TRUE(dLow.shouldAnimateExpand && dLow.maxScrollDip > 150.0f);
    EXPECT_EQ(dLow.targetHeightDip, pLow.maxExpandHeightDip);

    const RectI wordBottom{ 500, 1340, 590, 1362 };
    const auto pBot = computePopupPlacement(wordBottom, mon2k, work2k, false, 96, 396.0f, 96.0f, 440.0f, 140.0f);
    EXPECT_TRUE(!pBot.placedBelow && pBot.anchorBottomPx <= wordBottom.top && pBot.maxExpandHeightDip > 500.0f);
    const auto dAbove = decideOnlineTransition(pBot, pBot.initialHeightDip, 380.0f);
    EXPECT_TRUE(dAbove.shouldAnimateExpand);
    EXPECT_EQ(dAbove.targetHeightDip, 380.0f);
    EXPECT_EQ(dAbove.maxScrollDip, 0.0f);

    // 2. Paragraph region side-by-side placement (right -> left flip -> bottom-anchored -> full-width fallback)
    const RectI monFhd{ 0, 0, 1920, 1080 }, workFhd{ 0, 0, 1920, 1040 };
    const RectI boxLeft{ 200, 220, 760, 460 };
    const auto pr = computeSidePopupPlacement(boxLeft, monFhd, workFhd, false, 96, 396.0f, 96.0f, 440.0f, 120.0f);
    EXPECT_TRUE(pr.cardLeftPx >= boxLeft.right + 10 && pr.placedBelow && pr.maxExpandHeightDip >= 500.0f);
    EXPECT_EQ(pr.cardTopPx, boxLeft.top);

    const RectI boxRight{ 1260, 200, 1860, 420 };
    const auto pl = computeSidePopupPlacement(boxRight, monFhd, workFhd, false, 96, 396.0f, 96.0f, 440.0f, 120.0f);
    EXPECT_TRUE(pl.cardLeftPx + static_cast<int>(pl.cardWidthDip) <= boxRight.left - 10);
    EXPECT_EQ(pl.cardTopPx, boxRight.top);

    const RectI boxBot{ 180, 820, 720, 1000 };
    const auto pb = computeSidePopupPlacement(boxBot, monFhd, workFhd, false, 96, 396.0f, 96.0f, 440.0f, 120.0f);
    EXPECT_TRUE(pb.cardLeftPx >= boxBot.right + 10 && !pb.placedBelow && pb.maxExpandHeightDip >= 500.0f);
    EXPECT_EQ(pb.anchorBottomPx, boxBot.bottom);

    const RectI boxWide{ 80, 180, 1840, 360 };
    const auto pw = computeSidePopupPlacement(boxWide, monFhd, workFhd, false, 96, 396.0f, 96.0f, 440.0f, 120.0f);
    EXPECT_TRUE(pw.placedBelow && pw.cardTopPx >= boxWide.bottom);
}

void testThemeTypographyAndLayoutInvariants() {
    // 1. Theme palette contrast & dark/light resolution
    const auto darkPal = ui::getThemePalette(true);
    const auto lightPal = ui::getThemePalette(false);
    EXPECT_TRUE(darkPal.canvasBg.r < 0.2f && lightPal.canvasBg.r > 0.9f);
    EXPECT_TRUE(darkPal.textPrimary.r > 0.9f && lightPal.textPrimary.r < 0.2f);
    EXPECT_TRUE(ui::resolveDarkTheme("dark") && !ui::resolveDarkTheme("light"));

    // 2. Typography role specs & weight-invariant layout metrics
    for (size_t i = 0; i < ui::kTextRoleCount; ++i) {
        const ui::TextRole role = static_cast<ui::TextRole>(i);
        const ui::TextRoleSpec& spec = ui::textRoleSpec(role);
        EXPECT_TRUE(spec.role == role && spec.sizeDip > 0.0f);
        const ui::TextStyle reg{ role, ui::TextWeight::Regular };
        const ui::TextStyle semi{ role, ui::TextWeight::Semibold };
        EXPECT_TRUE(ui::sameMetrics(reg, semi));
        EXPECT_TRUE(reg.emphasized(true) == semi && semi.emphasized(false) == reg);
    }
    const ui::StatefulText statefulTokens[] = {
        ui::text::kNavItem, ui::text::kListItem, ui::text::kDropdownItem,
        ui::text::kSegmentItem, ui::text::kTileTitle
    };
    for (const auto& tok : statefulTokens) {
        EXPECT_TRUE(tok(false).role == tok(true).role);
        EXPECT_TRUE(ui::sameMetrics(tok(false), tok(true)));
        EXPECT_EQ(ui::textRoleSpec(tok.role).font, ui::FontSlot::Ui);
    }
    EXPECT_FALSE(ui::sameMetrics(ui::text::body(), ui::text::badge()));

    // 3. Shared layout engine invariants (VStack, HStack, splitColumns, Grid, CardBuilder, TwoLine, Segmented)
    ui::VStack vs(20.0f, 100.0f, 400.0f, 12.0f);
    const RectF r1 = vs.take(30.0f), r2 = vs.take(40.0f), r3 = vs.take(20.0f, 16.0f);
    EXPECT_NEAR(r1.top, 100.0f, 0.01f);
    EXPECT_NEAR(r1.bottom, 130.0f, 0.01f);
    EXPECT_NEAR(r2.top, 142.0f, 0.01f);
    EXPECT_NEAR(r3.top, 198.0f, 0.01f);
    EXPECT_NEAR(vs.bottom(), 218.0f, 0.01f);

    ui::HStack hs({ 10.0f, 50.0f, 510.0f, 90.0f }, 10.0f);
    const RectF left = hs.takeLeft(100.0f, 30.0f, ui::VAlign::Center);
    const RectF right = hs.takeRight(80.0f, 30.0f, ui::VAlign::Center);
    const RectF mid = hs.takeRemaining();
    EXPECT_NEAR(left.left, 10.0f, 0.01f);
    EXPECT_NEAR(left.right, 110.0f, 0.01f);
    EXPECT_NEAR(left.top, 55.0f, 0.01f);
    EXPECT_NEAR(right.left, 430.0f, 0.01f);
    EXPECT_NEAR(mid.left, 120.0f, 0.01f);
    EXPECT_NEAR(mid.right, 420.0f, 0.01f);

    const RectF row{ 24.0f, 0.0f, 541.0f, 32.0f };
    const auto cols = ui::splitColumns(row, 4, 10.0f);
    EXPECT_EQ(cols.size(), static_cast<size_t>(4));
    EXPECT_NEAR(cols.front().left, row.left, 0.01f);
    EXPECT_NEAR(cols.back().right, row.right, 0.01f);
    for (size_t i = 1; i < cols.size(); ++i) EXPECT_NEAR(cols[i].left - cols[i - 1].right, 10.0f, 0.01f);

    const ui::Grid grid(24.0f, 10.0f, 517.0f, 4, 32.0f, 8.0f, 8.0f);
    EXPECT_NEAR(grid.cell(0).left, 24.0f, 0.01f);
    EXPECT_NEAR(grid.cell(3).right, 541.0f, 0.01f);
    EXPECT_NEAR(grid.totalHeight(12), 112.0f, 0.01f);

    ui::VStack page(28.0f, 120.0f, 600.0f, 16.0f);
    ui::CardBuilder card(page, 20.0f, 18.0f, 12.0f);
    const RectF hdr = card.addSectionHeader(16.0f);
    const RectF bodyRow = card.body().take(48.0f);
    const RectF cardR = card.finish();
    EXPECT_NEAR(hdr.top - cardR.top, 18.0f, 0.01f);
    EXPECT_NEAR(cardR.bottom - bodyRow.bottom, 18.0f, 0.01f);
    EXPECT_NEAR(bodyRow.left - cardR.left, 20.0f, 0.01f);
    EXPECT_NEAR(cardR.right - bodyRow.right, 20.0f, 0.01f);

    const RectF box{ 0.0f, 10.0f, 300.0f, 74.0f };
    const ui::TwoLineSlot tl = ui::layoutTwoLines(box, 20.0f, 16.0f, 4.0f);
    EXPECT_NEAR(tl.line1.top - box.top, box.bottom - tl.line2.bottom, 0.01f);

    const RectF segTrack{ 40.0f, 100.0f, 340.0f, 134.0f };
    const ui::SegmentedLayout seg = ui::layoutSegmented(segTrack, 3, 3.0f, 2.0f);
    EXPECT_EQ(seg.items.size(), static_cast<size_t>(3));
    EXPECT_NEAR(seg.items.front().left - segTrack.left, 3.0f, 0.01f);
    EXPECT_NEAR(segTrack.right - seg.items.back().right, 3.0f, 0.01f);
}

void testDictCardViewModelInvariants() {
    DictEntry combined;
    combined.found = true;
    combined.headword = "apple";
    combined.phonetic = "\xCB\x88\xC3\xA6""pl";

    DictSourceBlock oxEnZh;
    oxEnZh.source = "Oxford EN-ZH";
    oxEnZh.headword = "apple";
    oxEnZh.fullSections.push_back({ "n.", {
        "(fruit) \xE8\x8B\xB9\xE6\x9E\x9C",
        "\xE2\x96\xB8 the apple of sb's eye \xE6\x8E\x8C\xE4\xB8\x8A\xE6\x98\x8E\xE7\x8F\xA0",
        "\xE2\x96\xB8 upset the apple cart \xE6\x89\x93\xE4\xB9\xB1\xE8\xAE\xA1\xE5\x88\x92"
    }});

    DictSourceBlock ode;
    ode.source = "Oxford Dictionary of English";
    ode.headword = "apple";
    ode.fullSections.push_back({ "n.", {
        "1 the round fruit of a tree of the rose family.",
        "2 the tree bearing apples."
    }});
    ode.fullSections.push_back({ "PHRASES", {
        "\xE2\x80\xA2 the apple of one's eye: a cherished person.",
        "\xE2\x80\xA2 apples and oranges: two fundamentally different things.",
        "\xE2\x80\xA2 upset the apple cart: spoil a plan."
    }});
    ode.fullSections.push_back({ "ORIGIN", { "Old English aeppel, of Germanic origin." } });

    DictSourceBlock ecBlk;
    ecBlk.source = "ECDICT Core";
    ecBlk.headword = "apple";
    ecBlk.senses.push_back({ "n.", "\xE8\x8B\xB9\xE6\x9E\x9C", "apple" });

    combined.dictBlocks = { oxEnZh, ode, ecBlk };

    // 1. CompactPopup default collapsed state: primary/secondary rich dicts collapse to 1 crisp line with inline POS
    const auto collapsed = ui::buildDictCardModel(
        combined, "Simplified Chinese", UiLang::ZhHans, {}, ui::DictCollapsePolicy::CompactPopup);
    EXPECT_TRUE(collapsed.hasMultipleDicts && !collapsed.fullExpanded);
    EXPECT_EQ(collapsed.blocks.size(), static_cast<size_t>(3));
    EXPECT_TRUE(collapsed.blocks[0].canExpand && !collapsed.blocks[0].expanded && collapsed.blocks[0].hiddenLineCount > 0);
    EXPECT_EQ(collapsed.blocks[0].lines.size(), static_cast<size_t>(1));
    EXPECT_EQ(collapsed.blocks[0].lines[0].pos, std::string("n."));
    EXPECT_EQ(collapsed.blocks[0].toggleLabel, std::string("\xE6\x9B\xB4\xE5\xA4\x9A"));
    EXPECT_TRUE(collapsed.blocks[1].canExpand && !collapsed.blocks[1].expanded);
    EXPECT_EQ(collapsed.blocks[1].lines.size(), static_cast<size_t>(1));
    EXPECT_EQ(collapsed.blocks[1].lines[0].pos, std::string("n."));
    EXPECT_FALSE(collapsed.blocks[2].canExpand);
    EXPECT_EQ(collapsed.blocks[2].lines.size(), static_cast<size_t>(1));

    // 2. CompactPopup explicit expand: reveals idioms (Example) and appendices (AppendixHeading) with "收起" label
    const auto expanded = ui::buildDictCardModel(
        combined, "Simplified Chinese", UiLang::ZhHans, { true, true, false }, ui::DictCollapsePolicy::CompactPopup);
    EXPECT_TRUE(expanded.blocks[0].expanded);
    EXPECT_EQ(expanded.blocks[0].toggleLabel, std::string("\xE6\x94\xB6\xE8\xB5\xB7"));
    EXPECT_EQ(expanded.blocks[0].lines.size(), static_cast<size_t>(3));
    EXPECT_EQ(expanded.blocks[0].lines[1].kind, ui::DictLineKind::Example);
    EXPECT_TRUE(expanded.blocks[1].expanded && expanded.blocks[1].lines.size() == 8);
    bool sawPhrasesHeading = false;
    for (const auto& ln : expanded.blocks[1].lines) {
        if (ln.kind == ui::DictLineKind::AppendixHeading && ln.text == "PHRASES") sawPhrasesHeading = true;
    }
    EXPECT_TRUE(sawPhrasesHeading);

    // 3. FullExpand policy (Main Window detail pane): zero collapsing across all dictionary blocks
    const auto full = ui::buildDictCardModel(
        combined, "Simplified Chinese", UiLang::En, {}, ui::DictCollapsePolicy::FullExpand);
    EXPECT_TRUE(full.fullExpanded);
    EXPECT_EQ(full.blocks.size(), static_cast<size_t>(3));
    for (const auto& blk : full.blocks) {
        EXPECT_TRUE(!blk.canExpand && blk.expanded && blk.hiddenLineCount == 0);
    }
    EXPECT_EQ(full.blocks[0].lines.size(), static_cast<size_t>(3));
    EXPECT_EQ(full.blocks[1].lines.size(), static_cast<size_t>(8));
}

void testWordHighlightCoreAndContentLoss() {
    // 1. Hold-paced fade-in timing & deterministic organic highlighter stroke geometry
    EXPECT_NEAR(computeHighlightFadeInMs(200, 45.0f, true), 155.0f, 0.5f);
    EXPECT_NEAR(computeHighlightFadeInMs(500, 55.0f, true), 445.0f, 0.5f);
    const float lateHold = computeHighlightFadeInMs(200, 215.0f, true);
    const float shortHold = computeHighlightFadeInMs(70, 50.0f, true);
    EXPECT_TRUE(lateHold >= 90.0f && lateHold <= 100.0f && shortHold >= 65.0f && shortHold <= 75.0f);
    EXPECT_NEAR(computeHighlightFadeInMs(200, 0.0f, false), 200.0f, 0.5f);
    EXPECT_NEAR(computeHighlightFadeInMs(80,  0.0f, false), 110.0f, 0.5f);
    EXPECT_NEAR(computeHighlightFadeInMs(600, 0.0f, false), 260.0f, 0.5f);

    const RectI mon{ 0, 0, 2560, 1440 }, word{ 420, 310, 530, 334 };
    const NaturalStrokeSpec s1 = buildNaturalStrokeSpec(word, mon, 96);
    const NaturalStrokeSpec s2 = buildNaturalStrokeSpec(word, mon, 96);
    EXPECT_TRUE(s1.valid && s2.valid);
    EXPECT_NEAR(s1.topCtrl1.y, s2.topCtrl1.y, 1e-5f);
    EXPECT_EQ(s1.surfaceWidthPx, s2.surfaceWidthPx);
    EXPECT_EQ(s1.surfaceHeightPx, s2.surfaceHeightPx);
    EXPECT_TRUE(s1.surfaceLeftPx < word.left && s1.surfaceTopPx < word.top &&
                s1.surfaceLeftPx + s1.surfaceWidthPx > word.right &&
                s1.surfaceTopPx + s1.surfaceHeightPx > word.bottom &&
                s1.topStart.x > s1.botStart.x && s1.topEnd.x > s1.botEnd.x && s1.inkRightDip > s1.inkLeftDip);

    const NaturalStrokeSpec hi = buildNaturalStrokeSpec({ 600, 400, 765, 436 }, mon, 144);
    EXPECT_TRUE(hi.valid && hi.surfaceWidthPx > hi.wordLocalDip.width());
    EXPECT_NEAR(hi.dpiScale, 1.5f, 0.01f);
    const NaturalStrokeSpec edge = buildNaturalStrokeSpec({ 0, 0, 60, 20 }, mon, 96);
    EXPECT_TRUE(edge.valid && edge.surfaceLeftPx == 0 && edge.surfaceTopPx == 0);

    // 2. Backdrop tint analysis & ZNCC / ink-mask content-loss invariants
    auto makeWordImg = [](
        int w, int h, uint8_t bgR, uint8_t bgG, uint8_t bgB,
        uint8_t fgR, uint8_t fgG, uint8_t fgB, const std::vector<RectI>& strokes, int bgGrad = 0) {
        CapturedImage img;
        img.width = w; img.height = h; img.screenX = 100; img.screenY = 100; img.dpi = 96;
        img.bgra.resize(static_cast<size_t>(w) * h * 4);
        auto clampU8 = [](int v) { return static_cast<uint8_t>(std::max(0, std::min(255, v))); };
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const int d = (bgGrad * x) / std::max(1, w);
                const size_t idx = (static_cast<size_t>(y) * w + x) * 4;
                img.bgra[idx] = clampU8(bgB + d);
                img.bgra[idx + 1] = clampU8(bgG + d);
                img.bgra[idx + 2] = clampU8(bgR + d);
                img.bgra[idx + 3] = 255;
            }
        }
        for (const auto& s : strokes) {
            for (int y = std::max(0, s.top); y < std::min(h, s.bottom); ++y) {
                for (int x = std::max(0, s.left); x < std::min(w, s.right); ++x) {
                    const size_t idx = (static_cast<size_t>(y) * w + x) * 4;
                    img.bgra[idx] = fgB; img.bgra[idx + 1] = fgG; img.bgra[idx + 2] = fgR; img.bgra[idx + 3] = 255;
                }
            }
        }
        return img;
    };

    const RectI wordScreen{ 120, 120, 220, 144 };
    const std::vector<RectI> wordA = {
        { 24, 24, 28, 40 }, { 28, 36, 36, 40 }, { 36, 24, 40, 40 },
        { 46, 22, 50, 40 }, { 50, 28, 58, 32 }, { 50, 36, 58, 40 }, { 58, 28, 62, 40 },
        { 68, 22, 72, 25 }, { 68, 28, 72, 40 },
        { 78, 28, 82, 40 }, { 82, 28, 92, 31 }, { 92, 28, 96, 43 },
        { 102, 24, 106, 40 }, { 106, 36, 114, 40 }, { 114, 24, 118, 40 }
    };
    const std::vector<RectI> wordB = {
        { 22, 26, 38, 29 }, { 22, 32, 34, 35 }, { 22, 38, 38, 41 },
        { 44, 26, 48, 41 }, { 48, 26, 60, 29 }, { 56, 29, 60, 41 },
        { 66, 24, 82, 27 }, { 72, 27, 76, 41 },
        { 88, 26, 102, 29 }, { 95, 29, 99, 41 }, { 88, 38, 102, 41 }, { 108, 22, 112, 41 }
    };

    const auto stL = analyzeWordBackdrop(makeWordImg(160, 70, 248, 250, 253, 18, 24, 36, wordA), wordScreen);
    EXPECT_TRUE(!stL.isDarkBackdrop && !stL.isBlueTintedBackdrop && stL.luminance > 0.90f);
    const auto stD = analyzeWordBackdrop(makeWordImg(160, 70, 18, 22, 30, 240, 244, 250, wordA), wordScreen);
    EXPECT_TRUE(stD.isDarkBackdrop && !stD.isBlueTintedBackdrop && stD.luminance < 0.20f);
    EXPECT_TRUE(analyzeWordBackdrop(makeWordImg(160, 70, 26, 95, 226, 255, 255, 255, wordA), wordScreen).isBlueTintedBackdrop);

    const CapturedImage refImg = makeWordImg(160, 70, 20, 24, 34, 242, 245, 252, wordA);
    const WordContentSignature refSig = extractWordContentSignature(refImg, wordScreen);
    EXPECT_TRUE(refSig.valid && refSig.stdLum > 25.0f && refSig.inkPolarity > 0.5f);

    const auto mSame = evaluateWordContentMatch(refSig, extractWordContentSignature(refImg, wordScreen));
    EXPECT_TRUE(mSame.verdict == ContentMatchVerdict::Intact && mSame.zncc > 0.99f);
    const auto mDim = evaluateWordContentMatch(refSig, extractWordContentSignature(makeWordImg(160, 70, 38, 42, 52, 205, 208, 214, wordA), wordScreen));
    EXPECT_TRUE(mDim.verdict == ContentMatchVerdict::Intact && mDim.zncc > 0.95f);
    EXPECT_EQ(evaluateWordContentMatch(refSig, extractWordContentSignature(makeWordImg(160, 70, 50, 78, 92, 245, 248, 252, wordA, 45), wordScreen)).verdict,
              ContentMatchVerdict::Intact);

    auto underlinedA = wordA;
    underlinedA.push_back({ 20, 41, 120, 45 });
    EXPECT_EQ(evaluateWordContentMatch(refSig, extractWordContentSignature(makeWordImg(160, 70, 20, 24, 34, 242, 245, 252, underlinedA), wordScreen)).verdict,
              ContentMatchVerdict::Intact);

    auto shift = [&](int dy) { auto v = wordA; for (auto& s : v) { s.top -= dy; s.bottom -= dy; } return v; };
    EXPECT_NE(evaluateWordContentMatch(refSig, extractWordContentSignature(makeWordImg(160, 70, 20, 24, 34, 242, 245, 252, shift(7)), wordScreen)).verdict,
              ContentMatchVerdict::Intact);
    EXPECT_EQ(evaluateWordContentMatch(refSig, extractWordContentSignature(makeWordImg(160, 70, 20, 24, 34, 242, 245, 252, shift(22)), wordScreen)).verdict,
              ContentMatchVerdict::Lost);
    EXPECT_NE(evaluateWordContentMatch(refSig, extractWordContentSignature(makeWordImg(160, 70, 20, 24, 34, 242, 245, 252, wordB), wordScreen)).verdict,
              ContentMatchVerdict::Intact);
    EXPECT_EQ(evaluateWordContentMatch(refSig, extractWordContentSignature(makeWordImg(160, 70, 22, 26, 36, 22, 26, 36, {}), wordScreen)).verdict,
              ContentMatchVerdict::Lost);

    // 3. Retina 2x pixelScale coordinate consistency (points vs 2x backing pixels)
    CapturedImage retImg;
    retImg.screenX = 100; retImg.screenY = 100; retImg.cursorX = 160; retImg.cursorY = 130;
    retImg.dpi = 96; retImg.pixelScale = 2.0f; retImg.width = 240; retImg.height = 120;
    retImg.bgra.resize(static_cast<size_t>(retImg.width) * retImg.height * 4);
    for (size_t i = 0; i < retImg.bgra.size(); i += 4) {
        retImg.bgra[i] = 36; retImg.bgra[i + 1] = 26; retImg.bgra[i + 2] = 22; retImg.bgra[i + 3] = 255;
    }
    for (int py = 50; py < 70; ++py) {
        for (int px = 90; px < 150; px += 8) {
            for (int dx = 0; dx < 3; ++dx) {
                const size_t idx = (static_cast<size_t>(py) * retImg.width + (px + dx)) * 4;
                retImg.bgra[idx] = retImg.bgra[idx + 1] = retImg.bgra[idx + 2] = 245;
            }
        }
    }
    const RectI wordPts{ 140, 122, 180, 138 };
    EXPECT_TRUE(analyzeWordBackdrop(retImg, wordPts).isDarkBackdrop);
    const WordContentSignature rSig = extractWordContentSignature(retImg, wordPts);
    EXPECT_TRUE(rSig.valid && rSig.stdLum > 20.0f && rSig.inkPolarity > 0.5f);
    EXPECT_TRUE(rSig.sampleRect.left >= 136 && rSig.sampleRect.right <= 184);
    const NaturalStrokeSpec rStroke = buildNaturalStrokeSpec(wordPts, { 0, 0, 1440, 900 }, retImg.dpi);
    EXPECT_TRUE(rStroke.valid && rStroke.surfaceWidthPx > wordPts.width() && rStroke.surfaceWidthPx < 120);
}

void testCaptureAndVlmEncoderInvariants() {
    // 1. Cross-platform VLM ROI + cursor-marker & region JPEG encoders
    platform::ScopedThreadInit comInit(true);
    CapturedImage img;
    img.width = 320; img.height = 200; img.dpi = 96; img.cursorX = 160; img.cursorY = 100;
    img.bgra.assign(static_cast<size_t>(img.width) * img.height * 4, 220);
    for (int y = 90; y < 110; ++y) {
        for (int x = 140; x < 180; ++x) {
            const size_t idx = (static_cast<size_t>(y) * img.width + x) * 4;
            img.bgra[idx] = 20; img.bgra[idx + 1] = 25; img.bgra[idx + 2] = 35; img.bgra[idx + 3] = 255;
        }
    }
    std::vector<uint8_t> roiJpeg, regJpeg;
    EXPECT_TRUE(IScreenCapture::encodeRoiWithCursorMarkerJpeg(img, roiJpeg, 320, 82, nullptr, VlmCropMode::ProseParagraph, 260, 18));
    EXPECT_TRUE(roiJpeg.size() > 256 && roiJpeg[0] == 0xFF && roiJpeg[1] == 0xD8);
    EXPECT_TRUE(IScreenCapture::encodeRegionJpeg(img, regJpeg, 320, 200, 85));
    EXPECT_TRUE(regJpeg.size() > 256 && regJpeg[0] == 0xFF && regJpeg[1] == 0xD8);

    // 2. CapturedImage::cloneMetadata() zero-allocation proof
    CapturedImage full;
    full.width = 640; full.height = 360; full.screenX = 120; full.screenY = 240;
    full.cursorX = 330; full.cursorY = 410; full.dpi = 144; full.pixelScale = 2.0f;
    full.monitorRect = { 0, 0, 3840, 2160 }; full.workRect = { 0, 0, 3840, 2100 };
    full.isFullscreenApp = true;
    full.context = { "fullscreen", "Elden Ring", "eldenring.exe", {} };
    full.targetRootHwnd = 0x12345u; full.foregroundHwnd = 0x67890u;
    full.capturedViaDxgi = true; full.capturedHdr = true;
    full.bgra.assign(static_cast<size_t>(full.width) * full.height * 4, 0xAB);

    const CapturedImage meta = full.cloneMetadata();
    EXPECT_TRUE(meta.bgra.empty() && meta.bgra.capacity() == 0);
    EXPECT_EQ(meta.width, 640);
    EXPECT_EQ(meta.height, 360);
    EXPECT_EQ(meta.screenX, 120);
    EXPECT_EQ(meta.cursorX, 330);
    EXPECT_EQ(meta.dpi, 144u);
    EXPECT_EQ(meta.pixelScale, 2.0f);
    EXPECT_EQ(meta.monitorRect.right, 3840);
    EXPECT_TRUE(meta.isFullscreenApp && meta.capturedViaDxgi && meta.capturedHdr);
    EXPECT_EQ(meta.context.windowTitle, std::string("Elden Ring"));
    EXPECT_EQ(meta.targetRootHwnd, static_cast<uintptr_t>(0x12345u));

    // 3. Exhaustive 65,536-entry FP16 -> sRGB8 LUT bit-exactness against IEEE-754 reference
    int lutMismatches = 0;
    for (uint32_t bits = 0; bits < 65536u; ++bits) {
        const uint16_t h = static_cast<uint16_t>(bits);
        if (fp16BitsToSrgb8(h) != fp16BitsToSrgb8Reference(h)) ++lutMismatches;
    }
    EXPECT_EQ(lutMismatches, 0);
    EXPECT_EQ(fp16BitsToSrgb8(0x0000u), static_cast<uint8_t>(0));   // +0.0
    EXPECT_EQ(fp16BitsToSrgb8(0xBC00u), static_cast<uint8_t>(0));   // -1.0
    EXPECT_EQ(fp16BitsToSrgb8(0x7E00u), static_cast<uint8_t>(0));   // NaN
    EXPECT_EQ(fp16BitsToSrgb8(0x3C00u), static_cast<uint8_t>(255)); // +1.0
    EXPECT_EQ(fp16BitsToSrgb8(0x4400u), static_cast<uint8_t>(255)); // +4.0 HDR shoulder
}

void testWin32ScrollAndVsyncPacer() {
#ifdef _WIN32
    EXPECT_NEAR(platform::win32::computeWheelScrollStepDip(120, 21.0f, 321.0f, 3u), 63.0f, 0.001f);
    EXPECT_NEAR(platform::win32::computeWheelScrollStepDip(-120, 21.0f, 321.0f, 3u), -63.0f, 0.001f);
    EXPECT_NEAR(platform::win32::computeWheelScrollStepDip(120, 21.0f, 321.0f, 6u), 126.0f, 0.001f);
    EXPECT_NEAR(platform::win32::computeWheelScrollStepDip(120, 21.0f, 321.0f, 0u), 0.0f, 0.001f);
    EXPECT_NEAR(platform::win32::computeWheelScrollStepDip(0, 21.0f, 321.0f, 3u), 0.0f, 0.001f);
    EXPECT_NEAR(platform::win32::computeWheelScrollStepDip(120, 21.0f, 321.0f, WHEEL_PAGESCROLL), 300.0f, 0.001f);
    EXPECT_NEAR(platform::win32::computeWheelScrollStepDip(15, 21.0f, 321.0f, 3u), 7.875f, 0.001f);

    const uint32_t hz = platform::win32::queryMonitorRefreshHzAtPoint({ 0, 0 });
    EXPECT_TRUE(hz >= 30u && hz <= 500u);

    constexpr UINT kTestVsyncMsg = WM_APP + 77;
    HWND msgWnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    EXPECT_TRUE(msgWnd != nullptr);
    if (!msgWnd) return;

    platform::win32::VsyncFramePacer pacer;
    EXPECT_TRUE(pacer.start(msgWnd, kTestVsyncMsg));
    pacer.updateTargetMonitor(msgWnd);
    EXPECT_TRUE(pacer.refreshHz() >= 30 && pacer.refreshHz() <= 500);
    pacer.updateTargetMonitorAt({ 0, 0 });
    EXPECT_TRUE(pacer.refreshHz() >= 30 && pacer.refreshHz() <= 500 && !pacer.isActive());

    auto pumpNextTick = [&](bool ackOnReceive, uint64_t timeoutMs) -> bool {
        const uint64_t t0 = GetTickCount64();
        while (GetTickCount64() - t0 < timeoutMs) {
            MSG m{};
            while (PeekMessageW(&m, msgWnd, 0, 0, PM_REMOVE)) {
                if (m.message == kTestVsyncMsg) {
                    if (ackOnReceive) pacer.acknowledgeTick();
                    return true;
                }
            }
            MsgWaitForMultipleObjectsEx(0, nullptr, 15, QS_ALLPOSTMESSAGE | QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        }
        return false;
    };

    // 1. Single-frame request while inactive delivers one coalesced VBlank tick
    pacer.requestSingleFrame();
    EXPECT_TRUE(pumpNextTick(/*ackOnReceive=*/true, 500ULL));

    // 2. Single-frame request arriving while previous tick is still unacknowledged across VBlank is preserved
    pacer.requestSingleFrame();
    EXPECT_TRUE(pumpNextTick(/*ackOnReceive=*/false, 500ULL));
    pacer.requestSingleFrame();
    if (FAILED(DwmFlush())) Sleep(18);
    pacer.acknowledgeTick();
    EXPECT_TRUE(pumpNextTick(/*ackOnReceive=*/true, 500ULL));

    // 3. Continuous active pacing delivers sequential uncapped VBlank ticks
    pacer.setActive(true);
    EXPECT_TRUE(pacer.isActive());
    int activeTicks = 0;
    for (int i = 0; i < 3; ++i) {
        if (pumpNextTick(/*ackOnReceive=*/false, 500ULL)) {
            platform::win32::VsyncFramePacer::ScopedTickAck ack(pacer);
            ++activeTicks;
        }
    }
    EXPECT_EQ(activeTicks, 3);

    pacer.setActive(false);
    EXPECT_FALSE(pacer.isActive());
    pacer.shutdown();
    DestroyWindow(msgWnd);
#endif
}
