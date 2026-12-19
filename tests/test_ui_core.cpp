#include "test_harness.h"

#include "ai/ai_client.h"
#include "app/app_services.h"
#include "app/lookup_history.h"
#include "app/lookup_orchestrator.h"
#include "capture/screen_capture.h"
#include "common/async_download.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/key_codes.h"
#include "common/types.h"
#include "common/utf8.h"
#include "platform/mapped_file.h"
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
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_set>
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

void collectSourceFilesRecursive(const std::filesystem::path& dir,
                                 std::vector<std::filesystem::path>& out,
                                 bool skipPlatformSubdirs = false,
                                 bool skipMacosDir = false,
                                 bool includeObjCpp = false) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        std::error_code tEc;
        if (entry.is_directory(tEc)) {
            std::string name = toLowerAscii(pathToUtf8(entry.path().filename()));
            if (skipPlatformSubdirs && (name == "win" || name == "macos")) continue;
            if (skipMacosDir && name == "macos") continue;
            collectSourceFilesRecursive(entry.path(), out, skipPlatformSubdirs, skipMacosDir, includeObjCpp);
        } else if (entry.is_regular_file(tEc)) {
            std::string ext = toLowerAscii(pathToUtf8(entry.path().extension()));
            if (ext == ".cpp" || ext == ".h" || (includeObjCpp && ext == ".mm")) {
                out.push_back(entry.path());
            }
        }
    }
}

bool isIdentChar(char c) {
    unsigned char u = static_cast<unsigned char>(c);
    return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || u == '_';
}

} // namespace

void testPopupDynamicExpansionAndPrefetchDefaults() {
    AppConfig defCfg;
    EXPECT_EQ(defCfg.shortcutVks.size(), static_cast<size_t>(3));
    EXPECT_EQ(formatShortcut(defCfg.shortcutVks), std::string("Ctrl+Shift+Alt"));
    EXPECT_TRUE(defCfg.shouldPrefetchOnPress());

    AppConfig singleKeyCfg = defCfg;
    singleKeyCfg.shortcutVks = { KeyCode::Control };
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
    EXPECT_EQ(c1.paragraphDragVks[0], KeyCode::XButton2);
    EXPECT_EQ(formatShortcut(c1.paragraphShortcutVks), std::string("Ctrl+Shift+Q"));

    c1.paragraphDragVks = { KeyCode::Alt, KeyCode::RButton };
    c1.paragraphShortcutVks = { KeyCode::F8 };
    EXPECT_TRUE(saveConfig(cfgPath, c1));
    AppConfig c2;
    EXPECT_TRUE(loadConfig(cfgPath, c2));
    EXPECT_TRUE(c2.paragraphTranslateEnabled);
    EXPECT_EQ(c2.paragraphDragVks.size(), static_cast<size_t>(2));
    EXPECT_EQ(c2.paragraphDragVks[0], KeyCode::Alt);
    EXPECT_EQ(c2.paragraphDragVks[1], KeyCode::RButton);
    EXPECT_EQ(c2.paragraphShortcutVks.size(), static_cast<size_t>(1));
    EXPECT_EQ(c2.paragraphShortcutVks[0], KeyCode::F8);

    c2.paragraphTranslateEnabled = false;
    c2.paragraphDragVks.clear();
    c2.paragraphShortcutVks.clear();
    EXPECT_TRUE(saveConfig(cfgPath, c2));
    AppConfig c3;
    EXPECT_TRUE(loadConfig(cfgPath, c3));
    EXPECT_TRUE(!c3.paragraphTranslateEnabled);
    EXPECT_TRUE(c3.paragraphDragVks.empty());
    EXPECT_TRUE(c3.paragraphShortcutVks.empty());
    removeFileIfExistsW(cfgPath);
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
    std::filesystem::path srcRoot = fsPathFromUtf8(std::string(HOVERDICT_SOURCE_DIR) + "/src");
#else
    std::filesystem::path srcRoot = fsPathFromUtf8("src");
#endif
    std::filesystem::path uiWinDir = srcRoot / "ui" / "win";
    std::vector<std::filesystem::path> uiWinFiles;
    collectSourceFilesRecursive(uiWinDir, uiWinFiles);
    EXPECT_TRUE(uiWinFiles.size() >= 15);

    struct Rule { const char* token; const char* allowedFile; const char* reason; };
    const Rule winUiRules[] = {
        { "D2D1_RENDER_TARGET_TYPE_DEFAULT",  nullptr,            "GDI-backed UI render targets must use SOFTWARE via ui::createUiDCRenderTarget" },
        { "D2D1_RENDER_TARGET_TYPE_HARDWARE", nullptr,            "UI DC render targets must never create hardware D3D/DXGI devices on UI thread" },
        { "D3D11CreateDevice",                nullptr,            "D3D11 device creation is forbidden in src/ui/win/ (stalls UI/DWM during Vulkan load)" },
        { "CreateDCRenderTarget(",            "design_system.cpp","Route all UI DCRenderTarget creation through ui::createUiDCRenderTarget" },
        { "WaitForSingleObject(",             nullptr,            "Synchronous WaitForSingleObject is forbidden in src/ui/win/" },
        { "Sleep(",                           nullptr,            "Synchronous Sleep is forbidden in src/ui/win/" },
        { "stopManagedLlama(",                nullptr,            "Managed llama-server shutdown must run off the UI thread" },
    };

    auto checkRules = [](const std::vector<std::filesystem::path>& fileList, const Rule* ruleArr, size_t ruleCnt, const char* domain) {
        for (const auto& path : fileList) {
            std::ifstream f(path, std::ios::binary);
            EXPECT_TRUE(f.good());
            std::string code = stripCppComments(std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()));
            std::string baseName = pathToUtf8(path.filename());
            for (size_t ri = 0; ri < ruleCnt; ++ri) {
                const auto& r = ruleArr[ri];
                if (r.allowedFile && asciiCaseInsensitiveEquals(baseName, r.allowedFile)) continue;
                if (code.find(r.token) != std::string::npos) {
                    std::cerr << "[FAIL] " << domain << " invariant violated in " << baseName
                              << ": forbidden token '" << r.token << "' (" << r.reason << ")\n";
                    ++gFailures;
                }
            }
        }
    };

    checkRules(uiWinFiles, winUiRules, std::size(winUiRules), "Win32 UI non-blocking");

    // Ban hardcoded <50ms SetTimer(..., <literal_ms>, ...) animation framerate caps in src/ui/win/
    // (all animation/drag pacers must use VsyncFramePacer with 1000 / refreshHz() fallback).
    for (const auto& path : uiWinFiles) {
        std::ifstream f(path, std::ios::binary);
        if (!f.good()) continue;
        std::string code = stripCppComments(std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()));
        std::string baseName = pathToUtf8(path.filename());
        size_t pos = 0;
        while ((pos = code.find("SetTimer(", pos)) != std::string::npos) {
            pos += 9;
            int depth = 1, commaIdx = 0;
            std::string thirdArg;
            for (size_t i = pos; i < code.size() && depth > 0; ++i) {
                char c = code[i];
                if (c == '(') ++depth;
                else if (c == ')') --depth;
                else if (c == ',' && depth == 1) ++commaIdx;
                else if (depth == 1 && commaIdx == 2) thirdArg.push_back(c);
            }
            std::string trimmed = trimAscii(thirdArg);
            if (!trimmed.empty() && std::isdigit(static_cast<unsigned char>(trimmed[0]))) {
                long msVal = std::strtol(trimmed.c_str(), nullptr, 10);
                if (msVal > 0 && msVal < 50) {
                    std::cerr << "[FAIL] Win32 UI native-Hz invariant violated in " << baseName
                              << ": hardcoded SetTimer interval " << msVal
                              << "ms (<50ms animation cap; use VsyncFramePacer + 1000 / refreshHz() fallback)\n";
                    ++gFailures;
                }
            }
        }
    }

    // Ban hardcoded 60Hz NSTimer / 16.6ms animation framerate caps in src/ui/macos/
    // (all macOS UI animations must use macui::MacDisplayFramePacer).
    std::vector<std::filesystem::path> macUiFiles;
    collectSourceFilesRecursive(srcRoot / "ui" / "macos", macUiFiles, false, false, /*includeObjCpp=*/true);
    EXPECT_TRUE(macUiFiles.size() >= 8);
    const Rule macUiRules[] = {
        { "1.0 / 60.0",   nullptr, "Hardcoded 60Hz NSTimer caps are forbidden in src/ui/macos/; use macui::MacDisplayFramePacer" },
        { "1.0/60.0",     nullptr, "Hardcoded 60Hz NSTimer caps are forbidden in src/ui/macos/; use macui::MacDisplayFramePacer" },
        { "1.0f / 60.0f", nullptr, "Hardcoded 60Hz timer caps are forbidden in src/ui/macos/; use macui::MacDisplayFramePacer" },
        { "0.016",        nullptr, "Hardcoded ~16.6ms (60Hz) timer intervals are forbidden in src/ui/macos/; use macui::MacDisplayFramePacer" },
    };
    checkRules(macUiFiles, macUiRules, std::size(macUiRules), "macOS UI native-Hz");

    std::vector<std::filesystem::path> nonMacUiFiles;
    collectSourceFilesRecursive(srcRoot / "ui", nonMacUiFiles, /*skipPlatformSubdirs=*/false, /*skipMacosDir=*/true);
    EXPECT_TRUE(nonMacUiFiles.size() >= 18);
    const Rule uiDiskRules[] = {
        { "scanInstalledModels(", "settings_widgets.cpp", "Model directory scans must run off the UI thread via settings_ui::scanModelsOnWorker" },
        { "findInstalledPath(",   nullptr,                "Synchronous dictionary path probes are forbidden in src/ui/; use single-pass worker discovery" },
    };
    checkRules(nonMacUiFiles, uiDiskRules, std::size(uiDiskRules), "UI zero-sync-disk-scan");

    std::vector<std::filesystem::path> allUiFiles;
    collectSourceFilesRecursive(srcRoot / "ui", allUiFiles, false, false, true);
    EXPECT_TRUE(allUiFiles.size() >= 20);
    const Rule crossUiRules[] = {
        { ".detach(",          nullptr, "UI async tasks must use JoinableTaskGroup or GCD queues, never detached threads" },
        { "saveConfig(",       nullptr, "Config disk persistence must run on AppServices::bgWorker, not UI code" },
        { "saveConfigUtf8(",   nullptr, "Config disk persistence must run on AppServices::bgWorker, not UI code" },
        { "stopManagedLlama(", nullptr, "Managed llama-server shutdown must run off the UI thread" },
    };
    checkRules(allUiFiles, crossUiRules, std::size(crossUiRules), "Cross-platform UI non-blocking");

    std::vector<std::filesystem::path> allInputFiles;
    collectSourceFilesRecursive(srcRoot / "input", allInputFiles, false, false, true);
    EXPECT_TRUE(allInputFiles.size() >= 4);
    const Rule inputHookRules[] = {
        { ".detach(",              nullptr, "Input hook layer must never spawn detached threads" },
        { "SetupDiGetClassDevs",   nullptr, "SetupAPI PnP registry enumeration is forbidden in input hook layer (risks LowLevelHooksTimeout)" },
        { "CGEventCreate(nullptr)",nullptr, "Use CGEventGetLocation(event) or display cursor query instead of CGEventCreate(nullptr) IPC in event taps" },
    };
    checkRules(allInputFiles, inputHookRules, std::size(inputHookRules), "Input hook non-blocking");
}

