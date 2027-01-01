#define PSAPI_VERSION 2

#include "qa/win/qa_helpers.h"
#include "ai/ai_client.h"
#include "common/utf8.h"
#include "ui/win/d2d_surface.h"

#include <dwmapi.h>
#include <psapi.h>
#include <algorithm>
#include <cstring>

namespace hoverdict {
namespace qa {

void Reporter::check(const std::string& name, bool ok, const std::string& detail) {
    rep_ << (ok ? "[PASS] " : "[FAIL] ") << name;
    if (!detail.empty()) rep_ << " | " << detail;
    rep_ << "\n";
    if (!ok) allPass_ = false;
}

void pumpMessages(DWORD ms) {
    uint64_t end = GetTickCount64() + ms;
    MSG m{};
    while (true) {
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        uint64_t now = GetTickCount64();
        if (now >= end) break;
        DWORD rem = static_cast<DWORD>(std::min<uint64_t>(20ULL, end - now));
        MsgWaitForMultipleObjects(0, nullptr, FALSE, rem, QS_ALLINPUT);
    }
}

bool saveHwndToPng(HWND hwnd, const std::wstring& path) {
    RECT rc{};
    if (!hwnd || !GetWindowRect(hwnd, &rc)) return false;
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return false;

    ui::DibBuffer dib;
    if (!dib.ensure(w, h)) return false;

    auto hasNonBlackPixels = [&]() -> bool {
        const auto* px = static_cast<const uint8_t*>(dib.bits());
        const size_t total = static_cast<size_t>(w) * h * 4;
        for (size_t i = 0; i + 3 < total; i += 4) {
            if ((px[i] | px[i + 1] | px[i + 2]) != 0) return true;
        }
        return false;
    };

    BOOL ok = PrintWindow(hwnd, dib.dc(), PW_RENDERFULLCONTENT);
    if (!ok || !hasNonBlackPixels()) {
        std::memset(dib.bits(), 0, static_cast<size_t>(w) * h * 4);
        ok = PrintWindow(hwnd, dib.dc(), 0);
        if (!ok || !hasNonBlackPixels()) {
            SendMessageW(hwnd, WM_PRINT, reinterpret_cast<WPARAM>(dib.dc()),
                         PRF_CLIENT | PRF_NONCLIENT | PRF_CHILDREN | PRF_ERASEBKGND);
        }
    }

    std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4);
    std::memcpy(bgra.data(), dib.bits(), bgra.size());
    for (size_t i = 3; i < bgra.size(); i += 4) bgra[i] = 255;
    return ui::saveBgraPng(path, bgra.data(), w, h);
}

ResourceSnapshot captureProcessResources() {
    ResourceSnapshot s{};
    HANDLE proc = GetCurrentProcess();
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(proc, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        s.privateKB = pmc.PrivateUsage / 1024;
    }
    s.gdiObjects = GetGuiResources(proc, GR_GDIOBJECTS);
    s.userObjects = GetGuiResources(proc, GR_USEROBJECTS);
    GetProcessHandleCount(proc, &s.handles);
    return s;
}

// =============================================================================
// TextWindow
// =============================================================================

TextWindow::~TextWindow() {
    destroy();
}

void TextWindow::destroy() {
    if (hwnd_) {
        ShowWindow(hwnd_, SW_HIDE);
        DwmFlush();
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
        pumpMessages(80);
    }
}

bool TextWindow::create(HINSTANCE hInst, const TextWindowSpec& spec, const std::wstring& initialText) {
    destroy();
    spec_ = spec;
    text_ = initialText;

    static constexpr wchar_t kCls[] = L"HoverDict_QaTextWnd";
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = wndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = kCls;
        RegisterClassExW(&wc);
        registered = true;
    }

