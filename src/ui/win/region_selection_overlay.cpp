#include "ui/win/region_selection_overlay.h"
#include "common/log.h"
#include "input/hotkey_state.h"
#include "platform/display.h"
#include "platform/win/win32_window_utils.h"
#include "ui/theme_tokens.h"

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
    hInst_ = hInst;
    return true;
}

bool RegionSelectionOverlay::ensureWindowsCreated() {
    if (boxHwnd_ && veilHwnd_ && hintHwnd_) return true;
    if (!hInst_) hInst_ = GetModuleHandleW(nullptr);
    if (!veilBrush_) veilBrush_ = CreateSolidBrush(RGB(10, 14, 22));

    WNDCLASSEXW wcBox{
        sizeof(wcBox), 0,
        ui::windowThunk<RegionSelectionOverlay, &RegionSelectionOverlay::boxHwnd_, &RegionSelectionOverlay::handleBoxMessage>,
        0, 0, hInst_, nullptr, nullptr, nullptr, nullptr, kBoxClassName, nullptr
    };
    RegisterClassExW(&wcBox);

    WNDCLASSEXW wcVeil{
        sizeof(wcVeil), 0,
        ui::windowThunk<RegionSelectionOverlay, &RegionSelectionOverlay::veilHwnd_, &RegionSelectionOverlay::handleVeilMessage>,
        0, 0, hInst_, nullptr, LoadCursorW(nullptr, IDC_CROSS), nullptr, nullptr, kVeilClassName, nullptr
    };
    RegisterClassExW(&wcVeil);

    WNDCLASSEXW wcHint{
        sizeof(wcHint), 0,
        ui::windowThunk<RegionSelectionOverlay, &RegionSelectionOverlay::hintHwnd_, &RegionSelectionOverlay::handleHintMessage>,
        0, 0, hInst_, nullptr, nullptr, nullptr, nullptr, kHintClassName, nullptr
    };
    RegisterClassExW(&wcHint);

    if (!boxHwnd_) {
        boxHwnd_ = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
            kBoxClassName, L"HoverDictRegionBox", WS_POPUP,
            0, 0, 1, 1, nullptr, nullptr, hInst_, this);
    }
    if (!veilHwnd_) {
        veilHwnd_ = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
            kVeilClassName, L"HoverDictSnipVeil", WS_POPUP,
            0, 0, 1, 1, nullptr, nullptr, hInst_, this);
    }
    if (!hintHwnd_) {
        hintHwnd_ = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
            kHintClassName, L"HoverDictSnipHint", WS_POPUP,
            0, 0, 1, 1, nullptr, nullptr, hInst_, this);
    }

    if (!boxHwnd_ || !veilHwnd_ || !hintHwnd_) {
        destroy();
        return false;
    }

    SetLayeredWindowAttributes(veilHwnd_, 0, 34, LWA_ALPHA);
    SetWindowDisplayAffinity(boxHwnd_,  kWdaExcludeFromCapture);
    SetWindowDisplayAffinity(veilHwnd_, kWdaExcludeFromCapture);
    SetWindowDisplayAffinity(hintHwnd_, kWdaExcludeFromCapture);
    if (!vsyncReady_) vsyncReady_ = vsyncPacer_.start(boxHwnd_, WM_APP_REGION_VSYNC);
    return true;
}

void RegionSelectionOverlay::destroy() {
    hideImmediate();
    vsyncPacer_.shutdown();
    vsyncReady_ = false;
    boxBrush_.Reset();
    draftDashStyle_.Reset();
    cachedBoxRt_ = nullptr;
    boxSurf_.release();
    hintSurf_.release();
    if (boxHwnd_)  { DestroyWindow(boxHwnd_);  boxHwnd_ = nullptr; }
    if (veilHwnd_) { DestroyWindow(veilHwnd_); veilHwnd_ = nullptr; }
    if (hintHwnd_) { DestroyWindow(hintHwnd_); hintHwnd_ = nullptr; }
    if (veilBrush_) { DeleteObject(veilBrush_); veilBrush_ = nullptr; }
}