void testCrossPlatformSourceInvariants() {
#ifdef HOVERDICT_SOURCE_DIR
    std::filesystem::path srcRoot = fsPathFromUtf8(std::string(HOVERDICT_SOURCE_DIR) + "/src");
#else
    std::filesystem::path srcRoot = fsPathFromUtf8("src");
#endif
    const char* sharedDirs[] = {
        "common", "dict", "ocr", "ai", "input", "capture", "audio", "caption", "app", "ui", "platform"
    };
    std::vector<std::filesystem::path> sharedFiles;
    for (const char* d : sharedDirs) {
        collectSourceFilesRecursive(srcRoot / d, sharedFiles, /*skipPlatformSubdirs=*/true);
    }
    EXPECT_TRUE(sharedFiles.size() >= 40);

    struct PortableRule { const char* token; const char* reason; };
    const PortableRule rules[] = {
        { "<windows.h>",       "Shared layer must not include <windows.h>; route OS calls through src/platform/" },
        { "<winsock2.h>",      "Shared layer must not include Winsock headers" },
        { "<winhttp.h>",       "Shared layer must not include WinHTTP headers" },
        { "<wincodec.h>",      "Shared layer must not include WIC headers; use platform::encodeBgraToJpeg" },
        { "<d2d1.h>",          "Shared layer must not include Direct2D headers" },
        { "CreateFileW(",      "Shared layer must use std::filesystem or platform::MappedFile" },
        { "DeleteFileW(",      "Shared layer must use fs_utils.h / std::filesystem" },
        { "MoveFileExW(",      "Shared layer must use atomicReplaceFileW / std::filesystem" },
        { "FindFirstFileW(",   "Shared layer must use std::filesystem::directory_iterator" },
        { "GetTickCount64(",   "Shared layer must use platform::monotonicMs()" },
        { "Sleep(",            "Shared layer must use platform::sleepMs()" },
        { "_stricmp(",         "Shared layer must use asciiCaseInsensitiveEquals / toLowerAscii" },
        { "_wcsicmp(",         "Shared layer must use portable case-folding" },
        { "_wfsopen(",         "Shared layer must use platform::openLogFile / std::fstream" },
        { "_wfopen_s(",        "Shared layer must use std::ifstream / std::ofstream with fsPathFromWide" },
        { "VK_CONTROL",        "Shared layer must use hoverdict::KeyCode constants" },
        { "WM_APP",            "Shared layer must not depend on Win32 WM_APP message IDs" },
    };

    for (const auto& path : sharedFiles) {
        std::ifstream f(path, std::ios::binary);
        EXPECT_TRUE(f.good());
        std::string code = stripCppComments(std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()));
        std::string relName = pathToUtf8(path);

        for (const auto& r : rules) {
            if (code.find(r.token) != std::string::npos) {
                std::cerr << "[FAIL] Cross-platform invariant violated in " << relName
                          << ": forbidden Windows/MSVC token '" << r.token << "' (" << r.reason << ")\n";
                ++gFailures;
            }
        }
    }
}

void testStructuralCodebaseInvariants() {
#ifdef HOVERDICT_SOURCE_DIR
    std::filesystem::path repoRoot = fsPathFromUtf8(std::string(HOVERDICT_SOURCE_DIR));
#else
    std::filesystem::path repoRoot = fsPathFromUtf8(".");
#endif
    std::filesystem::path srcRoot = repoRoot / "src";
    std::filesystem::path testsRoot = repoRoot / "tests";

    // 1. File-size ceiling: keep every non-macOS C++ implementation file modular (<= 1,050 lines)
    //    so both humans and coding agents can read and edit modules cleanly in one context window.
    constexpr size_t kMaxCppLines = 1050;
    std::vector<std::filesystem::path> nonMacFiles;
    collectSourceFilesRecursive(srcRoot, nonMacFiles, /*skipPlatformSubdirs=*/false, /*skipMacosDir=*/true);
    size_t checkedCpp = 0;
    for (const auto& path : nonMacFiles) {
        if (!asciiCaseInsensitiveEquals(pathToUtf8(path.extension()), ".cpp")) continue;
        ++checkedCpp;
        std::ifstream f(path, std::ios::binary);
        EXPECT_TRUE(f.good());
        std::string raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        size_t lines = 0;
        for (char c : raw) if (c == '\n') ++lines;
        if (!raw.empty() && raw.back() != '\n') ++lines;
        if (lines > kMaxCppLines) {
            std::cerr << "[FAIL] Structural file-size ceiling exceeded in " << pathToUtf8(path)
                      << ": " << lines << " lines (limit: " << kMaxCppLines << ")\n";
            ++gFailures;
        }
    }
    EXPECT_TRUE(checkedCpp >= 50);

    // 2. Zero dead i18n StrId keys: every key declared in i18n_en.inc must be referenced outside i18n tables.
    std::vector<std::string> declaredKeys;
    {
        std::ifstream inc(srcRoot / "common" / "i18n_en.inc", std::ios::binary);
        EXPECT_TRUE(inc.good());
        std::string line;
        while (std::getline(inc, line)) {
            size_t pos = line.find("HOVERDICT_STR(");
            if (pos == std::string::npos) continue;
            pos += 14;
            while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) ++pos;
            size_t start = pos;
            while (pos < line.size() && isIdentChar(line[pos])) ++pos;
            if (pos > start) declaredKeys.push_back(line.substr(start, pos - start));
        }
    }
    EXPECT_TRUE(declaredKeys.size() >= 300);

    std::vector<std::filesystem::path> allCodeFiles;
    collectSourceFilesRecursive(srcRoot, allCodeFiles, false, false, /*includeObjCpp=*/true);
    collectSourceFilesRecursive(testsRoot, allCodeFiles, false, false, /*includeObjCpp=*/true);

    std::unordered_set<std::string> usedKeys;
    usedKeys.reserve(declaredKeys.size() * 2);
    for (const auto& path : allCodeFiles) {
        std::string base = toLowerAscii(pathToUtf8(path.filename()));
        if (base == "i18n.h" || base == "i18n_zh.cpp" || base == "i18n_tr.cpp" || base == "i18n_locales.cpp") {
            continue;
        }
        std::ifstream f(path, std::ios::binary);
        if (!f.good()) continue;
        std::string code = stripCppComments(std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()));
        size_t pos = 0;
        while ((pos = code.find("StrId::", pos)) != std::string::npos) {
            pos += 7;
            size_t start = pos;
            while (pos < code.size() && isIdentChar(code[pos])) ++pos;
            if (pos > start) usedKeys.insert(code.substr(start, pos - start));
        }
    }
    for (const auto& key : declaredKeys) {
        if (usedKeys.find(key) == usedKeys.end()) {
            std::cerr << "[FAIL] Dead i18n key in src/common/i18n_en.inc (0 callers): StrId::" << key << "\n";
            ++gFailures;
        }
    }

    // 3. Module encapsulation: ai/ai_internal.h is strictly private to src/ai/ (must not leak into other src/ modules).
    std::vector<std::filesystem::path> allSrcFiles;
    collectSourceFilesRecursive(srcRoot, allSrcFiles, false, false, /*includeObjCpp=*/true);
    const std::filesystem::path aiDirNorm = (srcRoot / "ai").lexically_normal();
    const std::string aiPrefix = toLowerAscii(pathToUtf8(aiDirNorm));
    for (const auto& path : allSrcFiles) {
        std::string normStr = toLowerAscii(pathToUtf8(path.lexically_normal()));
        bool inAiDir = (normStr.size() > aiPrefix.size() &&
                        normStr.compare(0, aiPrefix.size(), aiPrefix) == 0 &&
                        (normStr[aiPrefix.size()] == '/' || normStr[aiPrefix.size()] == '\\'));
        if (inAiDir) continue;
        std::ifstream f(path, std::ios::binary);
        if (!f.good()) continue;
        std::string code = stripCppComments(std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()));
        if (code.find("ai/ai_internal.h") != std::string::npos || code.find("ai\\ai_internal.h") != std::string::npos) {
            std::cerr << "[FAIL] Module encapsulation violated in " << pathToUtf8(path)
                      << ": forbidden include of private header 'ai/ai_internal.h' outside src/ai/\n";
            ++gFailures;
        }
    }
}

