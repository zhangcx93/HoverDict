#include "ui/win/region_selection_overlay.h"
#include "capture/win/screen_context_win.h"
#include "common/log.h"
#include "input/hotkey_state.h"

#include <algorithm>
#include <cmath>
#include <windowsx.h>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

namespace {

constexpr wchar_t kBoxClassName[]  = L"HoverDict_RegionBoxWnd";
constexpr wchar_t kVeilClassName[] = L"HoverDict_SnipVeilWnd";
constexpr wchar_t kHintClassName[] = L"HoverDict_SnipHintWnd";
constexpr DWORD kWdaExcludeFromCapture = 0x00000011u;

RectI normPoints(POINT a, POINT b) {
    return { std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y) };
}

} // namespace

RegionSelectionOverlay::RegionSelectionOverlay() = default;
RegionSelectionOverlay::~RegionSelectionOverlay() { destroy(); }

bool RegionSelectionOverlay::create(HINSTANCE hInst) {
    if (!boxSurf_.initMinimal(false)) {
        logErr("RegionSelectionOverlay: failed to init box Direct2D surface");
        return false;
    }
    if (!hintSurf_.init(UiLang::En)) {
        logErr("RegionSelectionOverlay: failed to init hint Direct2D surface");
        return false;
    }
    veilBrush_ = CreateSolidBrush(RGB(10, 14, 22));

    WNDCLASSEXW wcBox{
        sizeof(wcBox), 0,
        ui::windowThunk<RegionSelectionOverlay, &RegionSelectionOverlay::boxHwnd_, &RegionSelectionOverlay::handleBoxMessage>,
        0, 0, hInst, nullptr, nullptr, nullptr, nullptr, kBoxClassName, nullptr
    };
    RegisterClassExW(&wcBox);

    WNDCLASSEXW wcVeil{
        sizeof(wcVeil), 0,
        ui::windowThunk<RegionSelectionOverlay, &RegionSelectionOverlay::veilHwnd_, &RegionSelectionOverlay::handleVeilMessage>,
        0, 0, hInst, nullptr, LoadCursorW(nullptr, IDC_CROSS), nullptr, nullptr, kVeilClassName, nullptr
    };
    RegisterClassExW(&wcVeil);

    WNDCLASSEXW wcHint{
        sizeof(wcHint), 0,
        ui::windowThunk<RegionSelectionOverlay, &RegionSelectionOverlay::hintHwnd_, &RegionSelectionOverlay::handleHintMessage>,
        0, 0, hInst, nullptr, nullptr, nullptr, nullptr, kHintClassName, nullptr
    };
    RegisterClassExW(&wcHint);

    boxHwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kBoxClassName, L"HoverDictRegionBox", WS_POPUP,
        0, 0, 1, 1, nullptr, nullptr, hInst, this);
    veilHwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kVeilClassName, L"HoverDictSnipVeil", WS_POPUP,
        0, 0, 1, 1, nullptr, nullptr, hInst, this);
    hintHwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kHintClassName, L"HoverDictSnipHint", WS_POPUP,
        0, 0, 1, 1, nullptr, nullptr, hInst, this);

    if (!boxHwnd_ || !veilHwnd_ || !hintHwnd_) {
        destroy();
        return false;
    }

    SetLayeredWindowAttributes(veilHwnd_, 0, 34, LWA_ALPHA);
    SetWindowDisplayAffinity(boxHwnd_,  kWdaExcludeFromCapture);
    SetWindowDisplayAffinity(veilHwnd_, kWdaExcludeFromCapture);
    SetWindowDisplayAffinity(hintHwnd_, kWdaExcludeFromCapture);
    return true;
}

void RegionSelectionOverlay::destroy() {
    hideImmediate();
    boxSurf_.release();
    hintSurf_.release();
    if (boxHwnd_)  { DestroyWindow(boxHwnd_);  boxHwnd_ = nullptr; }
    if (veilHwnd_) { DestroyWindow(veilHwnd_); veilHwnd_ = nullptr; }
    if (hintHwnd_) { DestroyWindow(hintHwnd_); hintHwnd_ = nullptr; }
    if (veilBrush_) { DeleteObject(veilBrush_); veilBrush_ = nullptr; }
}

void RegionSelectionOverlay::hideBoxOnly() {
    if (throttleTimerRunning_ && boxHwnd_) {
        KillTimer(boxHwnd_, kThrottleTimerId);
        throttleTimerRunning_ = false;
    }
    hasPendingRender_ = false;
    boxVisible_ = false;
    activeRect_ = {};
    pendingRect_ = {};
    if (boxHwnd_) ShowWindow(boxHwnd_, SW_HIDE);
}

