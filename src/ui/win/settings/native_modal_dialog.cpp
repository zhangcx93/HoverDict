#include "ui/win/settings/native_modal_dialog.h"
#include "platform/win/win32_window_utils.h"

#include <windowsx.h>
#include <algorithm>
#include <cmath>

namespace hoverdict {

namespace {
constexpr UINT WM_APP_MODAL_VSYNC = WM_APP + 62;
} // namespace

NativeModalDialogBase::~NativeModalDialogBase() {
    close();
}

void NativeModalDialogBase::close() {
    stopAnimPacer();
    vsyncPacer_.shutdown();
    vsyncReady_ = false;
    hoverPaintPending_ = false;
    scrollTargetPtr_ = nullptr;
    if (hwnd_) {
        HWND owner = owner_;
        if (ownerDisabled_ && owner && IsWindow(owner)) {
            EnableWindow(owner, TRUE);
            ownerDisabled_ = false;
        }
        HWND h = hwnd_;
        hwnd_ = nullptr;
        DestroyWindow(h);
        if (owner && IsWindow(owner)) SetForegroundWindow(owner);
    } else if (ownerDisabled_ && owner_ && IsWindow(owner_)) {
        EnableWindow(owner_, TRUE);
        ownerDisabled_ = false;
    }
    surface_.release();
    appIcons_.reset();
    editHost_.resetResources();
    targets_.clear();
    targets_.shrink_to_fit();
}

void NativeModalDialogBase::updateThemeVisuals() {
    editHost_.updateTheme(dark_);
    if (hwnd_) {
        ui::applyWindowTheme(hwnd_, dark_);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

bool NativeModalDialogBase::beginLayout() {
    if (!hwnd_) return false;
    if (!inDpiChange_) {
        dpiScale_ = ui::queryWindowDpiScale(hwnd_);
    }
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    clientW_ = static_cast<float>(rc.right - rc.left) / dpiScale_;
    clientH_ = static_cast<float>(rc.bottom - rc.top) / dpiScale_;
    targets_.clear();
    return true;
}

void NativeModalDialogBase::addClippedTarget(int kind, const RectF& r, const RectF& clip, int idx) {
    if (r.bottom <= clip.top || r.top >= clip.bottom) return;
    RectF clipped{ r.left, std::max(r.top, clip.top), r.right, std::min(r.bottom, clip.bottom) };
    if (clipped.bottom > clipped.top && clipped.right > clipped.left) {
        addTarget(kind, clipped, idx);
    }
}

void NativeModalDialogBase::startAnimPacer() {
    if (!hwnd_ || !vsyncReady_ || animRunning_) return;
    lastAnimTick_ = std::chrono::steady_clock::now();
    vsyncPacer_.setActive(true);
    animRunning_ = true;
}

void NativeModalDialogBase::stopAnimPacer() {
    if (!animRunning_) return;
    vsyncPacer_.setActive(false);
    animRunning_ = false;
}

void NativeModalDialogBase::requestHoverRepaint() {
    if (!hwnd_) return;
    if (vsyncReady_ && !animRunning_) {
        hoverPaintPending_ = true;
        vsyncPacer_.requestSingleFrame();
    } else if (!vsyncReady_) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void NativeModalDialogBase::tickAnimation() {
    if (!hwnd_ || !scrollTargetPtr_) {
        stopAnimPacer();
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const float dt = std::clamp(std::chrono::duration<float>(now - lastAnimTick_).count(), 0.0005f, 0.05f);
    lastAnimTick_ = now;

    const float eps = 0.35f / std::max(1.0f, dpiScale_);
    const float blend = 1.0f - std::exp(-30.0f * dt);
    targetScrollY_ = std::clamp(targetScrollY_, 0.0f, scrollMaxY_);
    float cur = *scrollTargetPtr_;
    bool keepRunning = false;
    if (std::fabs(targetScrollY_ - cur) > eps) {
        cur += (targetScrollY_ - cur) * blend;
        if (std::fabs(targetScrollY_ - cur) > eps) keepRunning = true;
        else cur = targetScrollY_;
    } else {
        cur = targetScrollY_;
    }
    *scrollTargetPtr_ = cur;
    hoverPaintPending_ = false;
    onComputeLayout();
    onPositionEdits();
    InvalidateRect(hwnd_, nullptr, FALSE);
    if (!keepRunning) stopAnimPacer();
}

bool NativeModalDialogBase::applyScrollWheel(float& scrollY, float maxScrollY, int delta, float step) {
    if (maxScrollY <= 0.5f) return false;
    const float lineH = std::max(14.0f, step / 2.2f);
    const float stepDip = platform::win32::querySystemWheelScrollDip(delta, lineH, lineH * 16.0f);
    if (vsyncReady_ && hwnd_) {
        const float base = (animRunning_ && scrollTargetPtr_ == &scrollY) ? targetScrollY_ : scrollY;
        const float next = std::clamp(base - stepDip, 0.0f, maxScrollY);
        if (std::fabs(next - scrollY) <= 0.01f && std::fabs(next - targetScrollY_) <= 0.01f) return false;
        scrollTargetPtr_ = &scrollY;
        scrollMaxY_ = maxScrollY;
        targetScrollY_ = next;
        startAnimPacer();
        return false;
    }
    float next = std::max(0.0f, std::min(maxScrollY, scrollY - stepDip));
    if (std::fabs(next - scrollY) <= 0.01f) return false;
    scrollY = next;
    return true;
}

void NativeModalDialogBase::relayoutAndRepaint() {
    stopAnimPacer();
    scrollTargetPtr_ = nullptr;
    hoverPaintPending_ = false;
    hoveredTargetIdx_ = -1;
    onComputeLayout();
    onPositionEdits();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

bool NativeModalDialogBase::createModalWindow(HINSTANCE hInst,
                                              HWND owner,
                                              const wchar_t* className,
                                              const wchar_t* title,
                                              float widthDip,
                                              float heightDip,
                                              bool dark,
                                              UiLang uiLang,
                                              ClosedCallback onClosed) {
    if (hwnd_) {
        SetForegroundWindow(hwnd_);
        return true;
    }
    hInst_ = hInst;
    owner_ = owner;
    dark_ = dark;
    uiLang_ = uiLang;
    onClosed_ = std::move(onClosed);
    hoveredTargetIdx_ = -1;
    trackingMouseLeave_ = false;
    hoverPaintPending_ = false;
    scrollTargetPtr_ = nullptr;
    lastMouseClientPx_ = { -99999, -99999 };

    if (!surface_.init(uiLang_)) return false;
    surface_.setUiLanguage(uiLang_);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = ui::windowThunk<NativeModalDialogBase, &NativeModalDialogBase::hwnd_,
                                     &NativeModalDialogBase::handleMessage>;
    wc.hInstance = hInst_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = className;
    applyAppIconToWndClass(wc, hInst_);
    RegisterClassExW(&wc);

    HMONITOR hMon = (owner && IsWindow(owner))
        ? MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST)
        : MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    UINT dpi = (owner && IsWindow(owner))
        ? ui::queryWindowDpi(owner)
        : std::max<UINT>(96, platform::win32::queryMonitorDpi(hMon));
    dpiScale_ = ui::dpiToScale(dpi);

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
    DWORD exStyle = WS_EX_DLGMODALFRAME;
    RECT wr{ 0, 0, static_cast<LONG>(std::round(widthDip * dpiScale_)),
             static_cast<LONG>(std::round(heightDip * dpiScale_)) };
    AdjustWindowRectExForDpi(&wr, style, FALSE, exStyle, dpi);
    int winW = wr.right - wr.left;
    int winH = wr.bottom - wr.top;

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);

    int x = mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - winW) / 2;
    int y = mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - winH) / 2;
    RECT orc{};
    if (owner && IsWindow(owner) && GetWindowRect(owner, &orc)) {
        x = orc.left + ((orc.right - orc.left) - winW) / 2;
        y = orc.top + ((orc.bottom - orc.top) - winH) / 2;
    }
    ui::clampRectToMonitorWorkArea(x, y, winW, winH, hMon, 12);

    if (owner && IsWindow(owner) && IsWindowEnabled(owner)) {
        EnableWindow(owner, FALSE);
        ownerDisabled_ = true;
    }

    hwnd_ = CreateWindowExW(exStyle, className, title, style, x, y, winW, winH, owner, nullptr, hInst_, this);
    if (!hwnd_) {
        if (ownerDisabled_ && owner && IsWindow(owner)) {
            EnableWindow(owner, TRUE);
            ownerDisabled_ = false;
        }
        return false;
    }

    vsyncReady_ = vsyncPacer_.start(hwnd_, WM_APP_MODAL_VSYNC);
    if (vsyncReady_) vsyncPacer_.updateTargetMonitor(hwnd_);
    ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    return true;
}

bool NativeModalDialogBase::isTargetHovered(int kind, int idx) const {
    if (hoveredTargetIdx_ < 0 || hoveredTargetIdx_ >= static_cast<int>(targets_.size())) return false;
    const auto& t = targets_[hoveredTargetIdx_];
    return t.kind == kind && (idx < 0 || t.index == idx);
}

std::vector<ui::SegmentItem> NativeModalDialogBase::collectSegments(int actionKind, int count) const {
    std::vector<ui::SegmentItem> items(static_cast<size_t>(count));
    for (const auto& t : targets_) {
        if (t.kind == actionKind && t.index >= 0 && t.index < count) {
            items[static_cast<size_t>(t.index)] = { t.rect, isTargetHovered(actionKind, t.index) };
        }
    }
    return items;
}

void NativeModalDialogBase::onDialogClosed() {
    if (onClosed_) {
        auto cb = std::move(onClosed_);
        cb();
    }
}

void NativeModalDialogBase::paintToDC(HDC dc) {
    if (!hwnd_ || !dc) return;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int wPx = rc.right - rc.left;
    int hPx = rc.bottom - rc.top;
    if (wPx <= 0 || hPx <= 0 || !surface_.beginDraw(wPx, hPx, dpiScale_, false, nullptr, true)) return;

    const auto pal = ui::getPalette(dark_);
    surface_.rt()->Clear(pal.canvasBg);
    const ui::UiBrushes& br = surface_.brushes(pal, dark_);
    ui::UiPainter painter{ surface_.rt(), surface_.dwrite(), pal, surface_.formats(), br, dark_ };
    onRender(painter);
    surface_.endDrawAndBlit(dc, wPx, hPx);
}

LRESULT NativeModalDialogBase::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE:
            editHost_.attach(hwnd_, hInst_, {
                [this](HWND e) { onEditEnter(e); },
                [this]() { if (!onEscapeKey()) close(); },
                [this]() { if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE); },
                [this]() { onEditInteraction(); }
            });
            onCreateControls();
            appIcons_.load(hInst_);
            appIcons_.applyTo(hwnd_);
            updateThemeVisuals();
            onComputeLayout();
            onPositionEdits();
            return 0;