void RegionSelectionOverlay::hideBoxOnly() {
    if (vsyncReady_) {
        vsyncPacer_.setActive(false);
    }
    if (throttleTimerRunning_ && boxHwnd_) {
        KillTimer(boxHwnd_, kThrottleTimerId);
        throttleTimerRunning_ = false;
    }
    hasPendingRender_ = false;
    boxVisible_ = false;
    pendingRect_ = {};
    if (boxHwnd_) ShowWindow(boxHwnd_, SW_HIDE);
    boxBrush_.Reset();
    cachedBoxRt_ = nullptr;
    boxSurf_.releaseTargetOnly();
}

void RegionSelectionOverlay::stopSnipModeInternal() {
    if (!snipActive_) return;
    snipActive_ = false;
    snipDragging_ = false;
    if (veilHwnd_ && GetCapture() == veilHwnd_) ReleaseCapture();
    if (hintHwnd_) ShowWindow(hintHwnd_, SW_HIDE);
    if (veilHwnd_) ShowWindow(veilHwnd_, SW_HIDE);
    hintSurf_.releaseTargetOnly();
    if (onSnipHidden_) onSnipHidden_();
}

void RegionSelectionOverlay::hideImmediate() {
    stopSnipModeInternal();
    hideBoxOnly();
}

void RegionSelectionOverlay::handleDisplayOrDpiChange() {
    hideImmediate();
    boxBrush_.Reset();
    cachedBoxRt_ = nullptr;
    boxSurf_.releaseTargetOnly();
    hintSurf_.releaseTargetOnly();
}

bool RegionSelectionOverlay::saveBoxSnapshotPng(const std::wstring& path, uint32_t backdropRgb) const {
    return ui::savePremulDibSnapshotPng(boxSurf_.backBuffer(), path, backdropRgb);
}

void RegionSelectionOverlay::updateDragRect(const RectI& screenRect, bool dark) {
    if (screenRect.empty() || !ensureWindowsCreated()) return;
    dark_ = dark;
    pendingRect_ = screenRect;
    hasPendingRender_ = true;

    const POINT midPt{ (screenRect.left + screenRect.right) / 2,
                       (screenRect.top + screenRect.bottom) / 2 };
    vsyncPacer_.updateTargetMonitorAt(midPt);

    if (!boxVisible_) {
        if (throttleTimerRunning_) {
            KillTimer(boxHwnd_, kThrottleTimerId);
            throttleTimerRunning_ = false;
        }
        renderBoxNow();
        return;
    }

    if (vsyncReady_) {
        vsyncPacer_.requestSingleFrame();
    } else if (!throttleTimerRunning_) {
        const UINT fbMs = static_cast<UINT>(std::max(1, 1000 / std::max(30, vsyncPacer_.refreshHz())));
        SetTimer(boxHwnd_, kThrottleTimerId, fbMs, nullptr);
        throttleTimerRunning_ = true;
    }
}