void testPlatformAndVlmEncoder() {
    // 1. Theme palette invariants (shared dark & light brand colors)
    auto darkPal = ui::getThemePalette(true);
    auto lightPal = ui::getThemePalette(false);
    EXPECT_TRUE(darkPal.canvasBg.r < 0.2f && lightPal.canvasBg.r > 0.9f);
    EXPECT_TRUE(darkPal.textPrimary.r > 0.9f && lightPal.textPrimary.r < 0.2f);
    EXPECT_TRUE(ui::resolveDarkTheme("dark") && !ui::resolveDarkTheme("light"));

    // 2. Monotonic clock + CJK Traditional->Simplified transform
    uint64_t t0 = platform::monotonicMs();
    platform::sleepMs(15);
    uint64_t t1 = platform::monotonicMs();
    EXPECT_TRUE(t1 >= t0);
    EXPECT_EQ(platform::toSimplifiedChineseCodepoint(0x6642u), 0x65F6u); // 時 -> 时
    EXPECT_EQ(platform::toSimplifiedChineseCodepoint('A'), static_cast<uint32_t>('A'));

    // 3. MappedFile round-trip
    std::wstring tmpMap = tempTestDirW() + L"hoverdict_test_mmap.bin";
    const std::string payload = "HoverDict-MappedFile-CrossPlatform-Test-Payload-1234567890";
    {
        std::ofstream ofs(fsPathFromWide(tmpMap), std::ios::binary | std::ios::trunc);
        ofs.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    }
    {
        platform::MappedFile mf;
        EXPECT_TRUE(mf.open(wideToUtf8(tmpMap)));
        EXPECT_TRUE(mf.isOpen());
        EXPECT_EQ(mf.size(), static_cast<uint64_t>(payload.size()));
        EXPECT_EQ(std::string(reinterpret_cast<const char*>(mf.data()), static_cast<size_t>(mf.size())), payload);
        mf.close();
        EXPECT_TRUE(!mf.isOpen());
    }
    removeFileIfExistsW(tmpMap);

    // 4. Shared VLM image encoder + OS JPEG codec (WIC on Win, ImageIO on macOS)
    platform::ScopedThreadInit comInit(true);
    CapturedImage img;
    img.width = 320;
    img.height = 200;
    img.dpi = 96;
    img.cursorX = 160;
    img.cursorY = 100;
    img.bgra.assign(static_cast<size_t>(img.width) * img.height * 4, 220);
    for (int y = 90; y < 110; ++y) {
        for (int x = 140; x < 180; ++x) {
            size_t idx = (static_cast<size_t>(y) * img.width + x) * 4;
            img.bgra[idx] = 20; img.bgra[idx + 1] = 25; img.bgra[idx + 2] = 35; img.bgra[idx + 3] = 255;
        }
    }
    std::vector<uint8_t> roiJpeg, regJpeg;
    EXPECT_TRUE(IScreenCapture::encodeRoiWithCursorMarkerJpeg(img, roiJpeg, 320, 82, nullptr, VlmCropMode::ProseParagraph, 260, 18));
    EXPECT_TRUE(roiJpeg.size() > 256 && roiJpeg[0] == 0xFF && roiJpeg[1] == 0xD8);
    EXPECT_TRUE(IScreenCapture::encodeRegionJpeg(img, regJpeg, 320, 200, 85));
    EXPECT_TRUE(regJpeg.size() > 256 && regJpeg[0] == 0xFF && regJpeg[1] == 0xD8);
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
    // Web-link bottom hover underline alters bottom rows while keeping upper 75% glyph strokes intact -> stays Intact!
    {
        auto underlinedA = wordA;
        underlinedA.push_back({ 20, 41, 120, 45 });
        auto mUnderline = evaluateWordContentMatch(
            refSig, extractWordContentSignature(makeSyntheticWordImg(160, 70, 20, 24, 34, 242, 245, 252, underlinedA), wordScreen));
        EXPECT_EQ(mUnderline.verdict, ContentMatchVerdict::Intact);
    }

    auto shift = [&](int dy) { auto v = wordA; for (auto& s : v) { s.top -= dy; s.bottom -= dy; } return v; };
    EXPECT_TRUE(evaluateWordContentMatch(refSig, extractWordContentSignature(makeSyntheticWordImg(160, 70, 20, 24, 34, 242, 245, 252, shift(7)), wordScreen)).verdict != ContentMatchVerdict::Intact);
    EXPECT_EQ(evaluateWordContentMatch(refSig, extractWordContentSignature(makeSyntheticWordImg(160, 70, 20, 24, 34, 242, 245, 252, shift(22)), wordScreen)).verdict, ContentMatchVerdict::Lost);
    EXPECT_TRUE(evaluateWordContentMatch(refSig, extractWordContentSignature(makeSyntheticWordImg(160, 70, 20, 24, 34, 242, 245, 252, wordB), wordScreen)).verdict != ContentMatchVerdict::Intact);
    EXPECT_EQ(evaluateWordContentMatch(refSig, extractWordContentSignature(makeSyntheticWordImg(160, 70, 22, 26, 36, 22, 26, 36, {}), wordScreen)).verdict, ContentMatchVerdict::Lost);

    // Retina pixelScale=2.0 coordinate consistency (screen coords in macOS global points with dpi=96,
    // pixel buffer at full 2x Retina resolution): backdrop, content signature, & stroke geometry must align cleanly.
    {
        CapturedImage retImg;
        retImg.screenX = 100;
        retImg.screenY = 100;
        retImg.cursorX = 160;
        retImg.cursorY = 130;
        retImg.dpi = 96;
        retImg.pixelScale = 2.0f;
        retImg.width = 240;  // 120 pt * 2x
        retImg.height = 120; // 60 pt * 2x
        retImg.bgra.assign(static_cast<size_t>(retImg.width) * retImg.height * 4, 255);
        // Paint dark backdrop (22, 26, 36) everywhere, and bright glyph bars around point rect (140..180, 122..138)
        for (int y = 0; y < retImg.height; ++y) {
            for (int x = 0; x < retImg.width; ++x) {
                size_t idx = (static_cast<size_t>(y) * retImg.width + x) * 4;
                retImg.bgra[idx + 0] = 36; retImg.bgra[idx + 1] = 26; retImg.bgra[idx + 2] = 22; retImg.bgra[idx + 3] = 255;
            }
        }
        // Point rect {140, 122, 180, 138} maps to pixel rect {80..160, 44..76} inside retImg!
        for (int py = 50; py < 70; ++py) {
            for (int px = 90; px < 150; px += 8) {
                for (int dx = 0; dx < 3; ++dx) {
                    size_t idx = (static_cast<size_t>(py) * retImg.width + (px + dx)) * 4;
                    retImg.bgra[idx + 0] = 245; retImg.bgra[idx + 1] = 245; retImg.bgra[idx + 2] = 245; retImg.bgra[idx + 3] = 255;
                }
            }
        }
        RectI wordPts{ 140, 122, 180, 138 };
        WordBackdropStyle rBg = analyzeWordBackdrop(retImg, wordPts);
        EXPECT_TRUE(rBg.isDarkBackdrop);

        WordContentSignature rSig = extractWordContentSignature(retImg, wordPts);
        EXPECT_TRUE(rSig.valid && rSig.stdLum > 20.0f && rSig.inkPolarity > 0.5f);
        EXPECT_TRUE(rSig.sampleRect.left >= 136 && rSig.sampleRect.right <= 184);

        NaturalStrokeSpec rStroke = buildNaturalStrokeSpec(wordPts, { 0, 0, 1440, 900 }, retImg.dpi);
        EXPECT_TRUE(rStroke.valid && rStroke.surfaceWidthPx > wordPts.width() && rStroke.surfaceWidthPx < 120);

        PopupPlacement rPl = computePopupPlacement(wordPts, { 0, 0, 1440, 900 }, { 0, 25, 1440, 860 },
                                                   false, retImg.dpi, 396.0f, 96.0f, 440.0f, 150.0f);
        EXPECT_TRUE(rPl.placedBelow && rPl.cardTopPx >= wordPts.bottom && rPl.maxExpandHeightDip >= 440.0f);
    }

    std::wstring cfgPath = tempTestDirW() + L"hoverdict_hl_cfg_test.json";
    AppConfig defCfg; EXPECT_TRUE(defCfg.highlightPickedWord);
    defCfg.highlightPickedWord = false; EXPECT_TRUE(saveConfig(cfgPath, defCfg));
    AppConfig loadedFalse; EXPECT_TRUE(loadConfig(cfgPath, loadedFalse) && !loadedFalse.highlightPickedWord);
    defCfg.highlightPickedWord = true; EXPECT_TRUE(saveConfig(cfgPath, defCfg));
    AppConfig loadedTrue; EXPECT_TRUE(loadConfig(cfgPath, loadedTrue) && loadedTrue.highlightPickedWord);
    removeFileIfExistsW(cfgPath);
}