        case WM_SIZE:
            relayoutAndRepaint();
            return 0;

        case WM_WINDOWPOSCHANGED: {
            const LRESULT res = DefWindowProcW(hwnd_, msg, wParam, lParam);
            if (vsyncReady_ && lParam) {
                const auto* wp = reinterpret_cast<const WINDOWPOS*>(lParam);
                if ((wp->flags & SWP_NOMOVE) == 0) vsyncPacer_.updateTargetMonitor(hwnd_);
            }
            return res;
        }

        case WM_APP_MODAL_VSYNC: {
            platform::win32::VsyncFramePacer::ScopedTickAck ack(vsyncPacer_);
            if (animRunning_) {
                tickAnimation();
            } else if (hoverPaintPending_) {
                hoverPaintPending_ = false;
                if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }

        case WM_DPICHANGED:
            ui::applyDpiChanged(hwnd_, wParam, lParam, dpiScale_, inDpiChange_,
                                [this]() { relayoutAndRepaint(); });
            return 0;

        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORSTATIC:
            return editHost_.handleCtlColor(reinterpret_cast<HDC>(wParam), reinterpret_cast<HWND>(lParam), dark_);

        case WM_COMMAND:
            if (HIWORD(wParam) == EN_CHANGE) onEditChanged(reinterpret_cast<HWND>(lParam));
            return 0;

        case WM_MOUSEWHEEL:
            onMouseWheel(GET_WHEEL_DELTA_WPARAM(wParam));
            return 0;

        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                if (!onEscapeKey()) close();
                return 0;
            }
            break;