    hwnd_ = CreateWindowExW(WS_EX_TOPMOST | spec_.extraExStyle, kCls, spec_.title,
                            WS_POPUP | WS_VISIBLE,
                            spec_.x, spec_.y, spec_.w, spec_.h,
                            nullptr, nullptr, hInst, this);
    if (!hwnd_) return false;
    BOOL noTrans = TRUE;
    DwmSetWindowAttribute(hwnd_, DWMWA_TRANSITIONS_FORCEDISABLED, &noTrans, sizeof(noTrans));
    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    UpdateWindow(hwnd_);
    DwmFlush();
    pumpMessages(150);
    return true;
}

void TextWindow::setText(const std::wstring& text, DWORD settleMs) {
    text_ = text;
    if (!hwnd_) return;
    InvalidateRect(hwnd_, nullptr, TRUE);
    UpdateWindow(hwnd_);
    if (settleMs > 0) pumpMessages(settleMs);
}

LRESULT CALLBACK TextWindow::wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    TextWindow* self = nullptr;
    if (m == WM_NCCREATE) {
        self = static_cast<TextWindow*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<TextWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    }
    if (m == WM_PAINT && self) {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(h, &ps);
        self->paint(dc);
        EndPaint(h, &ps);
        return 0;
    }
    if (m == WM_PRINTCLIENT && self) {
        self->paint(reinterpret_cast<HDC>(w));
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

void TextWindow::paint(HDC dc) const {
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    HBRUSH bg = CreateSolidBrush(spec_.bg);
    FillRect(dc, &rc, bg);
    DeleteObject(bg);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, spec_.fg);
    HFONT f = CreateFontW(-spec_.fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                          DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, spec_.fontName);
    HGDIOBJ old = SelectObject(dc, f);
    RECT tr{ spec_.padL, spec_.padT, rc.right - spec_.padR, rc.bottom - spec_.padB };
    if (!text_.empty()) DrawTextW(dc, text_.c_str(), -1, &tr, DT_LEFT | DT_TOP | DT_WORDBREAK);
    SelectObject(dc, old);
    DeleteObject(f);
}

std::pair<int, int> TextWindow::measureWordCenter(int lineIdx, const std::wstring& prefix, const std::wstring& word) const {
    HDC dc = GetDC(hwnd_);
    HFONT f = CreateFontW(-spec_.fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                          DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, spec_.fontName);
    HGDIOBJ old = SelectObject(dc, f);
    TEXTMETRICW tm{};
    GetTextMetricsW(dc, &tm);
    SIZE pSz{}, wSz{};
    if (!prefix.empty()) GetTextExtentPoint32W(dc, prefix.c_str(), static_cast<int>(prefix.size()), &pSz);
    if (!word.empty()) GetTextExtentPoint32W(dc, word.c_str(), static_cast<int>(word.size()), &wSz);
    SelectObject(dc, old);
    DeleteObject(f);
    ReleaseDC(hwnd_, dc);
    return { spec_.x + spec_.padL + pSz.cx + wSz.cx / 2,
             spec_.y + spec_.padT + tm.tmHeight * lineIdx + tm.tmHeight / 2 };
}

std::pair<int, int> TextWindow::measureRtlWordCenter(const std::wstring& fullLine, const std::wstring& word) const {
    HDC dc = GetDC(hwnd_);
    HFONT f = CreateFontW(-spec_.fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                          DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, spec_.fontName);
    HGDIOBJ old = SelectObject(dc, f);
    TEXTMETRICW tm{};
    GetTextMetricsW(dc, &tm);
    SIZE fullSz{}, tokSz{};
    GetTextExtentPoint32W(dc, fullLine.c_str(), static_cast<int>(fullLine.size()), &fullSz);
    GetTextExtentPoint32W(dc, word.c_str(), static_cast<int>(word.size()), &tokSz);
    SelectObject(dc, old);
    DeleteObject(f);
    ReleaseDC(hwnd_, dc);
    return { spec_.x + spec_.padL + std::max(tokSz.cx / 2, fullSz.cx - tokSz.cx / 2),
             spec_.y + spec_.padT + tm.tmHeight / 2 };
}

// =============================================================================
// Shared Real-World Hover Lookup & Popup Snapshot helpers
// =============================================================================