void testLookupHistoryAndFullExpandModel() {
    // 1) DictCollapsePolicy::FullExpand never collapses large multi-dict entries with appendices
    DictEntry rich;
    rich.found = true;
    rich.headword = "run";
    rich.phonetic = "r\xCA\x8Cn";
    rich.tags = "CET4";
    DictSourceBlock b1;
    b1.source = "Oxford Dictionary of English";
    b1.headword = "run";
    b1.fullSections.push_back({ "v.", {
        "1 move at a speed faster than a walk, never having both or all the feet on the ground at the same time.",
        "\xE2\x96\xB8 the dog ran across the road",
        "2 pass or cause to pass quickly or smoothly in a particular direction.",
        "\xE2\x96\xB8 he ran his eyes over the page",
        "3 be in charge of; manage a business or system.",
        "4 continue or be valid for a specified period of time."
    }});
    b1.fullSections.push_back({ "PHRASES", {
        "\xE2\x80\xA2 in the long run: over or after a long period of time.",
        "\xE2\x80\xA2 on the run: trying to avoid being captured."
    }});
    b1.fullSections.push_back({ "ORIGIN", {
        "Old English rinnan, of Germanic origin."
    }});
    DictSourceBlock b2;
    b2.source = "ECDICT Core";
    b2.headword = "run";
    b2.senses.push_back({ "v.", "\xE8\xB7\x91\xEF\xBC\x9B\xE8\xBF\x90\xE8\xA1\x8C\xEF\xBC\x9B\xE7\xBB\x8F\xE8\x90\xA5", "move fast" });
    rich.dictBlocks = { b1, b2 };

    auto compact = ui::buildDictCardModel(rich, "Simplified Chinese", UiLang::En, {}, ui::DictCollapsePolicy::CompactPopup);
    EXPECT_TRUE(!compact.fullExpanded);
    EXPECT_EQ(compact.blocks.size(), static_cast<size_t>(2));
    EXPECT_TRUE(compact.blocks[0].canExpand && !compact.blocks[0].expanded);
    EXPECT_TRUE(compact.blocks[0].hiddenLineCount > 0);

    auto full = ui::buildDictCardModel(rich, "Simplified Chinese", UiLang::En, {}, ui::DictCollapsePolicy::FullExpand);
    EXPECT_TRUE(full.fullExpanded);
    EXPECT_EQ(full.blocks.size(), static_cast<size_t>(2));
    EXPECT_TRUE(!full.blocks[0].canExpand && full.blocks[0].expanded && full.blocks[0].hiddenLineCount == 0);
    EXPECT_TRUE(full.blocks[0].lines.size() == 11); // 6 v. lines + PHRASES hdr + 2 phrases + ORIGIN hdr + 1 origin
    EXPECT_TRUE(!full.blocks[1].canExpand && full.blocks[1].expanded);

    // 2) LookupHistoryStore: per-word dedup, pickup counts, distinct newest-first contexts, typo fix & v1 migration
    LookupHistoryStore store(5);

    // Sentence similarity helper distinguishes near-duplicate OCR jitter from drastically different sentences
    EXPECT_TRUE(LookupHistoryStore::areSentencesSimilar(
        "\xE9\xBB\x91\xE4\xBA\xBA\xE5\x8F\x91\xE8\xA8\x80\xEF\xBC\x8C\xE4\xB8\x8D\xE7\x9F\xA5\xE9\x81\x93\xE6\x80\x8E\xE4\xB9\x88\xE6\x89\xBE\xE6\x9D\xA5\xE7\x9A\x84\xEF\xBC\x8C\xE5\xA4\xA7\xE5\xAE\xB6\xE5\xA4\xA7\xE5\x96\x8A" "Juestic\xEF\xBC\x81\xE8\xA2\xAB\xE8\xBD\xB0\xE4\xB8\x8B\xE5\x8E\xBB\xE4\xBA\x86\xE3\x80\x82",
        "\xE4\xB8\x8D\xE7\x9F\xA5\xE9\x81\x93\xE6\x80\x8E\xE4\xB9\x88\xE6\x89\xBE\xE6\x9D\xA5\xE7\x9A\x84\xEF\xBC\x8C\xE5\xA4\xA7\xE5\xAE\xB6\xE5\xA4\xA7\xE5\x96\x8A Juestic\xEF\xBC\x81\xE8\xA2\xAB\xE8\xBD\xB0\xE4\xB8\x8B\xE5\x8E\xBB\xE4\xBA\x86\xE3\x80\x82"));
    EXPECT_TRUE(!LookupHistoryStore::areSentencesSimilar(
        "The ephemeral beauty of cherry blossoms fades within days.",
        "Ephemeral ports are allocated dynamically by the OS."));

    OcrHit hit1;
    hit1.found = true;
    hit1.word = "ephemeral";
    hit1.hasSentenceContext = true;
    hit1.sentence = "The ephemeral beauty of cherry blossoms fades within days.";
    DictEntry de1;
    de1.found = true;
    de1.headword = "ephemeral";
    de1.senses.push_back({ "adj.", "\xE7\x9F\xAD\xE6\x9A\x82\xE7\x9A\x84", "short-lived" });

    uint64_t id1 = store.recordHoverOffline(101, hit1, de1, "Simplified Chinese", 1700000000000LL);
    EXPECT_TRUE(id1 != 0 && store.size() == 1);
    EXPECT_TRUE(!store.findById(id1)->hasAi);
    EXPECT_EQ(store.findById(id1)->lookupCount, 1);
    EXPECT_EQ(store.findById(id1)->contexts.size(), static_cast<size_t>(1));

    AiExplainResult ai1;
    ai1.ok = true;
    ai1.word = "ephemeral";
    ai1.providerLabel = "Local VLM";
    ai1.contextMeaning = "\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D\xE7\x9A\x84";
    ai1.sentence = highlightWordInSentence(hit1.sentence, "ephemeral");
    ai1.translation = parseHighlightMarkers("\xE6\xA8\xB1\xE8\x8A\xB1[[\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D]]\xE7\x9A\x84\xE7\xBE\x8E\xE5\x9C\xA8\xE5\x87\xA0\xE5\xA4\xA9\xE5\x86\x85\xE6\xB6\x88\xE9\x80\x9D\xE3\x80\x82");
    uint64_t aiId1 = store.updateHoverAi(101, ai1, &de1, "Simplified Chinese", 1700000001000LL);
    EXPECT_EQ(aiId1, id1);
    EXPECT_EQ(store.findById(id1)->lookupCount, 1); // Same reqId never double-counts!
    EXPECT_TRUE(store.findById(id1)->hasAi);
    EXPECT_EQ(store.findById(id1)->ai.contextMeaning, ai1.contextMeaning);
    EXPECT_EQ(store.findById(id1)->contexts.size(), static_cast<size_t>(1));

    auto aligns = resolveWordAlignments(ai1.sentence, ai1.translation, { { "ephemeral", "\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D" } });
    EXPECT_EQ(store.updateHoverAlignments(101, aligns), id1);
    EXPECT_EQ(store.findById(id1)->ai.alignments.size(), static_cast<size_t>(1));

    // Re-picking the same word in the SAME sentence increments lookupCount without duplicating context or losing cached AI
    uint64_t id1Dup = store.recordHoverOffline(102, hit1, de1, "Simplified Chinese", 1700000005000LL);
    EXPECT_EQ(id1Dup, id1);
    EXPECT_EQ(store.size(), static_cast<size_t>(1));
    EXPECT_EQ(store.findById(id1)->lookupCount, 2);
    EXPECT_EQ(store.findById(id1)->contexts.size(), static_cast<size_t>(1));
    EXPECT_TRUE(store.findById(id1)->hasAi);

    // Picking the same word in a DRASTICALLY DIFFERENT sentence replaces the single word pill,
    // increments lookupCount, and stores BOTH contexts sorted newest-first!
    OcrHit hit2 = hit1;
    hit2.word = "Ephemeral";
    hit2.sentence = "Ephemeral ports are allocated dynamically by the OS.";
    uint64_t id2 = store.recordHoverOffline(103, hit2, de1, "Simplified Chinese", 1700000010000LL);
    EXPECT_EQ(id2, id1);
    EXPECT_EQ(store.size(), static_cast<size_t>(1));
    EXPECT_EQ(store.findById(id1)->lookupCount, 3);
    EXPECT_EQ(store.findById(id1)->contexts.size(), static_cast<size_t>(2));
    AiExplainResult ai2;
    ai2.ok = true;
    ai2.word = "Ephemeral";
    ai2.contextMeaning = "\xE4\xB8\xB4\xE6\x97\xB6\xE7\xAB\xAF\xE5\x8F\xA3\xE7\x9A\x84";
    ai2.sentence = highlightWordInSentence(hit2.sentence, "Ephemeral");
    EXPECT_EQ(store.updateHoverAi(103, ai2, &de1, "Simplified Chinese", 1700000011000LL), id1);
    EXPECT_EQ(store.findById(id1)->contexts.size(), static_cast<size_t>(2));
    EXPECT_EQ(store.findById(id1)->contexts[0].ai.contextMeaning, ai2.contextMeaning); // Latest on top!
    EXPECT_EQ(store.findById(id1)->contexts[1].ai.contextMeaning, ai1.contextMeaning); // Older below!
    EXPECT_EQ(store.findById(id1)->contexts[1].ai.alignments.size(), static_cast<size_t>(1));

    // Typo correction stores ONLY the corrected word in history (never leaves the misspelled word behind)
    OcrHit hitTypo;
    hitTypo.found = true;
    hitTypo.word = "Juestic";
    hitTypo.hasSentenceContext = true;
    hitTypo.sentence = "Everyone shouted Juestic in the hall.";
    DictEntry deMiss; deMiss.found = false; deMiss.headword = "Juestic";
    uint64_t tmpTypoId = store.recordHoverOffline(105, hitTypo, deMiss, "Simplified Chinese", 1700000015000LL);
    EXPECT_TRUE(tmpTypoId != 0 && store.size() == 2);
    DictEntry deJustice; deJustice.found = true; deJustice.headword = "justice"; deJustice.typoOriginal = "Juestic";
    AiExplainResult aiTypo;
    aiTypo.ok = true;
    aiTypo.word = "justice";
    aiTypo.typoOf = "Juestic";
    aiTypo.contextMeaning = "\xE6\xAD\xA3\xE4\xB9\x89";
    aiTypo.sentence = highlightWordInSentence(hitTypo.sentence, "Juestic");
    uint64_t fixedId = store.updateHoverAi(105, aiTypo, &deJustice, "Simplified Chinese", 1700000016000LL);
    EXPECT_TRUE(fixedId != 0 && store.size() == 2);
    EXPECT_EQ(store.items()[0].query, std::string("justice"));
    EXPECT_TRUE(store.items()[0].ai.typoOf.empty());
    EXPECT_TRUE(store.findById(tmpTypoId) == nullptr); // Misspelled "Juestic" removed!

    // Vision fallback (updateHoverAi with no prior offline record) creates a new entry
    AiExplainResult aiVis;
    aiVis.ok = true;
    aiVis.word = "\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C";
    aiVis.contextMeaning = "neural network";
    aiVis.providerLabel = "Cloud VLM";
    uint64_t id3 = store.updateHoverAi(104, aiVis, nullptr, "English", 1700000020000LL);
    EXPECT_TRUE(id3 != 0 && store.size() == 3);
    EXPECT_EQ(store.items()[0].id, id3);

    // Manual search + cached AI update
    uint64_t id4 = store.recordManualSearch(201, "resilient", false, nullptr, "Simplified Chinese", 1700000030000LL);
    EXPECT_TRUE(id4 != 0 && store.size() == 4);
    AiExplainResult aiMan;
    aiMan.ok = true;
    aiMan.word = "resilient";
    aiMan.contextMeaning = "\xE6\x9C\x89\xE9\x9F\xA7\xE6\x80\xA7\xE7\x9A\x84";
    EXPECT_EQ(store.updateManualAi(201, aiMan, nullptr, "Simplified Chinese"), id4);
    EXPECT_TRUE(store.findById(id4)->hasAi);

    // Manual search typo correction ('homeostacis' -> 'homeostasis') deletes temporary misspelling
    DictEntry deHomeoMiss; deHomeoMiss.found = false; deHomeoMiss.headword = "homeostacis";
    DictEntry deHomeo; deHomeo.found = true; deHomeo.headword = "homeostasis"; deHomeo.typoOriginal = "homeostacis";
    uint64_t tmpManTypoId = store.recordManualSearch(205, "homeostacis", false, &deHomeoMiss, "Simplified Chinese", 1700000035000LL);
    EXPECT_TRUE(tmpManTypoId != 0 && store.size() == 5);
    AiExplainResult aiHomeo;
    aiHomeo.ok = true;
    aiHomeo.word = "homeostasis";
    aiHomeo.typoOf = "homeostacis";
    aiHomeo.contextMeaning = "\xE4\xBD\x93\xE5\x86\x85\xE5\xB9\xB3\xE8\xA1\xA1\xEF\xBC\x9B\xE7\xA8\xB3\xE6\x80\x81";
    aiHomeo.sentence = highlightWordInSentence("The body maintains homeostasis through feedback loops.", "homeostasis");
    uint64_t fixedManId = store.updateManualAi(205, aiHomeo, &deHomeo, "Simplified Chinese");
    EXPECT_TRUE(fixedManId != 0 && store.findById(tmpManTypoId) == nullptr && store.size() == 5);
    EXPECT_EQ(store.items()[0].query, std::string("homeostasis"));
    EXPECT_TRUE(store.items()[0].ai.typoOf.empty());

    // JSON persistence round-trip preserves lookupCount, newest-first contexts, highlights, alignments & cached AI
    std::string histPath = wideToUtf8(tempTestDirW() + L"hoverdict_history_test.json");
    EXPECT_TRUE(store.saveToFile(histPath));
    LookupHistoryStore loaded(5);
    EXPECT_TRUE(loaded.loadFromFile(histPath));
    EXPECT_EQ(loaded.size(), static_cast<size_t>(5));
    const auto* r1 = loaded.findById(id1);
    EXPECT_TRUE(r1 != nullptr && r1->hasAi && r1->ai.ok);
    EXPECT_EQ(r1->lookupCount, 3);
    EXPECT_EQ(r1->contexts.size(), static_cast<size_t>(2));
    EXPECT_EQ(r1->contexts[0].ai.contextMeaning, ai2.contextMeaning);
    EXPECT_EQ(r1->contexts[1].ai.contextMeaning, ai1.contextMeaning);
    EXPECT_EQ(r1->contexts[1].ai.alignments.size(), static_cast<size_t>(1));
    const auto* rHomeo = loaded.findById(fixedManId);
    EXPECT_TRUE(rHomeo != nullptr && rHomeo->hasAi && rHomeo->ai.ok);
    EXPECT_EQ(rHomeo->query, std::string("homeostasis"));
    EXPECT_EQ(rHomeo->lookupCount, 1);

    // Meaning similarity & smart merge of sentence-less duplicate encounters (the real-world 'steric' case!)
    EXPECT_TRUE(LookupHistoryStore::areMeaningsSimilar(
        "\xE4\xBD\x8D\xE9\x98\xBB\xE7\x9A\x84\xEF\xBC\x9B\xE7\xA9\xBA\xE9\x97\xB4\xE4\xBD\x8D\xE9\x98\xBB\xE7\x9A\x84\xEF\xBC\x88\xE7\x94\x9F\xE7\x89\xA9\xE7\x89\xA9\xE7\x90\x86\xE5\xAD\xA6\xE4\xB8\xAD\xE6\x8C\x87\xE5\x88\x86\xE5\xAD\x90\xE5\x9B\xA0\xE7\xA9\xBA\xE9\x97\xB4\xE4\xBD\x93\xE7\xA7\xAF\xE9\x99\x90\xE5\x88\xB6\xE8\x80\x8C\xE4\xBA\xA7\xE7\x94\x9F\xE7\x9A\x84\xE9\xA5\xB1\xE5\x92\x8C\xE6\x95\x88\xE5\xBA\x94\xEF\xBC\x89",
        "\xE4\xBD\x8D\xE9\x98\xBB\xE7\x9A\x84\xEF\xBC\x9B\xE7\xA9\xBA\xE9\x97\xB4\xE9\x98\xBB\xE7\xA2\x8D\xE7\x9A\x84\xEF\xBC\x88\xE6\xAD\xA4\xE5\xA4\x84\xE6\x8C\x87\xE7\x94\xB1\xE4\xBA\x8E\xE7\xA9\xBA\xE9\x97\xB4\xE4\xBD\x8D\xE9\x98\xBB\xE5\xBC\x95\xE8\xB5\xB7\xE7\x9A\x84\xE6\x8A\x91\xE5\x88\xB6\xE4\xBD\x9C\xE7\x94\xA8\xEF\xBC\x89"));
    EXPECT_TRUE(!LookupHistoryStore::areMeaningsSimilar(
        "\xE5\xBC\x80\xE5\xA7\x8B\xE6\xB8\xB8\xE6\x88\x8F\xEF\xBC\x88\xE6\xB8\xB8\xE6\x88\x8F\xE4\xB8\xBB\xE8\x8F\x9C\xE5\x8D\x95\xEF\xBC\x89",
        "\xE6\x92\xAD\xE6\x94\xBE\xEF\xBC\x88\xE9\x9F\xB3\xE4\xB9\x90\xE6\x92\xAD\xE6\x94\xBE\xE5\x99\xA8\xEF\xBC\x89"));

    // Legacy v1 history JSON with duplicate words merges automatically on load:
    // - 'steric' sentence + redundant sentence-less same meaning -> collapses into 1 context preserving the sentence!
    // - 'Play' standalone game menu + distinct prose sentence -> keeps both contexts newest-first!
    JsonValue legacyV1;
    EXPECT_TRUE(JsonValue::parse(
        R"({"version":1,"items":[)"
        R"({"id":68,"query":"steric","origin":"hover","timestampMs":2000,"sourceSentence":"Up to steric saturation in PSD.","ai":{"ok":true,"word":"steric","contextMeaning":"位阻的；空间位阻的（饱和效应）","sentence":{"text":"Up to steric saturation in PSD."}}},)"
        R"({"id":47,"query":"Steric","origin":"hover","timestampMs":1000,"ai":{"ok":true,"word":"Steric","contextMeaning":"位阻的；空间阻碍的（抑制作用）"}},)"
        R"({"id":51,"query":"Play","origin":"hover","timestampMs":4000,"sourceSentence":"Children play outside after school.","ai":{"ok":true,"word":"play","contextMeaning":"玩耍；嬉戏","sentence":{"text":"Children play outside after school."}}},)"
        R"({"id":50,"query":"Play","origin":"hover","timestampMs":3000,"ai":{"ok":true,"word":"Play","contextMeaning":"开始游戏（游戏主菜单按钮）"}})"
        R"(]})", legacyV1));
    LookupHistoryStore migrated(10);
    EXPECT_TRUE(migrated.deserializeFromJson(legacyV1));
    EXPECT_EQ(migrated.size(), static_cast<size_t>(2));
    EXPECT_EQ(migrated.items()[0].query, std::string("steric"));
    EXPECT_EQ(migrated.items()[0].lookupCount, 2);
    EXPECT_EQ(migrated.items()[0].contexts.size(), static_cast<size_t>(1)); // Duplicate sentence-less meaning collapsed!
    EXPECT_EQ(migrated.items()[0].contexts[0].effectiveSentence(), std::string("Up to steric saturation in PSD."));
    EXPECT_EQ(migrated.items()[1].query, std::string("Play"));
    EXPECT_EQ(migrated.items()[1].lookupCount, 2);
    EXPECT_EQ(migrated.items()[1].contexts.size(), static_cast<size_t>(2)); // Distinct domain meanings kept newest-first!
    EXPECT_EQ(migrated.items()[1].contexts[0].effectiveSentence(), std::string("Children play outside after school."));
    EXPECT_EQ(migrated.items()[1].contexts[1].ai.contextMeaning, std::string("\xE5\xBC\x80\xE5\xA7\x8B\xE6\xB8\xB8\xE6\x88\x8F\xEF\xBC\x88\xE6\xB8\xB8\xE6\x88\x8F\xE4\xB8\xBB\xE8\x8F\x9C\xE5\x8D\x95\xE6\x8C\x89\xE9\x92\xAE\xEF\xBC\x89"));

    // Delete individual item + clear
    EXPECT_TRUE(loaded.removeById(fixedId));
    EXPECT_EQ(loaded.size(), static_cast<size_t>(4));
    EXPECT_TRUE(loaded.findById(fixedId) == nullptr);
    loaded.clear();
    EXPECT_TRUE(loaded.empty());
    removeFileIfExistsUtf8(histPath);

    // Wave 4 behavioral proofs:
    // A) Multi-observer token registration never clobbers sibling observers when a child dialog/wizard closes
    {
        struct TestSnap { bool active = false; int progress = 0; };
        AsyncDownloadSlot<TestSnap> slot;
        int settingsNotifies = 0, modalNotifies = 0;
        int lastSettingsProg = -1;
        uint64_t settingsTok = slot.addObserver([&](const TestSnap& s) {
            ++settingsNotifies;
            lastSettingsProg = s.progress;
        });
        uint64_t modalTok = slot.addObserver([&](const TestSnap&) {
            ++modalNotifies;
        });
        EXPECT_TRUE(settingsTok != 0 && modalTok != 0 && settingsTok != modalTok);
        slot.update([](TestSnap& s) { s.progress = 42; });
        EXPECT_EQ(settingsNotifies, 1);
        EXPECT_EQ(modalNotifies, 1);
        EXPECT_EQ(lastSettingsProg, 42);

        // Child modal closes and removes ONLY its own observer token
        slot.removeObserver(modalTok);
        slot.update([](TestSnap& s) { s.progress = 100; });
        EXPECT_EQ(settingsNotifies, 2);
        EXPECT_EQ(modalNotifies, 1);
        EXPECT_EQ(lastSettingsProg, 100);
        slot.removeObserver(settingsTok);

        UpdateManager upd;
        uint64_t u1 = upd.addObserver([](const UpdateSnapshot&) {});
        uint64_t u2 = upd.addObserver([](const UpdateSnapshot&) {});
        EXPECT_TRUE(u1 != 0 && u2 != 0 && u1 != u2);
        upd.removeObserver(u2);
        upd.removeObserver(u1);
    }

    // B) Atomic saveConfig overwrites cleanly without leaving stale .tmp files behind
    {
        std::wstring atomicCfgPath = tempTestDirW() + L"hoverdict_atomic_cfg_test.json";
        removeFileIfExistsW(atomicCfgPath);
        removeFileIfExistsW(atomicCfgPath + L".tmp");
        AppConfig cfgA;
        cfgA.holdMs = 245;
        cfgA.targetLanguage = "Turkish";
        EXPECT_TRUE(saveConfig(atomicCfgPath, cfgA));
        EXPECT_TRUE(!fileExistsW(atomicCfgPath + L".tmp"));
        cfgA.holdMs = 315;
        cfgA.targetLanguage = "Japanese";
        EXPECT_TRUE(saveConfig(atomicCfgPath, cfgA));
        EXPECT_TRUE(!fileExistsW(atomicCfgPath + L".tmp"));
        AppConfig cfgLoaded;
        EXPECT_TRUE(loadConfig(atomicCfgPath, cfgLoaded));
        EXPECT_EQ(cfgLoaded.holdMs, 315);
        EXPECT_EQ(cfgLoaded.targetLanguage, std::string("Japanese"));
        removeFileIfExistsW(atomicCfgPath);
    }

    // C) Off-UI coalesced AppServices::saveHistoryAsync() + schema v2 fast-path reload
    {
        std::string coalescedHistPath = wideToUtf8(tempTestDirW() + L"hoverdict_coalesced_hist.json");
        removeFileIfExistsUtf8(coalescedHistPath);
        removeFileIfExistsUtf8(coalescedHistPath + ".tmp");
        {
            AppServices svc;
            svc.setHistoryEnabled(true);
            svc.initHistoryPath(coalescedHistPath, false);
            svc.startWorkers();
            for (int i = 0; i < 12; ++i) {
                svc.recordManualSearch(static_cast<uint64_t>(500 + i),
                                       "word_" + std::to_string(i % 6),
                                       false, nullptr, "Simplified Chinese");
            }
            svc.shutdownCore(false); // Joins historySaveWorker_, flushing coalesced async snapshot
        }
        EXPECT_TRUE(fileExistsUtf8(coalescedHistPath));
        EXPECT_TRUE(!fileExistsUtf8(coalescedHistPath + ".tmp"));
        LookupHistoryStore reloaded;
        EXPECT_TRUE(reloaded.loadFromFile(coalescedHistPath));
        EXPECT_EQ(reloaded.size(), static_cast<size_t>(6));
        EXPECT_EQ(reloaded.items()[0].query, std::string("word_5"));
        EXPECT_EQ(reloaded.items()[0].lookupCount, 2);
        removeFileIfExistsUtf8(coalescedHistPath);
    }
}