void RegionSelectionOverlay::stopSnipModeInternal() {
    if (!snipActive_) return;
    snipActive_ = false;
    snipDragging_ = false;
    if (veilHwnd_ && GetCapture() == veilHwnd_) ReleaseCapture();
    if (hintHwnd_) ShowWindow(hintHwnd_, SW_HIDE);
    if (veilHwnd_) ShowWindow(veilHwnd_, SW_HIDE);
}

void RegionSelectionOverlay::hideImmediate() {
    stopSnipModeInternal();
    hideBoxOnly();
}

void RegionSelectionOverlay::handleDisplayOrDpiChange() {
    hideImmediate();
    boxSurf_.releaseTargetOnly();
    hintSurf_.releaseTargetOnly();
}

void RegionSelectionOverlay::updateDragRect(const RectI& screenRect, bool dark) {
    if (!boxHwnd_ || screenRect.empty()) return;
    dark_ = dark;
    pendingRect_ = screenRect;
    hasPendingRender_ = true;

    const auto now = std::chrono::steady_clock::now();
    const double sinceLastMs = boxVisible_
        ? std::chrono::duration<double, std::milli>(now - lastRender_).count()
        : 100.0;
    if (sinceLastMs >= 7.0) {
        if (throttleTimerRunning_) {
            KillTimer(boxHwnd_, kThrottleTimerId);
            throttleTimerRunning_ = false;
        }
        renderBoxNow();
    } else if (!throttleTimerRunning_) {
        SetTimer(boxHwnd_, kThrottleTimerId, 8, nullptr);
        throttleTimerRunning_ = true;
    }
}

void RegionSelectionOverlay::renderBoxNow(bool isRetry) {
    if (!boxHwnd_ || !hasPendingRender_ || pendingRect_.empty()) return;
    activeRect_ = pendingRect_;
    hasPendingRender_ = false;
    lastRender_ = std::chrono::steady_clock::now();

    const int cx = (activeRect_.left + activeRect_.right) / 2;
    const int cy = (activeRect_.top + activeRect_.bottom) / 2;
    const uint32_t dpi = queryMonitorDpiAtPoint(cx, cy);
    const float scale = std::max(1.0f, static_cast<float>(dpi) / 96.0f);
    const float padDip = 12.0f;
    const int padPx = static_cast<int>(std::ceil(padDip * scale));

    const int surfLeft = activeRect_.left - padPx;
    const int surfTop  = activeRect_.top - padPx;
    const int surfW = std::min(4096, activeRect_.width() + padPx * 2);
    const int surfH = std::min(4096, activeRect_.height() + padPx * 2);
    if (surfW <= 0 || surfH <= 0) return;

    if (!boxSurf_.beginDraw(surfW, surfH, scale, true)) return;

    ID2D1RenderTarget* rt = boxSurf_.rt();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    const float bx0 = static_cast<float>(activeRect_.left - surfLeft) / scale;
    const float by0 = static_cast<float>(activeRect_.top - surfTop) / scale;
    const float bx1 = static_cast<float>(activeRect_.right - surfLeft) / scale;
    const float by1 = static_cast<float>(activeRect_.bottom - surfTop) / scale;
    const float bw = std::max(1.0f, bx1 - bx0);
    const float bh = std::max(1.0f, by1 - by0);
    const bool ready = HotkeyStateMachine::isIntentionalCropBox(activeRect_, dpi, 200);
    const float rad = std::min({ 6.0f, bw * 0.25f, bh * 0.25f });

    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(bx0, by0, bx1, by1), rad, rad);

    if (ready) {
        // Subtle luminous fill + dark contrast halo + crisp vibrant accent border + corner brackets
        ComPtr<ID2D1SolidColorBrush> fillBr, haloBr, borderBr, cornerBr;
        rt->CreateSolidColorBrush(dark_ ? ui::rgba(62, 178, 255, 0.13f) : ui::rgba(26, 118, 232, 0.11f), &fillBr);
        rt->CreateSolidColorBrush(ui::rgba(8, 12, 22, 0.42f), &haloBr);
        rt->CreateSolidColorBrush(dark_ ? ui::rgba(86, 206, 255, 0.96f) : ui::rgba(26, 118, 232, 0.94f), &borderBr);
        rt->CreateSolidColorBrush(dark_ ? ui::rgba(195, 240, 255, 0.98f) : ui::rgba(15, 92, 204, 0.98f), &cornerBr);

        rt->FillRoundedRectangle(rr, fillBr.Get());
        rt->DrawRoundedRectangle(rr, haloBr.Get(), 3.4f);
        rt->DrawRoundedRectangle(rr, borderBr.Get(), 1.75f);

        const float arm = std::min({ 11.0f, bw * 0.28f, bh * 0.35f });
        if (arm >= 4.0f) {
            ComPtr<ID2D1StrokeStyle> capStyle;
            boxSurf_.factory()->CreateStrokeStyle(
                D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                            D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
                nullptr, 0, &capStyle);
            auto drawCorner = [&](float x, float y, float dx, float dy) {
                rt->DrawLine(D2D1::Point2F(x, y), D2D1::Point2F(x + dx, y), cornerBr.Get(), 2.3f, capStyle.Get());
                rt->DrawLine(D2D1::Point2F(x, y), D2D1::Point2F(x, y + dy), cornerBr.Get(), 2.3f, capStyle.Get());
            };
            const float o = 0.25f;
            drawCorner(bx0 + o, by0 + o,  arm,  arm);
            drawCorner(bx1 - o, by0 + o, -arm,  arm);
            drawCorner(bx0 + o, by1 - o,  arm, -arm);
            drawCorner(bx1 - o, by1 - o, -arm, -arm);
        }
    } else {
        // Still below intentional box threshold -> faint dashed outline (releasing now triggers original click)
        ComPtr<ID2D1SolidColorBrush> fillBr, dashBr;
        rt->CreateSolidColorBrush(ui::rgba(148, 172, 204, 0.05f), &fillBr);
        rt->CreateSolidColorBrush(dark_ ? ui::rgba(180, 204, 232, 0.62f) : ui::rgba(64, 92, 130, 0.62f), &dashBr);
        ComPtr<ID2D1StrokeStyle> dashStyle;
        const float dashes[] = { 3.5f, 3.0f };
        boxSurf_.factory()->CreateStrokeStyle(
            D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                                        D2D1_LINE_JOIN_MITER, 10.0f, D2D1_DASH_STYLE_CUSTOM, 0.0f),
            dashes, static_cast<UINT32>(std::size(dashes)), &dashStyle);
        rt->FillRoundedRectangle(rr, fillBr.Get());
        rt->DrawRoundedRectangle(rr, dashBr.Get(), 1.35f, dashStyle.Get());
    }

    if (!boxVisible_) {
        SetWindowPos(boxHwnd_, HWND_TOPMOST, surfLeft, surfTop, surfW, surfH, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        boxVisible_ = true;
    } else {
        SetWindowPos(boxHwnd_, HWND_TOPMOST, surfLeft, surfTop, surfW, surfH, SWP_NOACTIVATE);
    }

    if (!boxSurf_.endDrawToLayeredWindow(boxHwnd_, { surfLeft, surfTop }, 255)) {
        if (!isRetry) {
            hasPendingRender_ = true;
            renderBoxNow(true);
        }
    }
}