HoverLookupOutcome runHoverLookupOnHitForQa(QaAppContext& ctx,
                                            const CapturedImage& img,
                                            const OcrHit& hit,
                                            const std::vector<std::string>& srcLangs,
                                            const std::string& targetLang,
                                            bool runAi) {
    AppConfig c = ctx.cfg;
    if (!srcLangs.empty()) c.sourceLanguages = srcLangs;
    if (!targetLang.empty()) c.targetLanguage = targetLang;
    HoverLookupEnv env{ &ctx.dictMgr, &ctx.cjkGlyphMatcher };
    return runHoverLookupPipeline(env, c, img, hit, /*fromDirectHit=*/false, runAi);
}

HoverLookupOutcome runHoverLookupForQa(QaAppContext& ctx,
                                       int screenX, int screenY,
                                       const std::vector<std::string>& srcLangs,
                                       const std::string& targetLang,
                                       bool runAi,
                                       CapturedImage& outImg) {
    ctx.popup.finishDismissIfFading();
    outImg = {};
    if (!ctx.capture.captureAroundCursor(screenX, screenY, outImg)) return {};

    OcrPickupOptions opts;
    opts.sourceLanguages = srcLangs.empty() ? ctx.cfg.sourceLanguages : srcLangs;
    OcrHit hit = ctx.ocr.recognizeAtCursor(outImg, [&ctx](const std::string& w) {
        return ctx.dictMgr.containsWord(w);
    }, opts);
    return runHoverLookupOnHitForQa(ctx, outImg, hit, srcLangs, targetLang, runAi);
}

void snapshotPopup(QaAppContext& ctx,
                   uint64_t reqId,
                   const DictEntry& entry,
                   const OcrHit& hit,
                   const CapturedImage& img,
                   const AiExplainResult& ai,
                   const AppConfig& cfg,
                   const std::wstring& pngPath,
                   uint32_t bgRgb,
                   const DictEntry* overrideDict) {
    ctx.popup.showOffline(reqId, entry, hit, img, cfg, true);
    ctx.popup.applyAiResult(reqId, ai, overrideDict);
    ctx.popup.finishAnimationsNow();
    ctx.popup.saveCardSnapshotPng(pngPath, bgRgb);
    ctx.popup.hide();
}

bool qaSectionEnabled(const QaAppContext& ctx, const char* sectionTag, bool inSmokeByDefault) {
    if (ctx.qaFilter.empty()) {
        return ctx.isSmoke ? inSmokeByDefault : true;
    }
    const std::string tagLow = toLowerAscii(sectionTag ? sectionTag : "");
    size_t start = 0;
    while (start <= ctx.qaFilter.size()) {
        size_t sep = ctx.qaFilter.find_first_of(",|", start);
        if (sep == std::string::npos) sep = ctx.qaFilter.size();
        const std::string tok = toLowerAscii(trimAscii(ctx.qaFilter.substr(start, sep - start)));
        if (!tok.empty() && (tok == "all" || tok == tagLow || tagLow.find(tok) != std::string::npos)) {
            return true;
        }
        start = sep + 1;
    }
    return false;
}