        case WM_MOUSEMOVE: {
            if (!trackingMouseLeave_) {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd_, 0 };
                if (TrackMouseEvent(&tme)) trackingMouseLeave_ = true;
            }
            const int mxPx = GET_X_LPARAM(lParam);
            const int myPx = GET_Y_LPARAM(lParam);
            if (mxPx == lastMouseClientPx_.x && myPx == lastMouseClientPx_.y) return 0;
            lastMouseClientPx_ = { mxPx, myPx };
            float x = static_cast<float>(mxPx) / dpiScale_;
            float y = static_cast<float>(myPx) / dpiScale_;
            if (onOverlayMouseMove(x, y)) {
                if (hoveredTargetIdx_ != -1) {
                    hoveredTargetIdx_ = -1;
                    requestHoverRepaint();
                }
                return 0;
            }
            int next = -1;
            for (int i = static_cast<int>(targets_.size()) - 1; i >= 0; --i) {
                if (targets_[i].rect.contains(x, y)) { next = i; break; }
            }
            if (next != hoveredTargetIdx_) {
                hoveredTargetIdx_ = next;
                requestHoverRepaint();
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            trackingMouseLeave_ = false;
            lastMouseClientPx_ = { -99999, -99999 };
            if (hoveredTargetIdx_ != -1) {
                hoveredTargetIdx_ = -1;
                requestHoverRepaint();
            }
            return 0;

        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, hoveredTargetIdx_ >= 0 ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;

        case WM_LBUTTONUP: {
            float x = static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_;
            float y = static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_;
            if (onOverlayClick(x, y)) return 0;
            for (int i = static_cast<int>(targets_.size()) - 1; i >= 0; --i) {
                if (targets_[i].rect.contains(x, y)) {
                    ClickTarget copy = targets_[i];
                    onClickTarget(copy);
                    return 0;
                }
            }
            onClickEditFrame(x, y);
            return 0;
        }

        case WM_APP_MODAL_DIALOG_ASYNC:
            onAsyncWake();
            return 0;

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd_, &ps);
            paintToDC(dc);
            EndPaint(hwnd_, &ps);
            return 0;
        }

        case WM_PRINTCLIENT:
            paintToDC(reinterpret_cast<HDC>(wParam));
            return 0;

        case WM_CLOSE:
            close();
            return 0;

        case WM_DESTROY:
            stopAnimPacer();
            vsyncPacer_.shutdown();
            vsyncReady_ = false;
            hoverPaintPending_ = false;
            scrollTargetPtr_ = nullptr;
            if (ownerDisabled_ && owner_ && IsWindow(owner_)) {
                EnableWindow(owner_, TRUE);
                ownerDisabled_ = false;
            }
            onDestroyControls();
            editHost_.destroyEdits();
            hwnd_ = nullptr;
            surface_.release();
            appIcons_.reset();
            editHost_.resetResources();
            targets_.clear();
            targets_.shrink_to_fit();
            onDialogClosed();
            return 0;

        default:
            break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace hoverdict