void RegionSelectionOverlay::showHintPill(UiLang uiLang, bool dark) {
    if (!hintHwnd_) return;
    POINT cur{};
    GetCursorPos(&cur);
    HMONITOR hMon = MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (!GetMonitorInfoW(hMon, &mi)) return;

    const uint32_t dpi = queryMonitorDpi(hMon);
    const float scale = std::max(1.0f, static_cast<float>(dpi) / 96.0f);
    hintSurf_.setUiLanguage(uiLang);

    const std::wstring text = trW(uiLang, StrId::SnipHintBanner);
    const ui::TextStyle style = ui::text::caption(true);
    const float textW = hintSurf_.measureTextW(text, style, 620.0f);
    const float padDip = 10.0f;
    const float pillW = std::clamp(textW + 44.0f, 240.0f, 680.0f);
    const float pillH = 34.0f;
    const int surfW = static_cast<int>(std::ceil((pillW + padDip * 2.0f) * scale));
    const int surfH = static_cast<int>(std::ceil((pillH + padDip * 2.0f) * scale));

    const int monMidX = (mi.rcWork.left + mi.rcWork.right) / 2;
    const int dstX = monMidX - surfW / 2;
    const int dstY = mi.rcWork.top + static_cast<int>(std::round(18.0f * scale));

    if (!hintSurf_.beginDraw(surfW, surfH, scale, true)) return;
    ID2D1RenderTarget* rt = hintSurf_.rt();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    const auto pal = ui::getPalette(dark);
    ComPtr<ID2D1SolidColorBrush> shBr, bgBr, bdBr, dotBr, txtBr;
    rt->CreateSolidColorBrush(ui::withAlpha(pal.shadowColor, 0.32f), &shBr);
    rt->CreateSolidColorBrush(ui::withAlpha(pal.popupBg, 0.96f), &bgBr);
    rt->CreateSolidColorBrush(pal.accentBorder, &bdBr);
    rt->CreateSolidColorBrush(pal.accent, &dotBr);
    rt->CreateSolidColorBrush(pal.textPrimary, &txtBr);

    D2D1_ROUNDED_RECT shRR = D2D1::RoundedRect(
        D2D1::RectF(padDip - 2.0f, padDip + 2.0f, padDip + pillW + 2.0f, padDip + pillH + 5.0f),
        pillH * 0.5f, pillH * 0.5f);
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
        D2D1::RectF(padDip, padDip, padDip + pillW, padDip + pillH),
        pillH * 0.5f, pillH * 0.5f);
    rt->FillRoundedRectangle(shRR, shBr.Get());
    rt->FillRoundedRectangle(rr, bgBr.Get());
    rt->DrawRoundedRectangle(rr, bdBr.Get(), 1.1f);

    const float midY = padDip + pillH * 0.5f;
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(padDip + 16.0f, midY), 3.5f, 3.5f), dotBr.Get());

    if (IDWriteTextFormat* tf = hintSurf_.formats().get(style)) {
        const auto& fm = hintSurf_.formats().metrics(style);
        ComPtr<IDWriteTextLayout> tl;
        if (SUCCEEDED(hintSurf_.dwrite()->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()),
                                                           tf, pillW - 36.0f, 24.0f, &tl)) && tl) {
            rt->DrawTextLayout(D2D1::Point2F(padDip + 27.0f, midY - fm.opticalMidOffset), tl.Get(), txtBr.Get());
        }
    }

    SetWindowPos(hintHwnd_, HWND_TOPMOST, dstX, dstY, surfW, surfH, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    hintSurf_.endDrawToLayeredWindow(hintHwnd_, { dstX, dstY }, 255);
}

