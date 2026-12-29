#include "test_harness.h"

#include "capture/screen_capture.h"
#include "common/i18n.h"
#include "common/types.h"
#include "dict/system_dict.h"
#include "platform/platform.h"
#include "ui/dict_sense_match.h"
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

    // 1b. Translucent floating popup WCAG contrast & zero-opaque-subcomponent invariants
    //     across (Light, Dark) x (Normal, HighContrast) x (Translucent, ReduceTransparency)
    //     over BOTH pure #000000 black and pure #FFFFFF white desktop backgrounds.
    auto srgbToLin = [](float c) -> float {
        const float x = std::clamp(c, 0.0f, 1.0f);
        return (x <= 0.04045f) ? (x / 12.92f) : std::pow((x + 0.055f) / 1.055f, 2.4f);
    };
    auto relLum = [&](const ui::RgbaColor& c) -> float {
        return 0.2126f * srgbToLin(c.r) + 0.7152f * srgbToLin(c.g) + 0.0722f * srgbToLin(c.b);
    };
    auto wcagContrast = [&](const ui::RgbaColor& a, const ui::RgbaColor& b) -> float {
        const float la = relLum(a), lb = relLum(b);
        return (std::max(la, lb) + 0.05f) / (std::min(la, lb) + 0.05f);
    };
    auto alphaOver = [](const ui::RgbaColor& dst, const ui::RgbaColor& src) -> ui::RgbaColor {
        const float a = std::clamp(src.a, 0.0f, 1.0f);
        return { dst.r * (1.0f - a) + src.r * a,
                 dst.g * (1.0f - a) + src.g * a,
                 dst.b * (1.0f - a) + src.b * a, 1.0f };
    };
    auto simCoreUiMenuBackdrop = [&](const ui::RgbaColor& bg, bool dark, bool reduceTrans) -> ui::RgbaColor {
        if (reduceTrans) {
            return dark ? ui::RgbaColor{ 0.145f, 0.145f, 0.145f, 1.0f }
                        : ui::RgbaColor{ 0.955f, 0.955f, 0.955f, 1.0f };
        }
        if (!dark) {
            const auto filled = alphaOver(bg, { 0.965f, 0.965f, 0.965f, 0.72f });
            return { std::min(filled.r, 0.930f), std::min(filled.g, 0.930f), std::min(filled.b, 0.930f), 1.0f };
        }
        const auto filled = alphaOver(bg, { 0.157f, 0.157f, 0.157f, 0.70f });
        return { std::max(filled.r, 0.125f), std::max(filled.g, 0.125f), std::max(filled.b, 0.125f), 1.0f };
    };

    const ui::RgbaColor kBgs[2] = { { 0.0f, 0.0f, 0.0f, 1.0f }, { 1.0f, 1.0f, 1.0f, 1.0f } };
    const char* kPosSamples[4] = { "n.", "v.", "adj.", "adv." };
    for (int darkIdx = 0; darkIdx < 2; ++darkIdx) {
        const bool dark = (darkIdx == 1);
        for (int hcIdx = 0; hcIdx < 2; ++hcIdx) {
            const bool hc = (hcIdx == 1);
            const auto popPal = ui::getTranslucentPopupPalette(dark, hc);

            // Every interior pill/chip/highlight/hover/inset/divider must stay translucent (never alpha == 1.0 opaque patch!)
            const ui::RgbaColor interiorFills[] = {
                popPal.controlBg, popPal.controlHover, popPal.accentSoft, popPal.accentBorder,
                popPal.divider, popPal.insetBg, popPal.insetBorder, popPal.tagBg, popPal.tagBorder,
                popPal.lemmaBg, popPal.lemmaBorder, popPal.hlBg, popPal.hlHoverBg, popPal.senseMatchBg
            };
            for (const auto& f : interiorFills) {
                EXPECT_TRUE(f.a > 0.0f && f.a <= 0.60f);
            }

            for (int rtIdx = 0; rtIdx < 2; ++rtIdx) {
                const bool rt = (rtIdx == 1);
                const auto spec = ui::getPopupBackdropSpec(dark, hc, rt);
                EXPECT_TRUE(rt ? (spec.surfaceVeil.a >= 0.99f) : (spec.surfaceVeil.a >= 0.45f && spec.surfaceVeil.a <= 0.75f));
                EXPECT_TRUE(spec.outerRim.a >= 0.12f && spec.innerRim.a >= 0.18f);

                for (const auto& bg : kBgs) {
                    const auto mat = simCoreUiMenuBackdrop(bg, dark, rt);
                    const auto surf = alphaOver(mat, spec.surfaceVeil);
                    const auto insetSurf = alphaOver(surf, popPal.insetBg);
                    EXPECT_TRUE(wcagContrast(popPal.textPrimary, surf) >= 9.0f);
                    EXPECT_TRUE(wcagContrast(popPal.textSecondary, surf) >= 6.5f);
                    EXPECT_TRUE(wcagContrast(popPal.textMuted, surf) >= 4.5f);
                    EXPECT_TRUE(wcagContrast(popPal.accentText, surf) >= 4.5f);
                    EXPECT_TRUE(wcagContrast(popPal.lemmaText, alphaOver(surf, popPal.lemmaBg)) >= 4.5f);
                    EXPECT_TRUE(wcagContrast(popPal.textPrimary, insetSurf) >= 7.5f);
                    EXPECT_TRUE(wcagContrast(popPal.textSecondary, insetSurf) >= 5.5f);

                    for (const char* pos : kPosSamples) {
                        const auto pb = ui::translucentPopupPosBadgeColors(pos, dark, hc);
                        EXPECT_TRUE(pb.bg.a > 0.0f && pb.bg.a <= 0.30f && pb.border.a > 0.0f && pb.border.a <= 0.50f);
                        EXPECT_TRUE(wcagContrast(pb.fg, alphaOver(surf, pb.bg)) >= 4.5f);
                    }
                }
            }
        }
    }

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

    // 4. Offline dictionary content is rendered complete as authored, independent of AI targetLanguage
    const auto enTargetModel = ui::buildDictCardModel(
        combined, "English", UiLang::En, {}, ui::DictCollapsePolicy::CompactPopup);
    const auto jaTargetModel = ui::buildDictCardModel(
        combined, "Japanese", UiLang::Ja, {}, ui::DictCollapsePolicy::CompactPopup);
    EXPECT_EQ(enTargetModel.blocks[2].lines[0].text, std::string("\xE8\x8B\xB9\xE6\x9E\x9C"));
    EXPECT_EQ(jaTargetModel.blocks[2].lines[0].text, std::string("\xE8\x8B\xB9\xE6\x9E\x9C"));
}