void runLiveInteractionSmokeQa(QaAppContext& ctx, Reporter& rep, const std::wstring& outDir) {
    // 1) Real end-to-end Hover Lookup: LookupOrchestrator::onHoldTriggeredAt -> ScreenCapture ->
    //    WinrtOcrEngine -> DictManager -> PopupWindow + WordHighlightOverlay on real desktop pixels.
    if (qaSectionEnabled(ctx, "hover", true)) {
        const AppConfig origCfg = ctx.cfg;
        AppConfig hoverCfg = origCfg;
        hoverCfg.ai.provider = "off";
        hoverCfg.highlightPickedWord = true;
        hoverCfg.autoReadOnHover = false;
        hoverCfg.sourceLanguages = { "en" };
        if (ctx.applyConfig) ctx.applyConfig(hoverCfg);

        ctx.lookup.cancelActive();
        ctx.popup.hide();
        ctx.wordHighlight.hideImmediate();
        pumpMessages(40);

        TextWindow textWnd;
        TextWindowSpec spec{};
        spec.x = 180; spec.y = 180; spec.w = 880; spec.h = 190;
        spec.bg = RGB(248, 250, 252);
        spec.fg = RGB(20, 24, 32);
        spec.fontPx = 28;
        spec.fontName = L"Segoe UI";
        const std::wstring line = L"The ephemeral beauty of spring blossoms fades within days.";
        const bool created = textWnd.create(ctx.hInst, spec, line);
        auto [wx, wy] = textWnd.measureWordCenter(0, L"The ", L"ephemeral");

        ctx.lookup.onHoldTriggeredAt(wx, wy);
        for (int i = 0; i < 120 && !ctx.popup.isVisible(); ++i) {
            pumpMessages(5);
        }
        const float initialFadeAlpha = ctx.popup.fadeAlphaForQa();
        pumpMessages(145);
        const float settledFadeAlpha = ctx.popup.fadeAlphaForQa();
        ctx.popup.finishAnimationsNow();
        ctx.wordHighlight.finishAnimationsNow();
        pumpMessages(20);

        const bool popupVis = ctx.popup.isVisible() && IsWindowVisible(ctx.popup.hwnd()) != FALSE;
        const std::string hw = toLowerAscii(ctx.popup.displayedHeadword());
        const bool dictOk = ctx.popup.hasOfflineContent() && hw == "ephemeral";
        const bool hlVis = ctx.wordHighlight.isVisible();
        const bool snapOk = popupVis && ctx.popup.saveCardSnapshotPng(outDir + L"\\qa_smoke_hover_popup.png", 0xECEFF4);

        ctx.lookup.onPopupDismissed(true);
        const bool logicalHiddenImmediate = !ctx.popup.isVisible();
        const bool fadingOutStarted = ctx.popup.isFadingOutForQa() && IsWindowVisible(ctx.popup.hwnd()) != FALSE;
        const LRESULT fadeHitTest = SendMessageW(ctx.popup.hwnd(), WM_NCHITTEST, 0, MAKELPARAM(wx, wy));
        const bool fadeClickThrough = (fadeHitTest == HTTRANSPARENT);
        pumpMessages(145);
        const bool fadeOutCompleted = !ctx.popup.isFadingOutForQa() && IsWindowVisible(ctx.popup.hwnd()) == FALSE;
        const bool fadeCurveOk = (initialFadeAlpha < 0.75f && settledFadeAlpha >= 0.98f &&
                                  logicalHiddenImmediate && fadingOutStarted && fadeClickThrough && fadeOutCompleted);

        ctx.popup.hideImmediate();
        ctx.wordHighlight.hideImmediate();
        textWnd.destroy();
        if (ctx.applyConfig) ctx.applyConfig(origCfg);
        pumpMessages(40);

        rep.check("Live end-to-end hover lookup orchestrator -> ScreenCapture + WinRT OCR + Popup + WordHighlight",
                  created && popupVis && dictOk && hlVis && snapOk && fadeCurveOk,
                  "hw='" + hw + "' popupVis=" + std::to_string(popupVis) +
                  " dict=" + std::to_string(dictOk) + " hlVis=" + std::to_string(hlVis) +
                  " fade=" + std::to_string(fadeCurveOk));
    }

    // 2) Real end-to-end Settings DropdownOverlay child HWND mouse-click -> draft mutation -> dirty Save & Apply.
    if (qaSectionEnabled(ctx, "settings", true)) {
        AppConfig dropCfg = ctx.cfg;
        dropCfg.theme = "dark";
        dropCfg.ai.provider = "cloud_api";
        dropCfg.ai.cloudApiMode = "gemini";
        dropCfg.ai.geminiApiKey = "AIzaSySmokeTestKey123";
        dropCfg.ai.geminiTranslateOption = "gemini-4-live-translate";
        dropCfg.ai.geminiTtsVoice = "Puck";

        int appliedCount = 0;
        AppConfig appliedCfg;
        ctx.settings.show(ctx.hInst, ctx.ctrlHwnd, dropCfg, &ctx.modelMgr, [&](const AppConfig& c) {
            ++appliedCount;
            appliedCfg = c;
        });
        ctx.settings.selectTab(2);
        pumpMessages(100);

        const bool cleanBefore = !ctx.settings.hasPendingChanges();
        ctx.settings.openGeminiTransDropdownForQa();
        pumpMessages(60);

        HWND ddHwnd = ctx.settings.dropdownHwndForQa();
        POINT clickPt{};
        const bool gotPt = ctx.settings.dropdownUnselectedClientPtForQa(clickPt);
        const bool overlayOpen = (ddHwnd != nullptr && IsWindowVisible(ddHwnd) != FALSE &&
                                  ctx.settings.isCloudApiKeyVisibleForQa() && gotPt);
        bool snapOpen = false;
        if (overlayOpen) {
            const LPARAM lp = MAKELPARAM(clickPt.x, clickPt.y);
            SendMessageW(ddHwnd, WM_MOUSEMOVE, 0, lp);
            pumpMessages(30);
            snapOpen = saveHwndToPng(ctx.settings.hwnd(), outDir + L"\\qa_smoke_settings_dropdown.png");
            SendMessageW(ddHwnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
            SendMessageW(ddHwnd, WM_LBUTTONUP, 0, lp);
            pumpMessages(60);
        }

        const bool closedAfterClick = (ctx.settings.dropdownHwndForQa() == nullptr);
        const std::string pickedOpt = ctx.settings.draftConfigForQa().ai.geminiTranslateOption;
        const bool mutatedDraft = (!pickedOpt.empty() && pickedOpt != "gemini-4-live-translate");
        const bool dirtyAfterClick = ctx.settings.hasPendingChanges();

        // Verify On-Focus NativeEditHost: unfocused API key renders in D2D (no child EDIT HWND),
        // clicking activates & focuses the native EDIT, and wheel scrolling blurs it cleanly back to D2D.
        const bool d2dAtRest = !ctx.settings.isCloudApiKeyNativeFocusedForQa() &&
                               ctx.settings.isCloudApiKeyVisibleForQa();
        POINT keyPt{};
        bool focusedOnClick = false, blurredOnScroll = false;
        if (ctx.settings.cloudApiKeyCenterClientPtForQa(keyPt)) {
            const LPARAM keyLp = MAKELPARAM(keyPt.x, keyPt.y);
            SendMessageW(ctx.settings.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON, keyLp);
            SendMessageW(ctx.settings.hwnd(), WM_LBUTTONUP, 0, keyLp);
            pumpMessages(20);
            focusedOnClick = ctx.settings.isCloudApiKeyNativeFocusedForQa();
            SendMessageW(ctx.settings.hwnd(), WM_MOUSEWHEEL, MAKEWPARAM(0, -120), MAKELPARAM(450, 350));
            pumpMessages(80);
            blurredOnScroll = !ctx.settings.isCloudApiKeyNativeFocusedForQa();
        }
        const bool editScrollSyncOk = d2dAtRest && focusedOnClick && blurredOnScroll;

        const bool savedOk = ctx.settings.clickSaveForQa() && appliedCount == 1 &&
                             appliedCfg.ai.geminiTranslateOption == pickedOpt &&
                             !ctx.settings.hasPendingChanges();
        ctx.settings.close();
        pumpMessages(50);

        rep.check("Live Settings DropdownOverlay HWND mouse-click -> draft update -> dirty Save & Apply",
                  cleanBefore && overlayOpen && snapOpen && closedAfterClick && mutatedDraft &&
                  dirtyAfterClick && editScrollSyncOk && savedOk,
                  "open=" + std::to_string(overlayOpen) + " closed=" + std::to_string(closedAfterClick) +
                  " picked='" + pickedOpt + "' editSync=" + std::to_string(editScrollSyncOk) +
                  " dirty=" + std::to_string(dirtyAfterClick) + " saved=" + std::to_string(savedOk));
    }
}

} // namespace qa
} // namespace hoverdict
