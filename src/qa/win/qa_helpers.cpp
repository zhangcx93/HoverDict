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
// Shared Capture -> OCR -> VLM & Popup Snapshot helpers
// =============================================================================

void runCaptureOcrAi(QaAppContext& ctx,
                     int screenX, int screenY,
                     const std::vector<std::string>& srcLangs,
                     const std::string& targetLang,
                     bool runAi,
                     CapturedImage& outImg,
                     OcrHit& outHit,
                     AiExplainResult& outAi,
                     bool forceFallbackCrop) {
    outImg = {};
    outHit = {};
    outAi = {};
    if (!ctx.capture.captureAroundCursor(screenX, screenY, outImg)) return;

    OcrPickupOptions opts;
    opts.sourceLanguages = srcLangs;
    outHit = ctx.ocr.recognizeAtCursor(outImg, [&ctx](const std::string& w) {
        return ctx.dictMgr.lookup(w).found;
    }, opts);

    if (!runAi) return;

    AppConfig c = ctx.cfg;
    c.sourceLanguages = srcLangs;
    c.targetLanguage = targetLang;
    auto dictLookupFn = [&ctx](const std::string& w) { return ctx.dictMgr.lookup(w); };

    CjkGlyphMatch cjkMatch;
    attachCjkPixelGlyphHint(&ctx.cjkGlyphMatcher, dictLookupFn, c, outImg, outHit, cjkMatch);

    std::vector<uint8_t> jpg;
    VlmCropMode cm = forceFallbackCrop
        ? VlmCropMode::VisionFallback
        : (outHit.found ? (outHit.hasSentenceContext ? VlmCropMode::ProseParagraph : VlmCropMode::VisualScene)
                        : VlmCropMode::VisionFallback);
    const RectI* focus = (cm == VlmCropMode::ProseParagraph && !outHit.paragraphRect.empty())
        ? &outHit.paragraphRect : nullptr;
    const int glyphH = !outHit.wordRect.empty() ? outHit.wordRect.height()
                                                : (cjkMatch.valid ? cjkMatch.glyphScreenRect.height() : 0);
    if (ScreenCapture::encodeRoiWithCursorMarkerJpeg(outImg, jpg, 1152, 85, focus, cm, 720, glyphH)) {
        DictEntry initDict = outHit.found ? ctx.dictMgr.lookup(outHit.word) : DictEntry{};
        outAi = AiClient::explainAndTranslate(c, outHit, jpg, nullptr, &outImg.context,
                                              outHit.found ? &initDict : nullptr);
        refineVlmLookAlikeWithGlyphMatcher(&ctx.cjkGlyphMatcher, dictLookupFn, c, outImg, outHit, cjkMatch,
                                           nullptr, outAi);
    }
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

} // namespace qa
} // namespace hoverdict