void testContextSenseMatchAndReelInvariants() {
    DictEntry rec;
    rec.found = true;
    rec.headword = "record";
    rec.phonetic = "\xCB\x88rek\xC9\x99rd";
    rec.source = "Open Learner Dict";

    DictSourceBlock blk;
    blk.source = rec.source;
    blk.headword = "record";
    blk.phonetic = rec.phonetic;
    blk.fullSections.push_back({ "n.", {
        "1. [C] \xE8\xAE\xB0\xE5\xBD\x95\xEF\xBC\x9B\xE8\xAE\xB0\xE8\xBD\xBD  \xC2\xB7  a written account kept for the future",
        "\xE2\x96\xB8 keep a record  \xE4\xBD\x9C\xE8\xAE\xB0\xE5\xBD\x95",
        "2. [C] \xE5\x94\xB1\xE7\x89\x87  \xC2\xB7  a thin round plastic disc carrying recorded music",
        "3. [C] \xEF\xBC\x88\xE5\xB0\xA4\xE6\x8C\x87\xE4\xBD\x93\xE8\x82\xB2\xE8\xBF\x90\xE5\x8A\xA8\xE4\xB8\xAD\xE7\x9A\x84\xEF\xBC\x89\xE6\x9C\x80\xE9\xAB\x98\xE7\xBA\xAA\xE5\xBD\x95  \xC2\xB7  the best result ever reached"
    }, false });
    blk.fullSections.push_back({ "v.", {
        "1. [vt.] \xE8\xAE\xB0\xE5\xBD\x95\xEF\xBC\x9B\xE5\xBD\x95\xE4\xB8\x8B  \xC2\xB7  to keep a permanent account of facts",
        "2. [vt., vi.] \xE5\xBD\x95\xE5\x88\xB6\xEF\xBC\x9B\xE5\xBD\x95\xEF\xBC\x88\xE9\x9F\xB3\xEF\xBC\x89  \xC2\xB7  to store sounds or moving pictures electronically",
        "\xE2\x96\xB8 record an album  \xE5\xBD\x95\xE5\x88\xB6\xE4\xB8\x93\xE8\xBE\x91"
    }, false });
    blk.fullSections.push_back({ "PHRASES", {
        "\xE2\x80\xA2 off the record \xE2\x80\x94 \xE7\xA7\x81\xE4\xB8\x8B\xE5\x9C\xB0"
    }, true });
    rec.dictBlocks.push_back(blk);

    // 1. Collapsed popup builds a 5-sense primary reel (carrying active POS badges & tabular senseNum, omitting grammar sub-tags)
    auto collapsedVerb = ui::buildDictCardModel(rec, "Simplified Chinese", UiLang::ZhHans, {}, ui::DictCollapsePolicy::CompactPopup);
    EXPECT_EQ(collapsedVerb.blocks.size(), static_cast<size_t>(1));
    EXPECT_TRUE(collapsedVerb.blocks[0].hasSenseNumbers);
    EXPECT_EQ(collapsedVerb.blocks[0].lines.size(), static_cast<size_t>(2));
    EXPECT_EQ(collapsedVerb.blocks[0].lines[0].senseNum, std::string("1"));
    EXPECT_TRUE(collapsedVerb.blocks[0].lines[0].metaTag.empty());
    EXPECT_TRUE(collapsedVerb.blocks[0].lines[0].text.find("[C]") == std::string::npos);
    EXPECT_TRUE(!collapsedVerb.blocks[0].lines[0].secondaryText.empty());
    EXPECT_EQ(collapsedVerb.blocks[0].reelLines.size(), static_cast<size_t>(5));
    EXPECT_EQ(collapsedVerb.blocks[0].reelLines[2].pos, std::string("n."));
    EXPECT_EQ(collapsedVerb.blocks[0].reelLines[3].pos, std::string("v."));
    EXPECT_EQ(collapsedVerb.blocks[0].reelLines[4].pos, std::string("v."));
    EXPECT_EQ(collapsedVerb.blocks[0].reelLines[4].senseNum, std::string("2"));

    // 2. Verb audio-recording context selects reel index 4 ("录制；录（音）") when collapsed, and exact full line when expanded
    AiExplainResult aiVerb;
    aiVerb.ok = true;
    aiVerb.word = "record";
    aiVerb.contextMeaning = "v. \xE5\xBD\x95\xE5\x88\xB6\xEF\xBC\x9B\xE5\xBD\x95\xE9\x9F\xB3";
    aiVerb.sentence = { "They plan to record a live album tonight.", { { 13, 6 } } };
    aiVerb.translation = { "\xE4\xBB\x96\xE4\xBB\xAC\xE8\xAE\xA1\xE5\x88\x92\xE4\xBB\x8A\xE6\x99\x9A\xE5\xBD\x95\xE5\x88\xB6\xE4\xB8\x80\xE5\xBC\xA0\xE7\x8E\xB0\xE5\x9C\xBA\xE4\xB8\x93\xE8\xBE\x91\xE3\x80\x82", { { 18, 6 } } };

    ui::applyAiSenseMatchesToCardModel(collapsedVerb, rec, aiVerb, "Simplified Chinese");
    EXPECT_EQ(collapsedVerb.blocks[0].matchedReelIdx, 4);

    auto expandedVerb = ui::buildDictCardModel(rec, "Simplified Chinese", UiLang::ZhHans, { true }, ui::DictCollapsePolicy::CompactPopup);
    ui::applyAiSenseMatchesToCardModel(expandedVerb, rec, aiVerb, "Simplified Chinese");
    EXPECT_TRUE(expandedVerb.blocks[0].matchedLineIdx >= 0);
    EXPECT_EQ(static_cast<size_t>(expandedVerb.blocks[0].matchedLineIdx), collapsedVerb.blocks[0].reelFullLineIndices[4]);
    const auto& expLines = expandedVerb.blocks[0].lines;
    const auto& matchedExpLn = expLines[static_cast<size_t>(expandedVerb.blocks[0].matchedLineIdx)];
    EXPECT_TRUE(matchedExpLn.text.find("\xE5\xBD\x95\xE5\x88\xB6") != std::string::npos);
    EXPECT_EQ(matchedExpLn.senseNum, std::string("2"));
    // Redundant "[vt., vi.]" under "v." is stripped completely, while informative "[vt.]" on v. 1 becomes quiet unbracketed "vt."
    EXPECT_TRUE(matchedExpLn.metaTag.empty());
    EXPECT_EQ(expLines[4].metaTag, std::string("vt."));
    // Bilingual example is split cleanly into source phrase + translation without "▸" triangle
    EXPECT_EQ(expLines[6].kind, ui::DictLineKind::Example);
    EXPECT_EQ(expLines[6].text, std::string("record an album"));
    EXPECT_EQ(expLines[6].secondaryText, std::string("\xE5\xBD\x95\xE5\x88\xB6\xE4\xB8\x93\xE8\xBE\x91"));
    // Appendix phrase item splits head phrase and gloss cleanly without "•" or "—"
    EXPECT_EQ(expLines.back().kind, ui::DictLineKind::SubSense);
    EXPECT_EQ(expLines.back().text, std::string("off the record"));
    EXPECT_EQ(expLines.back().secondaryText, std::string("\xE7\xA7\x81\xE4\xB8\x8B\xE5\x9C\xB0"));

    // 3. Sports world-record context selects reel index 2 ("（尤指体育运动中的）最高纪录")
    AiExplainResult aiSport;
    aiSport.ok = true;
    aiSport.word = "record";
    aiSport.contextMeaning = "n. \xE6\x9C\x80\xE9\xAB\x98\xE7\xBA\xAA\xE5\xBD\x95";
    aiSport.sentence = { "She broke the world record.", { { 20, 6 } } };
    auto collapsedSport = ui::buildDictCardModel(rec, "Simplified Chinese", UiLang::ZhHans, {}, ui::DictCollapsePolicy::CompactPopup);
    ui::applyAiSenseMatchesToCardModel(collapsedSport, rec, aiSport, "Simplified Chinese");
    EXPECT_EQ(collapsedSport.blocks[0].matchedReelIdx, 2);

    // 4. Single-sense dictionary entries stay unhighlighted (-1) to avoid redundant noise
    DictEntry single;
    single.found = true;
    single.headword = "software";
    single.senses.push_back({ "n.", "\xE8\xBD\xAF\xE4\xBB\xB6", "software" });
    auto singleModel = ui::buildDictCardModel(single, "Simplified Chinese", UiLang::ZhHans, {}, ui::DictCollapsePolicy::CompactPopup);
    AiExplainResult aiSw;
    aiSw.ok = true;
    aiSw.word = "software";
    aiSw.contextMeaning = "n. \xE8\xBD\xAF\xE4\xBB\xB6";
    ui::applyAiSenseMatchesToCardModel(singleModel, single, aiSw, "Simplified Chinese");
    EXPECT_EQ(singleModel.blocks[0].matchedLineIdx, -1);
    EXPECT_EQ(singleModel.blocks[0].matchedReelIdx, -1);

    // 5. Same-POS unrelated sense sharing only CJK function particle "的" must NOT false-match
    DictEntry leftEntry;
    leftEntry.found = true;
    leftEntry.headword = "left";
    leftEntry.senses.push_back({ "adj.", "\xE5\xB7\xA6\xE8\xBE\xB9\xE7\x9A\x84, \xE5\xB7\xA6\xE4\xBE\xA7\xE7\x9A\x84", "" });
    leftEntry.senses.push_back({ "n.", "\xE5\xB7\xA6\xE6\xB4\xBE, \xE5\xB7\xA6\xE7\xBF\xBC", "" });
    auto leftModel = ui::buildDictCardModel(leftEntry, "Simplified Chinese", UiLang::ZhHans, {}, ui::DictCollapsePolicy::CompactPopup);
    AiExplainResult aiRemaining;
    aiRemaining.ok = true;
    aiRemaining.word = "left";
    aiRemaining.contextMeaning = "adj. \xE5\x89\xA9\xE4\xBD\x99\xE7\x9A\x84\xEF\xBC\x9B\xE5\x89\xA9\xE4\xB8\x8B\xE7\x9A\x84";
    ui::applyAiSenseMatchesToCardModel(leftModel, leftEntry, aiRemaining, "Simplified Chinese");
    EXPECT_EQ(leftModel.blocks[0].matchedLineIdx, -1);
    EXPECT_EQ(leftModel.blocks[0].matchedReelIdx, -1);

    // 6. Cross-dictionary sense matching across bilingual + monolingual macOS dictionaries & Chinese POS tags
    DictEntry oxEnZhRec, odeRec, noadRec;
    EXPECT_TRUE(parseMacSystemDictDefinition(
        "record",
        "record A. noun | AmE \xCB\x88r\xC9\x9Bk\xC9\x99rd | "
        "\xE2\x91\xA0 (of facts) \xE8\xAE\xB0\xE5\xBD\x95 "
        "\xE2\x91\xA1 (disc) \xE5\x94\xB1\xE7\x89\x87 "
        "\xE2\x91\xA2 (in sports) \xE6\x9C\x80\xE9\xAB\x98\xE7\xBA\xAA\xE5\xBD\x95 "
        "B. transitive verb | AmE r\xC9\x99\xCB\x88k\xC9\x94rd | "
        "\xE2\x91\xA0 (keep account of) \xE8\xAE\xB0\xE5\xBD\x95 "
        "\xE2\x91\xA1 (on tape, video, CD) \xE5\xBD\x95\xE5\x88\xB6 \xE2\x80\xB9music, sound, album, performance\xE2\x80\xBA",
        "us", oxEnZhRec, "\xE7\x89\x9B\xE6\xB4\xA5\xE8\x8B\xB1\xE6\xB1\x89\xE6\xB1\x89\xE8\x8B\xB1\xE8\xAF\x8D\xE5\x85\xB8"));
    EXPECT_TRUE(parseMacSystemDictDefinition(
        "record",
        "record noun | \xCB\x88r\xC9\x9Bk\xC9\x94\xCB\x90""d | 1 a piece of evidence about the past. "
        "2 the best performance of its kind: he held the world record. "
        "verb [with object] | r\xC9\xAA\xCB\x88k\xC9\x94\xCB\x90""d | 1 set down in writing for later reference. "
        "2 convert (sound or a performance) into a permanent form for reproduction: recording a live album.",
        "uk", odeRec, "Oxford Dictionary of English"));
    EXPECT_TRUE(parseMacSystemDictDefinition(
        "record",
        "record rec\xC2\xB7ordnoun | \xCB\x88rek\xC9\x99rd | 1 an account kept in writing. "
        "2 the best performance in sports: world record. "
        "verb [with object] | r\xC9\x99\xCB\x88k\xC3\xB4rd | 1 set down in writing officially. "
        "2 convert (sound or music performance) into permanent form for later reproduction.",
        "us", noadRec, "New Oxford American Dictionary"));

    DictEntry multiSys = oxEnZhRec;
    multiSys.dictBlocks.push_back(odeRec.dictBlocks[0]);
    multiSys.dictBlocks.push_back(noadRec.dictBlocks[0]);

    auto multiCollapsed = ui::buildDictCardModel(multiSys, "Simplified Chinese", UiLang::ZhHans, {}, ui::DictCollapsePolicy::CompactPopup);
    EXPECT_EQ(multiCollapsed.blocks.size(), static_cast<size_t>(3));
    ui::applyAiSenseMatchesToCardModel(multiCollapsed, multiSys, aiVerb, "Simplified Chinese");
    EXPECT_EQ(multiCollapsed.blocks[0].matchedReelIdx, 4); // 牛津英汉汉英词典: vt. ② 录制
    EXPECT_EQ(multiCollapsed.blocks[1].matchedReelIdx, 3); // Oxford Dictionary of English: v. 2 convert (sound...)
    EXPECT_EQ(multiCollapsed.blocks[2].matchedReelIdx, 3); // New Oxford American Dictionary: v. 2 convert (sound...)

    // 7. Chinese monolingual system dictionary ("现代汉语规范词典") inline POS tags ("①动 ... ②名 ...")
    DictEntry zhMono;
    EXPECT_TRUE(parseMacSystemDictDefinition(
        "\xE8\xAE\xB0\xE5\xBD\x95",
        "\xE8\xAE\xB0\xE5\xBD\x95 j\xC3\xAC""l\xC3\xB9 "
        "\xE2\x91\xA0\xE5\x8A\xA8 \xE6\x8A\x8A\xE5\x90\xAC\xE5\x88\xB0\xE7\x9A\x84\xE8\xAF\x9D\xE7\x94\xA8\xE6\x96\x87\xE5\xAD\x97\xE8\xAE\xB0\xE4\xB8\x8B\xE6\x9D\xA5 "
        "\xE2\x91\xA1\xE5\x90\x8D \xE8\xAE\xB0\xE5\xBD\x95\xE4\xB8\x8B\xE6\x9D\xA5\xE7\x9A\x84\xE6\x96\x87\xE5\xAD\x97\xE6\x9D\x90\xE6\x96\x99 "
        "\xE2\x91\xA2\xE5\x90\x8D \xE5\x81\x9A\xE8\xAE\xB0\xE5\xBD\x95\xE7\x9A\x84\xE4\xBA\xBA",
        "us", zhMono, "\xE7\x8E\xB0\xE4\xBB\xA3\xE6\xB1\x89\xE8\xAF\xAD\xE8\xA7\x84\xE8\x8C\x83\xE8\xAF\x8D\xE5\x85\xB8"));
    auto zhMonoModel = ui::buildDictCardModel(zhMono, "English", UiLang::ZhHans, { true }, ui::DictCollapsePolicy::CompactPopup);
    EXPECT_EQ(zhMonoModel.blocks[0].lines.size(), static_cast<size_t>(3));
    EXPECT_EQ(zhMonoModel.blocks[0].lines[0].pos, std::string("v."));
    EXPECT_EQ(zhMonoModel.blocks[0].lines[1].pos, std::string("n."));
    AiExplainResult aiNoteTaker;
    aiNoteTaker.ok = true;
    aiNoteTaker.word = "\xE8\xAE\xB0\xE5\xBD\x95";
    aiNoteTaker.contextMeaning = "n. \xE5\x81\x9A\xE8\xAE\xB0\xE5\xBD\x95\xE7\x9A\x84\xE4\xBA\xBA";
    ui::applyAiSenseMatchesToCardModel(zhMonoModel, zhMono, aiNoteTaker, "Simplified Chinese");
    EXPECT_EQ(zhMonoModel.blocks[0].matchedLineIdx, 2);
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

    // 4. Per-monitor SDRWhiteLevel HDR tone-mapping: preserves 1.0x reference & separates 120-nit scene from 240-nit subtitles
    int hdrIdentityMismatches = 0, hdr3xLutMismatches = 0;
    const uint8_t* lut3x = fp16ToSrgb8HdrLut(3.0f);
    uint8_t prevHdrVal = 0;
    bool hdrMonotonic = true;
    for (uint32_t bits = 0; bits < 65536u; ++bits) {
        const uint16_t h = static_cast<uint16_t>(bits);
        if (fp16BitsToSrgb8Hdr(h, 1.0f) != fp16BitsToSrgb8Reference(h)) ++hdrIdentityMismatches;
        const uint8_t mapped3 = fp16BitsToSrgb8Hdr(h, 3.0f);
        if (lut3x[h] != mapped3) ++hdr3xLutMismatches;
        if (bits <= 0x7BFFu) { // Positive finite IEEE-754 binary16 encodings are ordered monotonically by raw bits
            if (mapped3 < prevHdrVal) hdrMonotonic = false;
            prevHdrVal = mapped3;
        }
    }
    EXPECT_EQ(hdrIdentityMismatches, 0);
    EXPECT_EQ(hdr3xLutMismatches, 0);
    EXPECT_TRUE(hdrMonotonic);
    const uint8_t srgb80Nit  = fp16BitsToSrgb8Hdr(0x3C00u, 3.0f); // 1.0 (80 nits) @ 240-nit paper white
    const uint8_t srgb120Nit = fp16BitsToSrgb8Hdr(0x3E00u, 3.0f); // 1.5 (120 nits sunlit 3D backdrop)
    const uint8_t srgb240Nit = fp16BitsToSrgb8Hdr(0x4200u, 3.0f); // 3.0 (240 nits game subtitle white)
    EXPECT_TRUE(srgb80Nit < 180 && srgb240Nit >= 240 && (srgb240Nit - srgb120Nit) >= 45);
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