void RegionSelectionOverlay::startSnipMode(UiLang uiLang, bool dark) {
    if (!veilHwnd_ || !boxHwnd_) return;
    hideImmediate();

    snipLang_ = uiLang;
    dark_ = dark;
    snipActive_ = true;
    snipDragging_ = false;

    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);

    SetWindowPos(veilHwnd_, HWND_TOPMOST, vx, vy, vw, vh, SWP_SHOWWINDOW);
    SetForegroundWindow(veilHwnd_);
    SetFocus(veilHwnd_);
    showHintPill(uiLang, dark);
}

LRESULT RegionSelectionOverlay::handleBoxMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_NCHITTEST:     return HTTRANSPARENT;
        case WM_TIMER:
            if (wParam == kThrottleTimerId) {
                KillTimer(boxHwnd_, kThrottleTimerId);
                throttleTimerRunning_ = false;
                if (hasPendingRender_) renderBoxNow();
                return 0;
            }
            break;
        default: break;
    }
    return DefWindowProcW(boxHwnd_, msg, wParam, lParam);
}

LRESULT RegionSelectionOverlay::handleHintMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    return DefWindowProcW(hintHwnd_, msg, wParam, lParam);
}

LRESULT RegionSelectionOverlay::handleVeilMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_SETCURSOR:
            SetCursor(LoadCursorW(nullptr, IDC_CROSS));
            return TRUE;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(veilHwnd_, &ps);
            if (hdc && veilBrush_) FillRect(hdc, &ps.rcPaint, veilBrush_);
            EndPaint(veilHwnd_, &ps);
            return 0;
        }
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            if (wParam == VK_ESCAPE) {
                hideImmediate();
                return 0;
            }
            break;
        case WM_RBUTTONUP:
            hideImmediate();
            return 0;
        case WM_LBUTTONDOWN: {
            if (!snipActive_) return 0;
            POINT pt{};
            GetCursorPos(&pt);
            snipDragging_ = true;
            snipStart_ = pt;
            SetCapture(veilHwnd_);
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (!snipActive_ || !snipDragging_) return 0;
            POINT pt{};
            GetCursorPos(&pt);
            RectI box = normPoints(snipStart_, pt);
            const uint32_t dpi = queryMonitorDpiAtPoint(pt.x, pt.y);
            if (boxVisible_ || HotkeyStateMachine::shouldShowRegionPreview(box, dpi)) {
                updateDragRect(box, dark_);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            if (!snipActive_ || !snipDragging_) return 0;
            POINT pt{};
            GetCursorPos(&pt);
            RectI box = normPoints(snipStart_, pt);
            const uint32_t dpi = queryMonitorDpiAtPoint(pt.x, pt.y);
            hideImmediate();
            if (HotkeyStateMachine::isIntentionalCropBox(box, dpi, 200) && onSnipCommit_) {
                onSnipCommit_(box);
            }
            return 0;
        }
        case WM_CAPTURECHANGED:
            if (snipActive_ && snipDragging_) hideImmediate();
            return 0;
        default: break;
    }
    return DefWindowProcW(veilHwnd_, msg, wParam, lParam);
}

} // namespace hoverdict
