#include "test_harness.h"

#include "common/config.h"
#include "common/types.h"
#include "common/utf8.h"
#include "ui/layout.h"
#include "ui/popup_layout.h"
#include "ui/typography.h"
#include "ui/word_highlight_core.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

using namespace hoverdict;

namespace {

std::string stripCppComments(const std::string& src) {
    std::string out;
    out.reserve(src.size());
    bool inLine = false, inBlock = false, inStr = false, inChar = false;
    for (size_t i = 0; i < src.size(); ++i) {
        char c = src[i], n = (i + 1 < src.size()) ? src[i + 1] : '\0';
        if (inLine) { if (c == '\n') { inLine = false; out.push_back(c); } continue; }
        if (inBlock) { if (c == '*' && n == '/') { inBlock = false; ++i; } else if (c == '\n') out.push_back('\n'); continue; }
        if (inStr) { out.push_back(c); if (c == '\\' && n != '\0') { out.push_back(n); ++i; } else if (c == '"') inStr = false; continue; }
        if (inChar) { out.push_back(c); if (c == '\\' && n != '\0') { out.push_back(n); ++i; } else if (c == '\'') inChar = false; continue; }
        if (c == '/' && n == '/') { inLine = true; ++i; continue; }
        if (c == '/' && n == '*') { inBlock = true; ++i; continue; }
        if (c == '"') inStr = true;
        else if (c == '\'') inChar = true;
        out.push_back(c);
    }
    return out;
}

void collectSourceFilesRecursive(const std::wstring& dir, std::vector<std::wstring>& out) {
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

} // namespace

void testPopupDynamicExpansionAndPrefetchDefaults() {
    AppConfig defCfg;
    EXPECT_EQ(defCfg.shortcutVks.size(), static_cast<size_t>(3));
    EXPECT_EQ(formatShortcut(defCfg.shortcutVks), std::string("Ctrl+Shift+Alt"));
    EXPECT_TRUE(defCfg.shouldPrefetchOnPress());

    AppConfig singleKeyCfg = defCfg;
    singleKeyCfg.shortcutVks = { VK_CONTROL };
    EXPECT_TRUE(!singleKeyCfg.shouldPrefetchOnPress());
    singleKeyCfg.prefetchMode = "on";
    EXPECT_TRUE(singleKeyCfg.shouldPrefetchOnPress());

    RectI mon{ 0, 0, 2560, 1440 }, work{ 0, 0, 2560, 1400 };
    RectI wordTop{ 500, 300, 590, 322 };
    auto p1 = computePopupPlacement(wordTop, mon, work, false, 96, 396.0f, 96.0f, 440.0f, 140.0f);
    EXPECT_TRUE(p1.placedBelow && p1.cardTopPx >= wordTop.bottom && p1.maxExpandHeightDip > 600.0f);
    EXPECT_EQ(p1.initialHeightDip, 140.0f);

    auto dMed = decideOnlineTransition(p1, p1.initialHeightDip, 520.0f);
    EXPECT_TRUE(dMed.shouldAnimateExpand);
    EXPECT_EQ(dMed.targetHeightDip, 520.0f);
    EXPECT_EQ(dMed.maxScrollDip, 0.0f);

    auto dHuge = decideOnlineTransition(p1, p1.initialHeightDip, 980.0f);
    EXPECT_TRUE(dHuge.shouldAnimateExpand && dHuge.maxScrollDip > 200.0f);
    EXPECT_EQ(dHuge.targetHeightDip, p1.maxExpandHeightDip);

    RectI wordLower{ 500, 980, 590, 1002 };
    auto pLow = computePopupPlacement(wordLower, mon, work, false, 96, 396.0f, 96.0f, 440.0f, 140.0f);
    EXPECT_TRUE(pLow.placedBelow && pLow.maxExpandHeightDip < p1.maxExpandHeightDip);
    auto dLow = decideOnlineTransition(pLow, pLow.initialHeightDip, 600.0f);
    EXPECT_TRUE(dLow.shouldAnimateExpand && dLow.maxScrollDip > 150.0f);
    EXPECT_EQ(dLow.targetHeightDip, pLow.maxExpandHeightDip);

    RectI wordBottom{ 500, 1340, 590, 1362 };
    auto p2 = computePopupPlacement(wordBottom, mon, work, false, 96, 396.0f, 96.0f, 440.0f, 140.0f);
    EXPECT_TRUE(!p2.placedBelow && p2.anchorBottomPx <= wordBottom.top && p2.maxExpandHeightDip > 500.0f);
    auto dAbove = decideOnlineTransition(p2, p2.initialHeightDip, 380.0f);
    EXPECT_TRUE(dAbove.shouldAnimateExpand);
    EXPECT_EQ(dAbove.targetHeightDip, 380.0f);
    EXPECT_EQ(dAbove.maxScrollDip, 0.0f);
}

void testParagraphSidePlacementAndConfig() {
    RectI mon{ 0, 0, 1920, 1080 }, work{ 0, 0, 1920, 1040 };

    // 1) Paragraph in left/middle of screen -> popup placed cleanly to the RIGHT without overlap
    RectI boxLeft{ 200, 220, 760, 460 };
    auto pr = computeSidePopupPlacement(boxLeft, mon, work, false, 96, 396.0f, 96.0f, 440.0f, 120.0f);
    EXPECT_TRUE(pr.cardLeftPx >= boxLeft.right + 10);
    EXPECT_EQ(pr.cardTopPx, boxLeft.top);
    EXPECT_TRUE(pr.placedBelow && pr.maxExpandHeightDip >= 500.0f);

    // 2) Paragraph near right edge -> popup flips to the LEFT without covering the box
    RectI boxRight{ 1260, 200, 1860, 420 };
    auto pl = computeSidePopupPlacement(boxRight, mon, work, false, 96, 396.0f, 96.0f, 440.0f, 120.0f);
    EXPECT_TRUE(pl.cardLeftPx + static_cast<int>(pl.cardWidthDip) <= boxRight.left - 10);
    EXPECT_EQ(pl.cardTopPx, boxRight.top);

    // 3) Paragraph near bottom-left -> placed to the RIGHT, anchored at bottom to expand upward cleanly
    RectI boxBot{ 180, 820, 720, 1000 };
    auto pb = computeSidePopupPlacement(boxBot, mon, work, false, 96, 396.0f, 96.0f, 440.0f, 120.0f);
    EXPECT_TRUE(pb.cardLeftPx >= boxBot.right + 10);
    EXPECT_TRUE(!pb.placedBelow && pb.anchorBottomPx == boxBot.bottom && pb.maxExpandHeightDip >= 500.0f);

    // 4) Super-wide box spanning nearly full width -> falls back below/above so box stays uncovered
    RectI boxWide{ 80, 180, 1840, 360 };
    auto pw = computeSidePopupPlacement(boxWide, mon, work, false, 96, 396.0f, 96.0f, 440.0f, 120.0f);
    EXPECT_TRUE(pw.placedBelow && pw.cardTopPx >= boxWide.bottom);

    // 5) Config round-trip for paragraph translation settings (defaults + custom + explicitly disabled empty arrays)
    std::wstring cfgPath = tempTestDirW() + L"hoverdict_para_cfg_test.json";
    AppConfig c1;
    EXPECT_TRUE(c1.paragraphTranslateEnabled);
    EXPECT_EQ(c1.paragraphDragVks.size(), static_cast<size_t>(1));
    EXPECT_EQ(c1.paragraphDragVks[0], VK_XBUTTON2);
    EXPECT_EQ(formatShortcut(c1.paragraphShortcutVks), std::string("Ctrl+Shift+Q"));

    c1.paragraphDragVks = { VK_MENU, VK_RBUTTON };
    c1.paragraphShortcutVks = { VK_F8 };
    EXPECT_TRUE(saveConfig(cfgPath, c1));
    AppConfig c2;
    EXPECT_TRUE(loadConfig(cfgPath, c2));
    EXPECT_TRUE(c2.paragraphTranslateEnabled);
    EXPECT_EQ(c2.paragraphDragVks.size(), static_cast<size_t>(2));
    EXPECT_EQ(c2.paragraphDragVks[0], VK_MENU);
    EXPECT_EQ(c2.paragraphDragVks[1], VK_RBUTTON);
    EXPECT_EQ(c2.paragraphShortcutVks.size(), static_cast<size_t>(1));
    EXPECT_EQ(c2.paragraphShortcutVks[0], VK_F8);

    c2.paragraphTranslateEnabled = false;
    c2.paragraphDragVks.clear();
    c2.paragraphShortcutVks.clear();
    EXPECT_TRUE(saveConfig(cfgPath, c2));
    AppConfig c3;
    EXPECT_TRUE(loadConfig(cfgPath, c3));
    EXPECT_TRUE(!c3.paragraphTranslateEnabled);
    EXPECT_TRUE(c3.paragraphDragVks.empty());
    EXPECT_TRUE(c3.paragraphShortcutVks.empty());
    DeleteFileW(cfgPath.c_str());
}

void testTypographyInvariants() {
    using namespace ui;
    for (size_t i = 0; i < kTextRoleCount; ++i) {
        TextRole role = static_cast<TextRole>(i);
        const TextRoleSpec& spec = textRoleSpec(role);
        EXPECT_TRUE(spec.role == role && spec.sizeDip > 0.0f);
        TextStyle reg{ role, TextWeight::Regular }, semi{ role, TextWeight::Semibold };
        EXPECT_TRUE(sameMetrics(reg, semi) && reg.emphasized(true) == semi && semi.emphasized(false) == reg && reg.emphasized(true).role == role);
    }

    const TextStyle navRest = text::kNavItem(false), navSel = text::kNavItem(true);
    EXPECT_TRUE(navRest.role == TextRole::Body && navSel.role == TextRole::Body);
    EXPECT_TRUE(navRest.weight == TextWeight::Regular && navSel.weight == TextWeight::Semibold);
    EXPECT_TRUE(sameMetrics(navRest, navSel) && textRoleSpec(navRest.role).font == FontSlot::Ui);
    EXPECT_EQ(textRoleSpec(navRest.role).sizeDip, textRoleSpec(navSel.role).sizeDip);

    const StatefulText statefulTokens[] = {
        text::kNavItem, text::kListItem, text::kDropdownItem, text::kSegmentItem, text::kTileTitle
    };
    for (const auto& tok : statefulTokens) {
        EXPECT_TRUE(tok(false).role == tok(true).role && sameMetrics(tok(false), tok(true)) && textRoleSpec(tok.role).font == FontSlot::Ui);
    }
    EXPECT_TRUE(!sameMetrics(text::body(), text::badge()));
}

void testLayoutEngineInvariants() {
    auto nearEq = [](float a, float b) { return std::fabs(a - b) < 0.01f; };

    ui::VStack vs(20.0f, 100.0f, 400.0f, 12.0f);
    RectF r1 = vs.take(30.0f), r2 = vs.take(40.0f), r3 = vs.take(20.0f, 16.0f);
    EXPECT_TRUE(nearEq(r1.top, 100.0f) && nearEq(r1.bottom, 130.0f));
    EXPECT_TRUE(nearEq(r2.top, 142.0f) && nearEq(r2.bottom, 182.0f));
    EXPECT_TRUE(nearEq(r3.top, 198.0f) && nearEq(r3.bottom, 218.0f) && nearEq(vs.bottom(), 218.0f));

    ui::HStack hs({ 10.0f, 50.0f, 510.0f, 90.0f }, 10.0f);
    RectF left = hs.takeLeft(100.0f, 30.0f, ui::VAlign::Center);
    RectF right = hs.takeRight(80.0f, 30.0f, ui::VAlign::Center);
    RectF mid = hs.takeRemaining();
    EXPECT_TRUE(nearEq(left.left, 10.0f) && nearEq(left.right, 110.0f) && nearEq(left.top, 55.0f));
    EXPECT_TRUE(nearEq(right.left, 430.0f) && nearEq(right.right, 510.0f) && nearEq(right.top, 55.0f));
    EXPECT_TRUE(nearEq(mid.left, 120.0f) && nearEq(mid.right, 420.0f));

    RectF row{ 24.0f, 0.0f, 541.0f, 32.0f };
    auto cols = ui::splitColumns(row, 4, 10.0f);
    EXPECT_EQ(cols.size(), static_cast<size_t>(4));
    EXPECT_TRUE(nearEq(cols.front().left, row.left) && nearEq(cols.back().right, row.right));
    for (size_t i = 1; i < cols.size(); ++i) EXPECT_TRUE(nearEq(cols[i].left - cols[i - 1].right, 10.0f));

    ui::Grid grid(24.0f, 10.0f, 517.0f, 4, 32.0f, 8.0f, 8.0f);
    EXPECT_TRUE(nearEq(grid.cell(0).left, 24.0f) && nearEq(grid.cell(3).right, 24.0f + 517.0f) &&
                nearEq(grid.totalHeight(12), 3.0f * 32.0f + 2.0f * 8.0f));

    ui::VStack page(28.0f, 120.0f, 600.0f, 16.0f);
    ui::CardBuilder card(page, 20.0f, 18.0f, 12.0f);
    RectF hdr = card.addSectionHeader(16.0f);
    RectF bodyRow = card.body().take(48.0f);
    RectF cardR = card.finish();
    EXPECT_TRUE(nearEq(hdr.top - cardR.top, 18.0f) && nearEq(cardR.bottom - bodyRow.bottom, 18.0f) &&
                nearEq(bodyRow.left - cardR.left, 20.0f) && nearEq(cardR.right - bodyRow.right, 20.0f));

    RectF box{ 0.0f, 10.0f, 300.0f, 74.0f };
    ui::TwoLineSlot tl = ui::layoutTwoLines(box, 20.0f, 16.0f, 4.0f);
    EXPECT_TRUE(nearEq(tl.line1.top - box.top, box.bottom - tl.line2.bottom));

    RectF segTrack{ 40.0f, 100.0f, 340.0f, 134.0f };
    ui::SegmentedLayout seg = ui::layoutSegmented(segTrack, 3, 3.0f, 2.0f);
    EXPECT_EQ(seg.items.size(), static_cast<size_t>(3));
    EXPECT_TRUE(nearEq(seg.items.front().left - segTrack.left, 3.0f) &&
                nearEq(segTrack.right - seg.items.back().right, 3.0f) &&
                nearEq(seg.items.front().top - segTrack.top, 3.0f) &&
                nearEq(segTrack.bottom - seg.items.front().bottom, 3.0f));
}

void testNonBlockingUiSourceInvariants() {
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
    EXPECT_TRUE(files.size() >= 15);

    struct Rule { const char* token; const char* allowedFile; const char* reason; };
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
        std::string code = stripCppComments(std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()));
        std::string baseName = wideToUtf8(path);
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

void testWordHighlightCoreAndContentLoss() {
    EXPECT_TRUE(std::fabs(computeHighlightFadeInMs(200, 45.0f, true) - 155.0f) < 0.5f);
    EXPECT_TRUE(std::fabs(computeHighlightFadeInMs(500, 55.0f, true) - 445.0f) < 0.5f);
    float d3 = computeHighlightFadeInMs(200, 215.0f, true); EXPECT_TRUE(d3 >= 90.0f && d3 <= 100.0f);
    float d4 = computeHighlightFadeInMs(70, 50.0f, true);   EXPECT_TRUE(d4 >= 65.0f && d4 <= 75.0f);
    EXPECT_TRUE(std::fabs(computeHighlightFadeInMs(200, 0.0f, false) - 200.0f) < 0.5f);
    EXPECT_TRUE(std::fabs(computeHighlightFadeInMs(80,  0.0f, false) - 110.0f) < 0.5f);
    EXPECT_TRUE(std::fabs(computeHighlightFadeInMs(600, 0.0f, false) - 260.0f) < 0.5f);

    {
        RectI mon{ 0, 0, 2560, 1440 }, word{ 420, 310, 530, 334 };
        NaturalStrokeSpec s1 = buildNaturalStrokeSpec(word, mon, 96);
        NaturalStrokeSpec s2 = buildNaturalStrokeSpec(word, mon, 96);
        EXPECT_TRUE(s1.valid && s2.valid && std::fabs(s1.topCtrl1.y - s2.topCtrl1.y) < 1e-5f);
        EXPECT_EQ(s1.surfaceWidthPx, s2.surfaceWidthPx);
        EXPECT_EQ(s1.surfaceHeightPx, s2.surfaceHeightPx);
        EXPECT_TRUE(s1.surfaceLeftPx < word.left && s1.surfaceTopPx < word.top &&
                    s1.surfaceLeftPx + s1.surfaceWidthPx > word.right &&
                    s1.surfaceTopPx + s1.surfaceHeightPx > word.bottom &&
                    s1.topStart.x > s1.botStart.x && s1.topEnd.x > s1.botEnd.x && s1.inkRightDip > s1.inkLeftDip);

        NaturalStrokeSpec hi = buildNaturalStrokeSpec({ 600, 400, 765, 436 }, mon, 144);
        EXPECT_TRUE(hi.valid && std::fabs(hi.dpiScale - 1.5f) < 0.01f && hi.surfaceWidthPx > hi.wordLocalDip.width());

        NaturalStrokeSpec edge = buildNaturalStrokeSpec({ 0, 0, 60, 20 }, mon, 96);
        EXPECT_TRUE(edge.valid && edge.surfaceLeftPx == 0 && edge.surfaceTopPx == 0);
    }

    auto makeSyntheticWordImg = [](int w, int h, uint8_t bgR, uint8_t bgG, uint8_t bgB,
                                   uint8_t fgR, uint8_t fgG, uint8_t fgB,
                                   const std::vector<RectI>& strokes, int bgGrad = 0) {
        CapturedImage img; img.width = w; img.height = h; img.screenX = 100; img.screenY = 100; img.dpi = 96;
        img.bgra.resize(static_cast<size_t>(w) * h * 4);
        auto clampU8 = [](int v) { return static_cast<uint8_t>(std::max(0, std::min(255, v))); };
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                int d = (bgGrad * x) / std::max(1, w);
                size_t idx = (static_cast<size_t>(y) * w + x) * 4;
                img.bgra[idx] = clampU8(bgB + d); img.bgra[idx + 1] = clampU8(bgG + d);
                img.bgra[idx + 2] = clampU8(bgR + d); img.bgra[idx + 3] = 255;
            }
        }
        for (const auto& s : strokes) {
            for (int y = std::max(0, s.top); y < std::min(h, s.bottom); ++y) {
                for (int x = std::max(0, s.left); x < std::min(w, s.right); ++x) {
                    size_t idx = (static_cast<size_t>(y) * w + x) * 4;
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

    auto stL = analyzeWordBackdrop(makeSyntheticWordImg(160, 70, 248, 250, 253, 18, 24, 36, wordA), wordScreen);
    EXPECT_TRUE(!stL.isDarkBackdrop && !stL.isBlueTintedBackdrop && stL.luminance > 0.90f);
    auto stD = analyzeWordBackdrop(makeSyntheticWordImg(160, 70, 18, 22, 30, 240, 244, 250, wordA), wordScreen);
    EXPECT_TRUE(stD.isDarkBackdrop && !stD.isBlueTintedBackdrop && stD.luminance < 0.20f);
    EXPECT_TRUE(analyzeWordBackdrop(makeSyntheticWordImg(160, 70, 26, 95, 226, 255, 255, 255, wordA), wordScreen).isBlueTintedBackdrop);

    CapturedImage refImg = makeSyntheticWordImg(160, 70, 20, 24, 34, 242, 245, 252, wordA);
    WordContentSignature refSig = extractWordContentSignature(refImg, wordScreen);
    EXPECT_TRUE(refSig.valid && refSig.stdLum > 25.0f && refSig.inkPolarity > 0.5f);

    auto mSame = evaluateWordContentMatch(refSig, extractWordContentSignature(refImg, wordScreen));
    EXPECT_TRUE(mSame.verdict == ContentMatchVerdict::Intact && mSame.zncc > 0.99f);
    auto mDim = evaluateWordContentMatch(refSig, extractWordContentSignature(makeSyntheticWordImg(160, 70, 38, 42, 52, 205, 208, 214, wordA), wordScreen));
    EXPECT_TRUE(mDim.verdict == ContentMatchVerdict::Intact && mDim.zncc > 0.95f);
    auto mBg = evaluateWordContentMatch(refSig, extractWordContentSignature(makeSyntheticWordImg(160, 70, 50, 78, 92, 245, 248, 252, wordA, 45), wordScreen));
    EXPECT_EQ(mBg.verdict, ContentMatchVerdict::Intact);

    auto shift = [&](int dy) { auto v = wordA; for (auto& s : v) { s.top -= dy; s.bottom -= dy; } return v; };
    EXPECT_TRUE(evaluateWordContentMatch(refSig, extractWordContentSignature(makeSyntheticWordImg(160, 70, 20, 24, 34, 242, 245, 252, shift(7)), wordScreen)).verdict != ContentMatchVerdict::Intact);
    EXPECT_EQ(evaluateWordContentMatch(refSig, extractWordContentSignature(makeSyntheticWordImg(160, 70, 20, 24, 34, 242, 245, 252, shift(22)), wordScreen)).verdict, ContentMatchVerdict::Lost);
    EXPECT_TRUE(evaluateWordContentMatch(refSig, extractWordContentSignature(makeSyntheticWordImg(160, 70, 20, 24, 34, 242, 245, 252, wordB), wordScreen)).verdict != ContentMatchVerdict::Intact);
    EXPECT_EQ(evaluateWordContentMatch(refSig, extractWordContentSignature(makeSyntheticWordImg(160, 70, 22, 26, 36, 22, 26, 36, {}), wordScreen)).verdict, ContentMatchVerdict::Lost);

    std::wstring cfgPath = tempTestDirW() + L"hoverdict_hl_cfg_test.json";
    AppConfig defCfg; EXPECT_TRUE(defCfg.highlightPickedWord);
    defCfg.highlightPickedWord = false; EXPECT_TRUE(saveConfig(cfgPath, defCfg));
    AppConfig loadedFalse; EXPECT_TRUE(loadConfig(cfgPath, loadedFalse) && !loadedFalse.highlightPickedWord);
    defCfg.highlightPickedWord = true; EXPECT_TRUE(saveConfig(cfgPath, defCfg));
    AppConfig loadedTrue; EXPECT_TRUE(loadConfig(cfgPath, loadedTrue) && loadedTrue.highlightPickedWord);
    DeleteFileW(cfgPath.c_str());
}