void RegionSelectionOverlay::renderBoxNow(bool isRetry) {
    if (!boxHwnd_ || !hasPendingRender_ || pendingRect_.empty()) return;
    const RectI activeRect = pendingRect_;
    hasPendingRender_ = false;

    const int cx = (activeRect.left + activeRect.right) / 2;
    const int cy = (activeRect.top + activeRect.bottom) / 2;
    const uint32_t dpi = platform::getDpiAtPoint({ cx, cy });
    const float scale = std::max(1.0f, static_cast<float>(dpi) / 96.0f);
    const float padDip = 12.0f;
    const int padPx = static_cast<int>(std::ceil(padDip * scale));

    const int surfLeft = activeRect.left - padPx;
    const int surfTop  = activeRect.top - padPx;
    const int surfW = std::min(4096, activeRect.width() + padPx * 2);
    const int surfH = std::min(4096, activeRect.height() + padPx * 2);
    if (surfW <= 0 || surfH <= 0) return;

    if (!boxSurf_.beginDraw(surfW, surfH, scale, true, nullptr, true)) return;

    ID2D1RenderTarget* rt = boxSurf_.rt();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    const float bx0 = static_cast<float>(activeRect.left - surfLeft) / scale;
    const float by0 = static_cast<float>(activeRect.top - surfTop) / scale;
    const float bx1 = static_cast<float>(activeRect.right - surfLeft) / scale;
    const float by1 = static_cast<float>(activeRect.bottom - surfTop) / scale;
    const float bw = std::max(1.0f, bx1 - bx0);
    const float bh = std::max(1.0f, by1 - by0);
    const bool ready = HotkeyStateMachine::isIntentionalCropBox(activeRect, dpi, 200);
    const float rad = std::min({ 4.0f, bw * 0.25f, bh * 0.25f });

    // Pixel-align the selection border so all four edges and corners render cleanly and uniformly.
    const float halfPxDip = 0.5f / scale;
    const float ax0 = std::round(bx0 * scale) / scale + halfPxDip;
    const float ay0 = std::round(by0 * scale) / scale + halfPxDip;
    const float ax1 = std::max(ax0 + 1.0f, std::round(bx1 * scale) / scale - halfPxDip);
    const float ay1 = std::max(ay0 + 1.0f, std::round(by1 * scale) / scale - halfPxDip);
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(ax0, ay0, ax1, ay1), rad, rad);

    if (cachedBoxRt_ != rt || !boxBrush_) {
        boxBrush_.Reset();
        if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &boxBrush_)) || !boxBrush_) {
            boxSurf_.endDrawToLayeredWindow(boxHwnd_, { surfLeft, surfTop }, 255);
            return;
        }
        cachedBoxRt_ = rt;
    }
    auto setBrush = [&](ui::RgbaColor c) -> ID2D1SolidColorBrush* {
        boxBrush_->SetColor(D2D1::ColorF(c.r, c.g, c.b, c.a));
        return boxBrush_.Get();
    };
    const auto boxCol = ui::regionBoxColors(dark_);

    if (ready) {
        rt->FillRoundedRectangle(rr, setBrush(boxCol.fill));
        rt->DrawRoundedRectangle(rr, setBrush(boxCol.halo), 3.0f);
        rt->DrawRoundedRectangle(rr, setBrush(boxCol.border), 1.6f);
    } else {
        if (!draftDashStyle_ && boxSurf_.factory()) {
            const float dashes[] = { 3.5f, 3.0f };
            boxSurf_.factory()->CreateStrokeStyle(
                D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                                            D2D1_LINE_JOIN_MITER, 10.0f, D2D1_DASH_STYLE_CUSTOM, 0.0f),
                dashes, static_cast<UINT32>(std::size(dashes)), &draftDashStyle_);
        }
        rt->FillRoundedRectangle(rr, setBrush(boxCol.draftFill));
        rt->DrawRoundedRectangle(rr, setBrush(boxCol.draftDash), 1.35f, draftDashStyle_.Get());
    }

    if (!boxSurf_.endDrawToLayeredWindow(boxHwnd_, { surfLeft, surfTop }, 255)) {
        boxBrush_.Reset();
        cachedBoxRt_ = nullptr;
        if (!isRetry) {
            hasPendingRender_ = true;
            renderBoxNow(true);
        }
        return;
    }
    if (!boxVisible_) {
        SetWindowPos(boxHwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        boxVisible_ = true;
    }
}

void RegionSelectionOverlay::showHintPill(UiLang uiLang, bool dark) {
    if (!hintHwnd_) return;
    POINT cur{};
    GetCursorPos(&cur);
    HMONITOR hMon = MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (!GetMonitorInfoW(hMon, &mi)) return;

    const uint32_t dpi = platform::win32::queryMonitorDpi(hMon);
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

    hintSurf_.endDrawToLayeredWindow(hintHwnd_, { dstX, dstY }, 255);
    SetWindowPos(hintHwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void RegionSelectionOverlay::startSnipMode(UiLang uiLang, bool dark) {
    if (!ensureWindowsCreated()) return;
    hideImmediate();

    dark_ = dark;
    snipActive_ = true;
    snipDragging_ = false;

    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);

    SetWindowPos(veilHwnd_, HWND_TOPMOST, vx, vy, vw, vh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    showHintPill(uiLang, dark);
}

LRESULT RegionSelectionOverlay::handleBoxMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_NCHITTEST:     return HTTRANSPARENT;
        case WM_APP_REGION_VSYNC: {
            platform::win32::VsyncFramePacer::ScopedTickAck ack(vsyncPacer_);
            if (hasPendingRender_) renderBoxNow();
            return 0;
        }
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
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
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
            const uint32_t dpi = platform::getDpiAtPoint({ pt.x, pt.y });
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
            const uint32_t dpi = platform::getDpiAtPoint({ pt.x, pt.y });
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