void testLlmFallbackWordLocatorAndHighlightUpdate() {
    auto fillRect = [](CapturedImage& img, int l, int t, int r, int b, uint8_t cr, uint8_t cg, uint8_t cb) {
        for (int y = std::max(0, t); y < std::min(img.height, b); ++y) {
            for (int x = std::max(0, l); x < std::min(img.width, r); ++x) {
                size_t idx = (static_cast<size_t>(y) * img.width + x) * 4;
                img.bgra[idx + 0] = cb;
                img.bgra[idx + 1] = cg;
                img.bgra[idx + 2] = cr;
                img.bgra[idx + 3] = 255;
            }
        }
    };

    // 1) Multi-word Latin line: hovering on middle word "ephemeral" isolates ONLY "ephemeral" (not neighbors)
    {
        CapturedImage img;
        img.screenX = 100; img.screenY = 200; img.width = 320; img.height = 90; img.dpi = 96;
        img.bgra.assign(static_cast<size_t>(img.width) * img.height * 4, 250);
        // Word 1: "The" at x=20..52, gap 14px -> Word 2: "ephemeral" at x=66..148, gap 14px -> Word 3: "day" at x=162..196
        for (int x = 20; x < 52; x += 6) fillRect(img, x, 34, x + 4, 52, 20, 24, 30);
        for (int x = 66; x < 148; x += 6) fillRect(img, x, 34, x + 4, 52, 20, 24, 30);
        for (int x = 162; x < 196; x += 6) fillRect(img, x, 34, x + 4, 52, 20, 24, 30);
        img.cursorX = img.screenX + 105;
        img.cursorY = img.screenY + 43;

        RectI r = locateWordRectAtCursor(img, "ephemeral");
        EXPECT_TRUE(!r.empty());
        EXPECT_TRUE(r.left >= img.screenX + 62 && r.left <= img.screenX + 70);
        EXPECT_TRUE(r.right >= img.screenX + 144 && r.right <= img.screenX + 152);
        EXPECT_TRUE(r.top >= img.screenY + 32 && r.bottom <= img.screenY + 54);
    }

    // 2) Stylized UI button ("Play") with 1px white border on blue fill inside a dark window
    {
        CapturedImage img;
        img.screenX = 50; img.screenY = 50; img.width = 240; img.height = 100; img.dpi = 96;
        img.bgra.assign(static_cast<size_t>(img.width) * img.height * 4, 255);
        fillRect(img, 0, 0, 240, 100, 18, 22, 30);          // Dark outer canvas
        fillRect(img, 60, 28, 176, 72, 240, 244, 250);      // 1px bright border frame
        fillRect(img, 62, 30, 174, 70, 32, 102, 224);       // Blue button fill
        // White glyphs "Play" inside x=92..142, y=42..58
        for (int x = 92; x < 142; x += 7) fillRect(img, x, 42, x + 5, 58, 255, 255, 255);
        img.cursorX = img.screenX + 115;
        img.cursorY = img.screenY + 50;

        RectI r = locateWordRectAtCursor(img, "Play");
        EXPECT_TRUE(!r.empty());
        EXPECT_TRUE(r.left >= img.screenX + 88 && r.right <= img.screenX + 146);
        EXPECT_TRUE(r.top >= img.screenY + 38 && r.bottom <= img.screenY + 62);
    }

    // 3) 4-char CJK compound ("神经网络") in a 6-char CJK line anchored at char #1 ("经")
    {
        CapturedImage img;
        img.screenX = 0; img.screenY = 0; img.width = 260; img.height = 80; img.dpi = 96;
        img.bgra.assign(static_cast<size_t>(img.width) * img.height * 4, 248);
        // 6 CJK chars, each 18x18 with 2px pitch (x = 40, 60, 80, 100, 120, 140)
        for (int i = 0; i < 6; ++i) {
            int cx0 = 40 + i * 20;
            fillRect(img, cx0, 30, cx0 + 18, 48, 22, 24, 28);
            fillRect(img, cx0 + 4, 34, cx0 + 14, 44, 248, 248, 248);
            fillRect(img, cx0 + 7, 30, cx0 + 11, 48, 22, 24, 28);
        }
        // Cursor on char index 2 (x=80..98) representing "经" (index 1 of "神经网络")
        img.cursorX = 89;
        img.cursorY = 39;
        WordLocateHint hint;
        hint.knownCharRect = { 80, 30, 98, 48 };
        hint.anchoredSubChar = "\xE7\xBB\x8F"; // 经
        RectI r = locateWordRectAtCursor(img, "\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C", hint); // 神经网络
        EXPECT_TRUE(!r.empty());
        EXPECT_TRUE(r.left >= 55 && r.left <= 65);   // Starts 1 char left of 80 -> ~60
        EXPECT_TRUE(r.right >= 133 && r.right <= 143); // Ends 2 chars right of 98 -> ~138
    }

    // 4) Retina pixelScale=2.0 coordinate conversion + synthetic fallback guard
    {
        CapturedImage ret;
        ret.screenX = 100; ret.screenY = 100; ret.dpi = 96; ret.pixelScale = 2.0f;
        ret.width = 320; ret.height = 120; // 160x60 pts
        ret.bgra.assign(static_cast<size_t>(ret.width) * ret.height * 4, 245);
        for (int px = 110; px < 190; px += 8) fillRect(ret, px, 44, px + 5, 76, 18, 22, 28);
        ret.cursorX = 175; ret.cursorY = 130; // pixel (150, 60)
        RectI r = locateWordRectAtCursor(ret, "hello");
        EXPECT_TRUE(!r.empty());
        EXPECT_TRUE(r.left >= 152 && r.left <= 158);
        EXPECT_TRUE(r.right >= 190 && r.right <= 198);
        EXPECT_TRUE(r.top >= 120 && r.bottom <= 140);

        CapturedImage blank;
        blank.screenX = 100; blank.screenY = 100; blank.dpi = 96; blank.width = 200; blank.height = 100;
        blank.cursorX = 180; blank.cursorY = 140;
        blank.bgra.assign(static_cast<size_t>(blank.width) * blank.height * 4, 240);
        WordLocateHint noSynth;
        noSynth.allowSyntheticFallback = false;
        EXPECT_TRUE(locateWordRectAtCursor(blank, "hello", noSynth).empty());
        RectI synth = locateWordRectAtCursor(blank, "hello");
        EXPECT_TRUE(!synth.empty() && synth.contains(blank.cursorX, blank.cursorY));
    }

    // 5) LookupOrchestrator: offline OCR miss -> LLM detects word -> word highlight & popup anchor update
    {
        struct MockPopup final : IPopupPresenter {
            int offlineShows = 0, fallbackShows = 0, aiApplies = 0, anchorUpdates = 0, hides = 0;
            int speakCalls = 0, finishPendingCalls = 0;
            bool lastOfflineAiPending = false;
            std::string lastFinishError;
            RectI lastAnchorRect{};
            OcrHit lastOfflineHit{};
            void showOffline(uint64_t, const DictEntry&, const OcrHit& hit, const CapturedImage&, const AppConfig&, bool aiPend) override {
                ++offlineShows;
                lastOfflineHit = hit;
                lastOfflineAiPending = aiPend;
            }
            void showVisionFallbackPending(uint64_t, const CapturedImage&, const AppConfig&) override { ++fallbackShows; }
            void applyAiResult(uint64_t, const AiExplainResult&, const DictEntry*) override { ++aiApplies; }
            void updateAnchorWordRect(uint64_t, const RectI& r) override { ++anchorUpdates; lastAnchorRect = r; }
            void finishAiPending(uint64_t, bool, const std::string& err) override { ++finishPendingCalls; lastFinishError = err; }
            void showParagraphPending(uint64_t, const RectI&, const CapturedImage&, const AppConfig&, const std::string&) override {}
            void appendParagraphStreamChunk(uint64_t, const std::string&) override {}
            void finishParagraphStream(uint64_t, bool, const std::string&, const std::string&) override {}
            void speakWord() override { ++speakCalls; }
            void hide() override { ++hides; }
            bool isPinned() const override { return false; }
        };
        struct MockHighlight final : IWordHighlightPresenter {
            int showCount = 0, hideCount = 0, dismissCount = 0;
            uint64_t lastReqId = 0;
            RectI lastRect{};
            bool lastArmed = false;
            bool visible = false;
            void showWord(uint64_t reqId, const RectI& wordRect, uint32_t, const RectI&,
                          const WordBackdropStyle&, const WordContentSignature&, const WordHighlightAnchor&,
                          float, bool armed) override {
                ++showCount;
                lastReqId = reqId;
                lastRect = wordRect;
                lastArmed = armed;
                visible = true;
            }
            bool promoteOrAcknowledgeArmed(uint64_t reqId) override { return visible && lastReqId == reqId; }
            void cancelUnarmed(uint64_t) override { if (!lastArmed) visible = false; }
            void onPopupDismissed(bool) override { ++dismissCount; visible = false; }
            void hideImmediate() override { ++hideCount; visible = false; }
            bool isVisible() const override { return visible; }
            uint64_t activeRequestId() const override { return lastReqId; }
        };

        MockPopup popup;
        MockHighlight hl;
        AppConfig cfg;
        cfg.highlightPickedWord = true;
        cfg.holdMs = 200;

        LookupOrchestrator orch;
        LookupOrchestrator::Deps deps;
        deps.popup = &popup;
        deps.wordHighlight = &hl;
        deps.cfg = &cfg;
        deps.postUiEvent = [](UiEvent) {};
        orch.attach(std::move(deps));

        // Simulate hold trigger -> reqId=1 (worker isn't started, so we drive UI handlers deterministically)
        orch.onHoldTriggeredAt(200, 150);

        // Step A: Offline OCR missed -> Vision fallback pending hides highlight
        auto off = std::make_unique<OfflinePayload>();
        off->requestId = 1;
        off->isVisionFallbackPending = true;
        off->aiPending = true;
        off->capInfo.cursorX = 200; off->capInfo.cursorY = 150; off->capInfo.dpi = 96;
        orch.handleOfflineReady(std::move(off));
        EXPECT_EQ(popup.fallbackShows, 1);
        EXPECT_EQ(hl.showCount, 0);
        EXPECT_TRUE(!hl.visible);

        // Step B: LLM succeeds and detects word -> highlight & popup anchor update immediately!
        const RectI llmRect{ 170, 140, 232, 160 };
        auto ai = std::make_unique<AiPayload>();
        ai->requestId = 1;
        ai->result.ok = true;
        ai->result.word = "resilient";
        ai->hasCorrectedDict = true;
        ai->headwordReplaced = true;
        ai->correctedDict.headword = "resilient";
        ai->hasWordHighlightUpdate = true;
        ai->wordRect = llmRect;
        ai->dpi = 96;
        ai->monitorRect = { 0, 0, 1920, 1080 };
        orch.handleAiResult(std::move(ai));

        EXPECT_EQ(hl.showCount, 1);
        EXPECT_TRUE(hl.visible && hl.lastArmed);
        EXPECT_EQ(hl.lastRect.left, llmRect.left);
        EXPECT_EQ(hl.lastRect.right, llmRect.right);
        EXPECT_EQ(popup.anchorUpdates, 1);
        EXPECT_EQ(popup.lastAnchorRect.left, llmRect.left);
        EXPECT_EQ(popup.aiApplies, 1);

        // Step C: Dismissing popup invalidates reqId so late AI result cannot spawn an orphaned highlight
        orch.onPopupDismissed(true);
        EXPECT_TRUE(!hl.visible);
        auto staleAi = std::make_unique<AiPayload>();
        staleAi->requestId = 1;
        staleAi->result.ok = true;
        staleAi->result.word = "resilient";
        staleAi->hasWordHighlightUpdate = true;
        staleAi->wordRect = llmRect;
        orch.handleAiResult(std::move(staleAi));
        EXPECT_EQ(hl.showCount, 1);
        EXPECT_TRUE(!hl.visible);

        // Step D: Prefetch Vision fallback + AI finish before hold confirm -> merged cleanly into single showWord!
        orch.beginPrefetchAt(300, 220); // increments reqId to 3 (after onPopupDismissed incremented to 2)
        auto preOff = std::make_unique<OfflinePayload>();
        preOff->requestId = 3;
        preOff->isVisionFallbackPending = true;
        preOff->aiPending = true;
        preOff->capInfo.cursorX = 300; preOff->capInfo.cursorY = 220; preOff->capInfo.dpi = 96;
        orch.handleOfflineReady(std::move(preOff));
        EXPECT_EQ(hl.showCount, 1); // Still unarmed & vision fallback pending

        const RectI preLlmRect{ 276, 210, 328, 230 };
        auto preAi = std::make_unique<AiPayload>();
        preAi->requestId = 3;
        preAi->result.ok = true;
        preAi->result.word = "Play";
        preAi->hasCorrectedDict = true;
        preAi->correctedDict.headword = "Play";
        preAi->hasWordHighlightUpdate = true;
        preAi->wordRect = preLlmRect;
        preAi->dpi = 96;
        orch.handleAiResult(std::move(preAi));
        EXPECT_EQ(hl.showCount, 1); // Buffered until hold confirms

        orch.onHoldTriggeredAt(300, 220);
        EXPECT_EQ(hl.showCount, 2); // Presented cleanly once without duplicate flicker!
        EXPECT_EQ(hl.lastRect.left, preLlmRect.left);
        EXPECT_EQ(hl.lastRect.right, preLlmRect.right);
        EXPECT_EQ(popup.offlineShows, 1);
        EXPECT_EQ(popup.lastOfflineHit.word, std::string("Play"));
        EXPECT_EQ(popup.lastOfflineHit.wordRect.left, preLlmRect.left);
        EXPECT_TRUE(!popup.lastOfflineAiPending); // Final AI folded before showOffline -> no transient aiPending!

        // Step E: Pre-hold hasCorrectedDict + headwordReplaced + autoReadOnHover speaks word ONCE (not twice!)
        cfg.autoReadOnHover = true;
        popup.speakCalls = 0;
        orch.beginPrefetchAt(400, 260); // reqId = 4
        {
            auto offE = std::make_unique<OfflinePayload>();
            offE->requestId = 4;
            offE->aiPending = true;
            offE->ocrHit.found = true;
            offE->ocrHit.word = "Juestic";
            offE->ocrHit.wordRect = { 385, 250, 425, 270 };
            offE->entry.headword = "Juestic";
            orch.handleOfflineReady(std::move(offE));

            auto aiE = std::make_unique<AiPayload>();
            aiE->requestId = 4;
            aiE->result.ok = true;
            aiE->result.isPartial = false;
            aiE->result.word = "justice";
            aiE->hasCorrectedDict = true;
            aiE->headwordReplaced = true;
            aiE->correctedDict.found = true;
            aiE->correctedDict.headword = "justice";
            orch.handleAiResult(std::move(aiE));
        }
        orch.onHoldTriggeredAt(400, 260);
        EXPECT_EQ(popup.speakCalls, 1);
        cfg.autoReadOnHover = false;

        // Step F: Pre-hold partial AiResult (isPartial=true) + pre-hold AiDone error calls finishAiPending on hold
        popup.finishPendingCalls = 0;
        popup.lastFinishError.clear();
        const int prevAiApplies = popup.aiApplies;
        orch.beginPrefetchAt(420, 280); // reqId = 5
        {
            auto offF = std::make_unique<OfflinePayload>();
            offF->requestId = 5;
            offF->aiPending = true;
            offF->ocrHit.found = true;
            offF->ocrHit.word = "ephemeral";
            offF->ocrHit.wordRect = { 400, 270, 460, 290 };
            offF->entry.found = true;
            offF->entry.headword = "ephemeral";
            orch.handleOfflineReady(std::move(offF));

            auto aiPart = std::make_unique<AiPayload>();
            aiPart->requestId = 5;
            aiPart->result.ok = true;
            aiPart->result.isPartial = true;
            aiPart->result.word = "ephemeral";
            aiPart->result.contextMeaning = "fleeting";
            orch.handleAiResult(std::move(aiPart));
            orch.handleAiDone(5, false, "Stream interrupted before completion");
        }
        orch.onHoldTriggeredAt(420, 280);
        EXPECT_EQ(popup.aiApplies, prevAiApplies + 1);
        EXPECT_EQ(popup.finishPendingCalls, 1);
        EXPECT_EQ(popup.lastFinishError, std::string("Stream interrupted before completion"));

        // Step G: onPopupDismissed during an already-in-flight unarmed prefetch preserves the unarmed highlight,
        // whereas dismissing an armed popup resets uiArmed_ back to false.
        orch.beginPrefetchAt(500, 300); // reqId = 6
        {
            auto offG = std::make_unique<OfflinePayload>();
            offG->requestId = 6;
            offG->ocrHit.found = true;
            offG->ocrHit.word = "window";
            offG->ocrHit.wordRect = { 480, 290, 530, 310 };
            offG->entry.found = true;
            offG->entry.headword = "window";
            orch.handleOfflineReady(std::move(offG));
        }
        EXPECT_TRUE(hl.visible && !hl.lastArmed);
        orch.onPopupDismissed(false); // Old popup auto-leave timer fires after new prefetch began
        EXPECT_TRUE(hl.visible && !hl.lastArmed); // Unarmed prefetch highlight NOT clobbered!
        const int prevOfflineShows = popup.offlineShows;
        orch.onHoldTriggeredAt(500, 300);
        EXPECT_EQ(popup.offlineShows, prevOfflineShows + 1); // Instant 0ms promotion succeeded!
        orch.onPopupDismissed(true); // Armed dismiss -> uiArmed_ must reset to false (reqId advances to 7)
        EXPECT_TRUE(!hl.visible);

        // Step H: Live worker gates local/external AI behind hold threshold on beginPrefetchAt so cancelled
        // < holdMs modifier taps run Capture+OCR+OfflineReady with ZERO wasted prepareLocalAi/LLM calls!
        {
            struct StubCapture final : IScreenCapture {
                bool captureAroundCursor(int cx, int cy, CapturedImage& out) override {
                    out = {};
                    out.width = 120; out.height = 60; out.dpi = 96;
                    out.cursorX = cx; out.cursorY = cy;
                    out.monitorRect = out.workRect = { 0, 0, 1920, 1080 };
                    out.bgra.assign(static_cast<size_t>(out.width) * out.height * 4, 240);
                    return true;
                }
                bool captureRegion(const RectI&, CapturedImage&) override { return false; }
                void invalidate() override {}
            };
            struct StubOcr final : IOcrEngine {
                OcrHit recognizeAtCursor(const CapturedImage& img, const WordExistsFn&, const OcrPickupOptions&) override {
                    OcrHit h;
                    h.found = true;
                    h.word = "hover";
                    h.wordRect = { img.cursorX - 20, img.cursorY - 10, img.cursorX + 20, img.cursorY + 10 };
                    return h;
                }
                std::string recognizeRegionText(const CapturedImage&, const OcrPickupOptions&) override { return {}; }
            };
            StubCapture capStub;
            StubOcr ocrStub;
            DictManager dmStub;
            AppConfig liveCfg = cfg;
            liveCfg.ai.enabled = true;
            liveCfg.ai.provider = "builtin_local";
            liveCfg.ai.model = "qwen3.5-4b";
            liveCfg.ai.managedLlama.modelPath = "models/fake.gguf";

            std::atomic<int> offlineReadyEvents{ 0 };
            std::atomic<int> prepareLocalAiCalls{ 0 };
            LookupOrchestrator liveOrch;
            LookupOrchestrator::Deps liveDeps;
            liveDeps.capture = &capStub;
            liveDeps.ocr = &ocrStub;
            liveDeps.dictMgr = &dmStub;
            liveDeps.popup = &popup;
            liveDeps.wordHighlight = &hl;
            liveDeps.cfg = &liveCfg;
            liveDeps.postUiEvent = [&](UiEvent ev) {
                if (ev.kind == UiEvent::Kind::OfflineReady) {
                    offlineReadyEvents.fetch_add(1, std::memory_order_acq_rel);
                }
            };
            liveDeps.prepareLocalAi = [&](const AppConfig&, const std::atomic<bool>*,
                                          std::shared_ptr<void>&, std::string& outErr) {
                prepareLocalAiCalls.fetch_add(1, std::memory_order_acq_rel);
                outErr = "stub abort";
                return false;
            };
            liveOrch.attach(std::move(liveDeps));
            liveOrch.start();

            liveOrch.beginPrefetchAt(200, 200);
            for (int i = 0; i < 60 && offlineReadyEvents.load(std::memory_order_acquire) == 0; ++i) {
                platform::sleepMs(5);
            }
            EXPECT_EQ(offlineReadyEvents.load(), 1);
            platform::sleepMs(25);
            // Must remain gated at 0 calls while unarmed before holdMs!
            EXPECT_EQ(prepareLocalAiCalls.load(), 0);
            liveOrch.cancelPrefetch();
            liveOrch.stop();
            EXPECT_EQ(prepareLocalAiCalls.load(), 0);
        }
    }

    // 6) CapturedImage::cloneMetadata() zero-allocation proof & 65,536-entry FP16->sRGB8 LUT bit-exact proof
    {
        CapturedImage full;
        full.width = 640; full.height = 360;
        full.screenX = 120; full.screenY = 240;
        full.cursorX = 330; full.cursorY = 410;
        full.dpi = 144; full.pixelScale = 2.0f;
        full.monitorRect = { 0, 0, 3840, 2160 };
        full.workRect = { 0, 0, 3840, 2100 };
        full.isFullscreenApp = true;
        full.context.surfaceKind = "fullscreen";
        full.context.windowTitle = "Elden Ring";
        full.context.processName = "eldenring.exe";
        full.targetRootHwnd = 0x12345u;
        full.foregroundHwnd = 0x67890u;
        full.capturedViaDxgi = true;
        full.capturedHdr = true;
        full.bgra.assign(static_cast<size_t>(full.width) * full.height * 4, 0xAB);

        CapturedImage meta = full.cloneMetadata();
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

        int lutMismatches = 0;
        for (uint32_t bits = 0; bits < 65536u; ++bits) {
            uint16_t h = static_cast<uint16_t>(bits);
            if (fp16BitsToSrgb8(h) != fp16BitsToSrgb8Reference(h)) ++lutMismatches;
        }
        EXPECT_EQ(lutMismatches, 0);
        EXPECT_EQ(fp16BitsToSrgb8(0x0000u), static_cast<uint8_t>(0));   // +0.0
        EXPECT_EQ(fp16BitsToSrgb8(0xBC00u), static_cast<uint8_t>(0));   // -1.0
        EXPECT_EQ(fp16BitsToSrgb8(0x7E00u), static_cast<uint8_t>(0));   // NaN
        EXPECT_EQ(fp16BitsToSrgb8(0x3C00u), static_cast<uint8_t>(255)); // +1.0
        EXPECT_EQ(fp16BitsToSrgb8(0x4400u), static_cast<uint8_t>(255)); // +4.0 HDR shoulder
    }

#ifdef _WIN32
    // 7) System wheel-scroll distance math (SPI_GETWHEELSCROLLLINES / WHEEL_PAGESCROLL / precision deltas)
    //    and VsyncFramePacer VBlank tick delivery & deterministic shutdown
    {
        auto nearF = [](float a, float b) { return std::fabs(a - b) < 0.001f; };
        EXPECT_TRUE(nearF(platform::win32::computeWheelScrollStepDip(120, 21.0f, 321.0f, 3u), 63.0f));
        EXPECT_TRUE(nearF(platform::win32::computeWheelScrollStepDip(-120, 21.0f, 321.0f, 3u), -63.0f));
        EXPECT_TRUE(nearF(platform::win32::computeWheelScrollStepDip(120, 21.0f, 321.0f, 6u), 126.0f));
        EXPECT_TRUE(nearF(platform::win32::computeWheelScrollStepDip(120, 21.0f, 321.0f, 0u), 0.0f));
        EXPECT_TRUE(nearF(platform::win32::computeWheelScrollStepDip(0, 21.0f, 321.0f, 3u), 0.0f));
        EXPECT_TRUE(nearF(platform::win32::computeWheelScrollStepDip(120, 21.0f, 321.0f, WHEEL_PAGESCROLL), 300.0f));
        EXPECT_TRUE(nearF(platform::win32::computeWheelScrollStepDip(15, 21.0f, 321.0f, 3u), 7.875f));

        const uint32_t hz = platform::win32::queryMonitorRefreshHzAtPoint({ 0, 0 });
        EXPECT_TRUE(hz >= 30u && hz <= 500u);

        constexpr UINT kTestVsyncMsg = WM_APP + 77;
        HWND msgWnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
        EXPECT_TRUE(msgWnd != nullptr);
        if (msgWnd) {
            platform::win32::VsyncFramePacer pacer;
            EXPECT_TRUE(pacer.start(msgWnd, kTestVsyncMsg));
            pacer.updateTargetMonitor(msgWnd);
            EXPECT_TRUE(pacer.refreshHz() >= 30 && pacer.refreshHz() <= 500);
            pacer.updateTargetMonitorAt({ 0, 0 });
            EXPECT_TRUE(pacer.refreshHz() >= 30 && pacer.refreshHz() <= 500);
            EXPECT_TRUE(!pacer.isActive());

            // Single-frame request while inactive delivers exactly one coalesced VBlank tick
            pacer.requestSingleFrame();
            int singleTicks = 0;
            const uint64_t t0 = GetTickCount64();
            while (GetTickCount64() - t0 < 500ULL && singleTicks == 0) {
                MSG m{};
                while (PeekMessageW(&m, msgWnd, 0, 0, PM_REMOVE)) {
                    if (m.message == kTestVsyncMsg) {
                        pacer.acknowledgeTick();
                        ++singleTicks;
                    }
                }
                if (singleTicks == 0) Sleep(2);
            }
            EXPECT_EQ(singleTicks, 1);

            // Single-frame request arriving while a previous tick is still in-flight (unacknowledged)
            // across a VBlank boundary must be preserved and delivered once acknowledgeTick() fires.
            pacer.requestSingleFrame();
            bool gotFirstInFlight = false;
            const uint64_t tIn0 = GetTickCount64();
            while (GetTickCount64() - tIn0 < 500ULL && !gotFirstInFlight) {
                MSG m{};
                while (PeekMessageW(&m, msgWnd, 0, 0, PM_REMOVE)) {
                    if (m.message == kTestVsyncMsg) {
                        gotFirstInFlight = true; // Intentionally delay acknowledgeTick()!
                    }
                }
                if (!gotFirstInFlight) Sleep(2);
            }
            EXPECT_TRUE(gotFirstInFlight);

            pacer.requestSingleFrame();
            Sleep(30); // Span >1 VBlank while tickQueued is still true
            pacer.acknowledgeTick();

            int followUpTicks = 0;
            const uint64_t tIn1 = GetTickCount64();
            while (GetTickCount64() - tIn1 < 500ULL && followUpTicks == 0) {
                MSG m{};
                while (PeekMessageW(&m, msgWnd, 0, 0, PM_REMOVE)) {
                    if (m.message == kTestVsyncMsg) {
                        pacer.acknowledgeTick();
                        ++followUpTicks;
                    }
                }
                if (followUpTicks == 0) Sleep(2);
            }
            EXPECT_EQ(followUpTicks, 1);

            EXPECT_TRUE(platform::win32::isHoverDictOverlayClass(L"HoverDict_LiveCaptionWnd"));
            EXPECT_TRUE(platform::win32::isHoverDictOverlayClass(L"HoverDict_RegionBoxWnd"));
            EXPECT_TRUE(platform::win32::isHoverDictOverlayClass(L"HoverDict_SnipHintWnd"));
            EXPECT_TRUE(platform::win32::isHoverDictOverlayClass(L"HoverDict_SnipVeilWnd"));

            // Continuous active pacing delivers sequential uncapped VBlank ticks cleanly
            pacer.setActive(true);
            EXPECT_TRUE(pacer.isActive());
            int activeTicks = 0;
            const uint64_t t1 = GetTickCount64();
            while (GetTickCount64() - t1 < 600ULL && activeTicks < 3) {
                MSG m{};
                while (PeekMessageW(&m, msgWnd, 0, 0, PM_REMOVE)) {
                    if (m.message == kTestVsyncMsg) {
                        platform::win32::VsyncFramePacer::ScopedTickAck ack(pacer);
                        ++activeTicks;
                    }
                }
                if (activeTicks < 3) Sleep(2);
            }
            EXPECT_TRUE(activeTicks >= 3);

            pacer.setActive(false);
            EXPECT_TRUE(!pacer.isActive());
            pacer.shutdown();
            DestroyWindow(msgWnd);
        }
    }
#endif
}
