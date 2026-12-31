#include "ui/win/caption_window.h"

#include "audio/win/audio_meter_wake_win.h"
#include "common/log.h"
#include "platform/platform.h"
#include "ui/popup_layout.h"
#include "ui/win/tray_icon.h"

#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace hoverdict {

namespace {

constexpr wchar_t kCaptionClassName[] = L"HoverDict_LiveCaptionWnd";

CaptionWindow* gActiveTopmostCaptionWnd = nullptr;

} // namespace

CaptionWindow::CaptionWindow() = default;
CaptionWindow::~CaptionWindow() { destroy(); }

bool CaptionWindow::create(HINSTANCE hInst, Callbacks cbs) {
    hInst_ = hInst;
    cbs_ = std::move(cbs);
    return true;
}

bool CaptionWindow::ensureWindowCreated() {
    if (hwnd_) return true;
    if (!hInst_) hInst_ = GetModuleHandleW(nullptr);
    if (!initFactories()) {
        logErr("CaptionWindow: failed to initialize Direct2D/DirectWrite factories");
        return false;
    }
    if (!appIcons_.bigIcon && !appIcons_.smallIcon) appIcons_.load(hInst_);
    WNDCLASSEXW wc{ sizeof(wc), 0,
                    ui::windowThunk<CaptionWindow, &CaptionWindow::hwnd_, &CaptionWindow::handleMessage>,
                    0, 0, hInst_, nullptr, LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, kCaptionClassName, nullptr };
    applyAppIconToWndClass(wc, hInst_);
    RegisterClassExW(&wc);
    hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_APPWINDOW, kCaptionClassName, L"HoverDict Live Caption",
                            WS_POPUP | WS_MINIMIZEBOX | WS_SYSMENU | WS_CLIPSIBLINGS,
                            0, 0, 1, 1, nullptr, nullptr, hInst_, this);
    if (!hwnd_) return false;
    appIcons_.applyTo(hwnd_);
    updateWindowTitle();
    vsyncReady_ = vsyncPacer_.start(hwnd_, WM_APP_CAPTION_VSYNC);
    return true;
}

void CaptionWindow::destroy() {
    setWin32CaptionMeterWakeTarget(nullptr, 0, false);
    uninstallForegroundTopmostHook();
    stopAnimTimer();
    cancelCaretFadeTimer();
    cancelToolbarHoldTimer();
    if (hwnd_) KillTimer(hwnd_, kLockHoverTimerId);
    vsyncPacer_.shutdown();
    vsyncReady_ = false;
    resetTextAndRenderCaches();
    surf_.releaseTargetOnly();
    if (hwnd_) { DestroyWindow(hwnd_); hwnd_ = nullptr; }
    appIcons_.reset();
    visible_ = minimized_ = pausedByMinimize_ = false;
}

void CaptionWindow::updateWindowTitle() {
    if (!hwnd_) return;
    const std::wstring title = L"HoverDict \x2014 " + trW(uiLang_, StrId::MainLiveCaption);
    SetWindowTextW(hwnd_, title.c_str());
}

bool CaptionWindow::isTopmostApplied() const {
    return hwnd_ && ((GetWindowLongPtrW(hwnd_, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0);
}

void CaptionWindow::syncTopmostPolicy(bool raiseNormalToTop) {
    if (!hwnd_) return;
    if (!visible_ || minimized_) {
        uninstallForegroundTopmostHook();
        syncLockHoverMonitorTimer();
        return;
    }
    const bool fullscreenFg = platform::win32::isOpaqueFullscreenForegroundApp(GetForegroundWindow());
    const bool wantTopmost = shouldKeepTopmost() || fullscreenFg;
    syncNoActivateStyle(wantTopmost);
    installForegroundTopmostHook();
    constexpr UINT kSwpFlags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING;
    if (wantTopmost) {
        if (!isTopmostApplied()) SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, kSwpFlags);
        if (cbs_.onEnsureOverlaysAbove) cbs_.onEnsureOverlaysAbove(hwnd_);
    } else {
        if (isTopmostApplied()) SetWindowPos(hwnd_, HWND_NOTOPMOST, 0, 0, 0, 0, kSwpFlags);
        if (raiseNormalToTop) SetWindowPos(hwnd_, HWND_TOP, 0, 0, 0, 0, kSwpFlags);
    }
    syncLockHoverMonitorTimer();
}

bool CaptionWindow::initFactories() {
    if (!surf_.initMinimal(true)) return false;
    if (!textRenderParams_) {
        surf_.dwrite()->CreateCustomRenderingParams(
            1.8f, 0.45f, 0.0f, DWRITE_PIXEL_GEOMETRY_FLAT,
            DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC, &textRenderParams_);
    }
    rebuildCaptionTextFormats();
    return true;
}

void CaptionWindow::show(const AppConfig& cfg, const CaptionViewSnapshot& initialSnap) {
    if (!ensureWindowCreated()) return;

    dark_ = ui::resolveDarkTheme(cfg.theme);
    uiLang_ = resolveUiLanguage(cfg.uiLanguage);
    fontSizePt_ = ui::clampCaptionFontSizePt(cfg.captionFontSize);
    transStyle_ = ui::resolveCaptionTransStyle(cfg.captionTransFontColor, cfg.captionTransBgStyle);
    minimized_ = pausedByMinimize_ = false;
    layoutDirty_ = pendingResizeLayout_ = singleFramePending_ = false;
    cancelCaretFadeTimer();
    updateWindowTitle();
    rebuildCaptionTextFormats();

    HMONITOR hMon = (cfg.captionPosX > -99999 && cfg.captionPosY > -99999)
        ? MonitorFromPoint(POINT{ cfg.captionPosX + 80, cfg.captionPosY + 30 }, MONITOR_DEFAULTTONEAREST)
        : ui::monitorForCursor(true);
    RectI workR{}, monR{};
    queryMonitorBounds(hMon, workR, monR, dpiScale_);

    const RectI placed = ui::computeCaptionWindowPlacement(
        cfg.captionPosX, cfg.captionPosY, cfg.captionWidth, cfg.captionHeight, dpiScale_, workR, monR);
    winLeftPx_ = placed.left; winTopPx_ = placed.top; winWPx_ = placed.width(); winHPx_ = placed.height();

    state_.resetForShow(initialSnap, cfg.captionTransparent, platform::monotonicMs(), 2400ULL, cfg.captionAlwaysOnTop);
    lastResizeRenderCostMs_ = 0.0f;
    showTime_ = lastTick_ = std::chrono::steady_clock::now();

    rebuildChromeAndTextLayouts(/*viewportOnly=*/false, /*snapScrollImmediate=*/true);
    renderFrame();

    if (IsIconic(hwnd_)) {
        WINDOWPLACEMENT wp{ sizeof(wp) };
        if (GetWindowPlacement(hwnd_, &wp)) {
            wp.flags = 0; wp.showCmd = SW_SHOWNOACTIVATE;
            wp.rcNormalPosition = { winLeftPx_, winTopPx_, winLeftPx_ + winWPx_, winTopPx_ + winHPx_ };
            SetWindowPlacement(hwnd_, &wp);
        } else {
            ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        }
    }
    const bool fullscreenFg = platform::win32::isOpaqueFullscreenForegroundApp(GetForegroundWindow());
    const bool wantTopmost = shouldKeepTopmost() || fullscreenFg;
    syncNoActivateStyle(wantTopmost);
    if (!wantTopmost && isTopmostApplied()) {
        SetWindowPos(hwnd_, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
    }
    SetWindowPos(hwnd_, wantTopmost ? HWND_TOPMOST : HWND_TOP, winLeftPx_, winTopPx_, winWPx_, winHPx_,
                 (wantTopmost ? SWP_NOACTIVATE : 0u) | SWP_SHOWWINDOW);
    visible_ = true;
    syncLayeredClickThroughStyle(state_.locked && !state_.unlockPillHovered);
    if (vsyncReady_) vsyncPacer_.updateTargetMonitorAt({ winLeftPx_ + winWPx_ / 2, winTopPx_ + winHPx_ / 2 });

    syncTopmostPolicy(/*raiseNormalToTop=*/!wantTopmost);
    if (!wantTopmost) SetForegroundWindow(hwnd_);

    renderFrame();
    startAnimTimer();
    syncMeterWakeTimer();
}

void CaptionWindow::hide() {
    setWin32CaptionMeterWakeTarget(nullptr, 0, false);
    if (!hwnd_) {
        visible_ = minimized_ = pausedByMinimize_ = false;
        state_.resetForHide();
        return;
    }
    if (visible_ && activeDrag_ != DragKind::None && dragMoved_) emitGeometryChanged();
    visible_ = minimized_ = pausedByMinimize_ = false;
    state_.resetForHide();
    activeDrag_ = hoverResizeKind_ = DragKind::None;
    dragMoved_ = dragPosDirty_ = pendingResizeLayout_ = singleFramePending_ = trackingMouseLeave_ = false;
    hoveredControl_ = pressedControl_ = ui::CaptionControlHit::None;
    lastResizeRenderCostMs_ = 0.0f;

    uninstallForegroundTopmostHook();
    stopAnimTimer();
    cancelCaretFadeTimer();
    cancelToolbarHoldTimer();
    syncLayeredClickThroughStyle(false);
    syncNoActivateStyle(false);
    KillTimer(hwnd_, kLockHoverTimerId);
    if (GetCapture() == hwnd_) ReleaseCapture();
    ShowWindow(hwnd_, SW_HIDE);
    resetTextAndRenderCaches();
    surf_.releaseTargetOnly();
}

void CaptionWindow::minimize() {
    if (!visible_ || !hwnd_ || minimized_) return;
    ShowWindow(hwnd_, SW_MINIMIZE);
    syncMinimizedFromOsState();
}

void CaptionWindow::restore() {
    if (!visible_ || !hwnd_) return;
    const bool fullscreenFg = platform::win32::isOpaqueFullscreenForegroundApp(GetForegroundWindow());
    const bool noAct = shouldKeepTopmost() || fullscreenFg;
    if (IsIconic(hwnd_)) ShowWindow(hwnd_, noAct ? SW_SHOWNOACTIVATE : SW_RESTORE);
    syncMinimizedFromOsState();
    syncTopmostPolicy(/*raiseNormalToTop=*/!noAct);
    if (!noAct) SetForegroundWindow(hwnd_);
}

void CaptionWindow::syncMinimizedFromOsState() {
    if (!visible_ || !hwnd_) return;
    const bool nowIconic = (IsIconic(hwnd_) != FALSE);
    if (nowIconic != minimized_) handleMinimizedStateChanged(nowIconic);
}

void CaptionWindow::handleMinimizedStateChanged(bool nowMinimized) {
    if (minimized_ == nowMinimized) return;
    minimized_ = nowMinimized;

    if (nowMinimized) {
        activeDrag_ = hoverResizeKind_ = DragKind::None;
        dragMoved_ = dragPosDirty_ = pendingResizeLayout_ = singleFramePending_ = trackingMouseLeave_ = false;
        hoveredControl_ = pressedControl_ = ui::CaptionControlHit::None;
        lastResizeRenderCostMs_ = 0.0f;
        state_.mouseInside = false;
        state_.toolbarHoldUntilMs = 0;
        state_.toolbarReveal = 0.0f;
        state_.unlockZoneHovered = state_.unlockPillHovered = false;
        state_.unlockReveal = 0.0f;
        if (hwnd_ && GetCapture() == hwnd_) ReleaseCapture();

        uninstallForegroundTopmostHook();
        stopAnimTimer();
        cancelCaretFadeTimer();
        cancelToolbarHoldTimer();
        setWin32CaptionMeterWakeTarget(nullptr, 0, false);
        if (hwnd_) KillTimer(hwnd_, kLockHoverTimerId);
        lineBitmapCache_.clear();
        for (auto& slot : activeLineSurfs_) slot.reset();
        scratchMaskRt_.Reset(); scratchMaskBr_.Reset();
        scratchMaskParentRt_ = nullptr; scratchMaskWPx_ = scratchMaskHPx_ = 0; scratchMaskScale_ = 0.0f;
        glassSurface_.releaseBakedBitmaps();
        surf_.releaseBackBuffer();

        if (!state_.displayedSnapshot.paused) {
            pausedByMinimize_ = true;
            state_.displayedSnapshot.paused = state_.liveSnapshot.paused = true;
            state_.liveMeterSmoothed = 0.0f;
            if (cbs_.onTogglePause) cbs_.onTogglePause(true);
        } else {
            pausedByMinimize_ = false;
        }
        return;
    }

    if (pausedByMinimize_) {
        pausedByMinimize_ = false;
        state_.displayedSnapshot.paused = state_.liveSnapshot.paused = false;
        if (cbs_.onTogglePause) cbs_.onTogglePause(false);
    }

    if (!visible_ || !hwnd_) return;
    const bool fullscreenFg = platform::win32::isOpaqueFullscreenForegroundApp(GetForegroundWindow());
    const bool wantTopmost = shouldKeepTopmost() || fullscreenFg;
    syncNoActivateStyle(wantTopmost);
    if (!wantTopmost && isTopmostApplied()) {
        SetWindowPos(hwnd_, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
    }
    SetWindowPos(hwnd_, wantTopmost ? HWND_TOPMOST : HWND_TOP, winLeftPx_, winTopPx_, winWPx_, winHPx_,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    syncLayeredClickThroughStyle(state_.locked && !state_.unlockPillHovered);
    if (vsyncReady_) vsyncPacer_.updateTargetMonitorAt({ winLeftPx_ + winWPx_ / 2, winTopPx_ + winHPx_ / 2 });

    syncTopmostPolicy(/*raiseNormalToTop=*/!wantTopmost);

    layoutDirty_ = pendingResizeLayout_ = false;
    rebuildChromeAndTextLayouts(/*viewportOnly=*/false, /*snapScrollImmediate=*/state_.pinnedToLive);
    renderFrame();
    if (state_.textAnim.needsContinuousVSync(state_.isSessionLiveUnpaused(), isFocusDimEnabled()) || state_.isScrollMoving()) {
        startAnimTimer();
    } else {
        armCaretFadeTimerIfNeeded();
    }
    syncMeterWakeTimer();
}

void CaptionWindow::applySnapshot(const CaptionViewSnapshot& snap) {
    if (!minimized_ || !snap.paused) pausedByMinimize_ = false;
    bool immediateVisual = false;
    if (!state_.receiveSnapshot(snap, &immediateVisual)) return;
    capturePendingTransferOrigins();
    if (!visible_ || minimized_) {
        if (immediateVisual) layoutDirty_ = true;
        return;
    }

    cancelCaretFadeTimer();
    if (immediateVisual) layoutDirty_ = true;
    const bool liveUnpaused = state_.isSessionLiveUnpaused();
    if (state_.textAnim.needsContinuousVSync(liveUnpaused, isFocusDimEnabled()) ||
        state_.isScrollMoving() || layoutDirty_) {
        startAnimTimer();
        if (layoutDirty_ && !animTimerRunning_) requestVsyncRepaint();
    } else {
        armCaretFadeTimerIfNeeded();
    }
    syncMeterWakeTimer();
}

void CaptionWindow::setHoverLookupFreeze(bool frozen) {
    bool thawed = false;
    if (!state_.setHoverFreeze(frozen, thawed)) return;
    if (thawed) capturePendingTransferOrigins();
    if (frozen) {
        cancelCaretFadeTimer();
        if (visible_ && !minimized_) requestVsyncRepaint();
        return;
    }
    if (visible_ && !minimized_) {
        cancelCaretFadeTimer();
        if (thawed) layoutDirty_ = true;
        if (state_.textAnim.needsContinuousVSync(state_.isSessionLiveUnpaused(), isFocusDimEnabled()) ||
            state_.isScrollMoving() || layoutDirty_) {
            startAnimTimer();
        } else {
            requestVsyncRepaint();
            armCaretFadeTimerIfNeeded();
        }
    } else if (visible_ && thawed) {
        layoutDirty_ = true;
    }
}

void CaptionWindow::setTransparentMode(bool transparent) {
    if (!transparent && state_.locked) setClickThroughLocked(false);
    if (!state_.setTransparent(transparent)) return;
    syncTopmostPolicy();
    syncMeterWakeTimer();
    if (visible_ && !minimized_) {
        rebuildChromeAndTextLayouts(/*viewportOnly=*/false, /*snapScrollImmediate=*/state_.pinnedToLive);
        startAnimTimer();
        requestVsyncRepaint();
    } else if (visible_) layoutDirty_ = true;
}

void CaptionWindow::setClickThroughLocked(bool locked) {
    if (locked && !state_.transparentMode) locked = false;
    if (state_.locked == locked) return;
    state_.locked = locked;
    state_.unlockZoneHovered = state_.unlockPillHovered = false;
    state_.unlockReveal = 0.0f;
    hoveredControl_ = pressedControl_ = ui::CaptionControlHit::None;
    hoverResizeKind_ = DragKind::None;
    if (hwnd_) {
        syncLockHoverMonitorTimer();
        syncLayeredClickThroughStyle(state_.locked && visible_);
    }
    syncTopmostPolicy();
    syncMeterWakeTimer();
    if (visible_ && !minimized_) {
        rebuildChromeAndTextLayouts();
        startAnimTimer();
        requestVsyncRepaint();
    } else if (visible_) layoutDirty_ = true;
}

void CaptionWindow::syncLayeredClickThroughStyle(bool passThrough) {
    if (!hwnd_ || exTransparentApplied_ == passThrough) return;
    exTransparentApplied_ = passThrough;
    LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    if (passThrough) ex |= WS_EX_TRANSPARENT;
    else             ex &= ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT);
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex);
}

void CaptionWindow::syncNoActivateStyle(bool noActivate) {
    if (!hwnd_ || exNoActivateApplied_ == noActivate) return;
    exNoActivateApplied_ = noActivate;
    LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    if (noActivate) ex |= WS_EX_NOACTIVATE;
    else            ex &= ~static_cast<LONG_PTR>(WS_EX_NOACTIVATE);
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex);
}

void CaptionWindow::syncLockHoverMonitorTimer() {
    if (!hwnd_) return;
    const bool need = visible_ && !minimized_ && state_.transparentMode && state_.locked;
    if (need) SetTimer(hwnd_, kLockHoverTimerId, 75, nullptr);
    else      KillTimer(hwnd_, kLockHoverTimerId);
}

void CaptionWindow::tickLockUnlockHover() {
    if (!visible_ || minimized_ || !state_.transparentMode || !state_.locked || !hwnd_) return;
    const bool cursorVisible = platform::win32::isHardwareCursorVisible();
    if (!cursorVisible) {
        bool changed = (state_.unlockPillHovered || state_.unlockZoneHovered);
        state_.unlockPillHovered = state_.unlockZoneHovered = false;
        hoveredControl_ = ui::CaptionControlHit::None;
        syncLayeredClickThroughStyle(true);
        if (changed) { startAnimTimer(); requestVsyncRepaint(); }
        return;
    }

    POINT pt{};
    if (!GetCursorPos(&pt)) return;
    const float sc = std::max(1.0f, dpiScale_);
    const float xDip = static_cast<float>(pt.x - winLeftPx_) / sc, yDip = static_cast<float>(pt.y - winTopPx_) / sc;
    const bool overZone = chrome_.unlockRevealZoneDip.contains(xDip, yDip);
    const bool overPill = chrome_.unlockPillDip.contains(xDip, yDip);
    bool changed = false;
    if (overPill != state_.unlockPillHovered) {
        state_.unlockPillHovered = overPill;
        syncLayeredClickThroughStyle(!overPill);
        hoveredControl_ = overPill ? ui::CaptionControlHit::LockToggle : ui::CaptionControlHit::None;
        changed = true;
    }
    if (overZone != state_.unlockZoneHovered) { state_.unlockZoneHovered = overZone; changed = true; }
    if (changed) { startAnimTimer(); requestVsyncRepaint(); }
}

void CALLBACK CaptionWindow::winEventHookProc(HWINEVENTHOOK, DWORD event, HWND hwnd,
                                              LONG idObject, LONG, DWORD, DWORD) {
    if (event != EVENT_SYSTEM_FOREGROUND) return;
    if (idObject != OBJID_WINDOW || !gActiveTopmostCaptionWnd || !gActiveTopmostCaptionWnd->isVisible()) return;
    if (hwnd == gActiveTopmostCaptionWnd->hwnd()) return;
    gActiveTopmostCaptionWnd->reassertTopmostZOrder();
}

void CaptionWindow::installForegroundTopmostHook() {
    gActiveTopmostCaptionWnd = this;
    if (!fgEventHook_) {
        fgEventHook_ = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                                       &CaptionWindow::winEventHookProc, 0, 0,
                                       WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    }
}

void CaptionWindow::uninstallForegroundTopmostHook() {
    if (fgEventHook_) { UnhookWinEvent(fgEventHook_); fgEventHook_ = nullptr; }
    if (gActiveTopmostCaptionWnd == this) gActiveTopmostCaptionWnd = nullptr;
}

void CaptionWindow::reassertTopmostInternal(bool forceOverlaySync) {
    if (!visible_ || minimized_ || !hwnd_ || activeDrag_ != DragKind::None) return;
    if (platform::win32::isSystemScreenshotForeground()) return;

    HWND fg = GetForegroundWindow();
    const bool fullscreenFg = platform::win32::isOpaqueFullscreenForegroundApp(fg);
    const bool wantTopmost = shouldKeepTopmost() || fullscreenFg;
    syncNoActivateStyle(wantTopmost);
    syncLockHoverMonitorTimer();
    if (state_.transparentMode && state_.locked) tickLockUnlockHover();

    constexpr UINT kSwpFlags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING;
    if (!wantTopmost) {
        if (isTopmostApplied()) SetWindowPos(hwnd_, HWND_NOTOPMOST, 0, 0, 0, 0, kSwpFlags);
        return;
    }
    if (isTopmostApplied() && !forceOverlaySync && !platform::win32::isFullscreenTopmostAppAbove(hwnd_, fg)) return;

    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, kSwpFlags);
    if (cbs_.onEnsureOverlaysAbove) cbs_.onEnsureOverlaysAbove(hwnd_);
}

void CaptionWindow::reassertTopmostZOrder() { reassertTopmostInternal(/*forceOverlaySync=*/false); }

CaptionWindow::DragKind CaptionWindow::hitTestResizeGripDip(float xDip, float yDip) const {
    const float sc = std::max(1.0f, dpiScale_);
    return ui::hitTestCaptionResizeGripDip(xDip, yDip, static_cast<float>(winWPx_) / sc, static_cast<float>(winHPx_) / sc, state_.locked);
}

LPCWSTR CaptionWindow::cursorForDragKind(DragKind kind) const {
    switch (kind) {
        case DragKind::ResizeL: case DragKind::ResizeR:   return IDC_SIZEWE;
        case DragKind::ResizeT: case DragKind::ResizeB:   return IDC_SIZENS;
        case DragKind::ResizeTL: case DragKind::ResizeBR: return IDC_SIZENWSE;
        case DragKind::ResizeTR: case DragKind::ResizeBL: return IDC_SIZENESW;
        default: return nullptr;
    }
}

void CaptionWindow::updateHoverStateAtClient(int clientX, int clientY, bool schedulePaint) {
    const float sc = std::max(1.0f, dpiScale_);
    const float xDip = static_cast<float>(clientX) / sc;
    const float yDip = static_cast<float>(clientY) / sc;
    const bool toolbarVis = state_.locked || !state_.transparentMode || state_.mouseInside || state_.toolbarReveal > 0.12f;
    const auto newCtrl = ui::hitTestCaptionControls(chrome_, xDip, yDip, state_.locked, toolbarVis);
    const DragKind newResize = (newCtrl == ui::CaptionControlHit::None) ? hitTestResizeGripDip(xDip, yDip) : DragKind::None;
    if (newCtrl != hoveredControl_ || newResize != hoverResizeKind_) {
        hoveredControl_ = newCtrl;
        hoverResizeKind_ = newResize;
        if (schedulePaint) requestVsyncRepaint();
    }
}

void CaptionWindow::handleControlClick(ui::CaptionControlHit ctrl) {
    auto repaintImmediate = [&]() {
        layoutDirty_ = false;
        rebuildChromeAndTextLayouts(/*viewportOnly=*/false, /*snapScrollImmediate=*/state_.pinnedToLive);
        renderFrame();
    };
    auto applyMode = [&](CaptionDisplayMode mode) {
        state_.displayedSnapshot.displayMode = state_.liveSnapshot.displayMode = mode;
        state_.textAnim.syncFromSegments(state_.displayedSnapshot.segments, /*snapImmediate=*/true, mode);
        repaintImmediate();
        if (cbs_.onChangeDisplayMode) cbs_.onChangeDisplayMode(mode);
    };

    switch (ctrl) {
        case ui::CaptionControlHit::MinimizeButton: minimize(); break;
        case ui::CaptionControlHit::CloseButton:
            if (cbs_.onCloseRequested) cbs_.onCloseRequested();
            else hide();
            break;
        case ui::CaptionControlHit::TransparentToggle: {
            state_.toolbarHoldUntilMs = 0;
            const bool nextTrans = !state_.transparentMode;
            setTransparentMode(nextTrans);
            if (cbs_.onToggleTransparent) cbs_.onToggleTransparent(nextTrans);
            break;
        }
        case ui::CaptionControlHit::AlwaysOnTopToggle: {
            state_.toolbarHoldUntilMs = 0;
            const bool nextTop = !state_.alwaysOnTop;
            setAlwaysOnTop(nextTop);
            if (cbs_.onToggleAlwaysOnTop) cbs_.onToggleAlwaysOnTop(nextTop);
            break;
        }
        case ui::CaptionControlHit::LockToggle:
            state_.toolbarHoldUntilMs = 0;
            setClickThroughLocked(!state_.locked);
            break;
        case ui::CaptionControlHit::LivePauseToggle: {
            pausedByMinimize_ = false;
            const bool nextPaused = !state_.displayedSnapshot.paused;
            state_.displayedSnapshot.paused = state_.liveSnapshot.paused = nextPaused;
            if (nextPaused) state_.liveMeterSmoothed = 0.0f;
            cancelCaretFadeTimer();
            syncMeterWakeTimer();
            repaintImmediate();
            if (state_.textAnim.needsContinuousVSync(state_.isSessionLiveUnpaused(), isFocusDimEnabled())) startAnimTimer();
            else armCaretFadeTimerIfNeeded();
            if (cbs_.onTogglePause) cbs_.onTogglePause(nextPaused);
            break;
        }
        case ui::CaptionControlHit::ClearTranscript:
            clearDisplayedTranscriptState();
            repaintImmediate();
            if (cbs_.onClearTranscript) cbs_.onClearTranscript();
            break;
        case ui::CaptionControlHit::ErrorRetry:
        case ui::CaptionControlHit::ErrorDismiss: {
            const bool isRetry = (ctrl == ui::CaptionControlHit::ErrorRetry);
            auto clearSnapErr = [](CaptionViewSnapshot& s) {
                s.errorMessage.clear(); s.errorKind = CaptionErrorKind::None; s.isErrorStatus = false;
            };
            clearSnapErr(state_.displayedSnapshot);
            clearSnapErr(state_.liveSnapshot);
            repaintImmediate();
            if (isRetry && cbs_.onRetryError) cbs_.onRetryError();
            else if (!isRetry && cbs_.onDismissError) cbs_.onDismissError();
            break;
        }
        case ui::CaptionControlHit::ErrorSwitchModel:
            if (cbs_.onOpenAiSettings) cbs_.onOpenAiSettings();
            break;
        case ui::CaptionControlHit::SourceSystemToggle:
        case ui::CaptionControlHit::SourceMicToggle: {
            const auto nextSrc = ui::toggleCaptionAudioSource(
                state_.displayedSnapshot.source, ctrl == ui::CaptionControlHit::SourceMicToggle);
            state_.displayedSnapshot.source = state_.liveSnapshot.source = nextSrc;
            repaintImmediate();
            if (cbs_.onChangeSource) cbs_.onChangeSource(nextSrc);
            break;
        }
        case ui::CaptionControlHit::ModeOrig:      applyMode(CaptionDisplayMode::OriginalOnly); break;
        case ui::CaptionControlHit::ModeTrans:     applyMode(CaptionDisplayMode::TranslationOnly); break;
        case ui::CaptionControlHit::ModeBilingual: applyMode(CaptionDisplayMode::Bilingual); break;
        case ui::CaptionControlHit::JumpLivePill:
            state_.pinnedToLive = true;
            state_.targetScrollY = state_.maxScrollY;
            rebuildChromeAndTextLayouts();
            startAnimTimer();
            requestVsyncRepaint();
            break;
        case ui::CaptionControlHit::None:
        default: break;
    }
}

void CaptionWindow::handleWheel(int wheelDelta, bool ctrlDown) {
    if (wheelDelta == 0 || state_.locked) return;
    if (ctrlDown) {
        const int nextPt = ui::clampCaptionFontSizePt(fontSizePt_ + ((wheelDelta > 0) ? 1 : -1));
        if (nextPt != fontSizePt_) {
            fontSizePt_ = nextPt;
            rebuildCaptionTextFormats();
            rebuildChromeAndTextLayouts(/*viewportOnly=*/false, /*snapScrollImmediate=*/state_.pinnedToLive);
            renderFrame();
            if (cbs_.onChangeFontSize) cbs_.onChangeFontSize(fontSizePt_);
        }
        return;
    }
    if (state_.scrollRangeDip() <= 1.0f) return;
    const float stepDip = platform::win32::querySystemWheelScrollDip(
        wheelDelta, static_cast<float>(fontSizePt_) * 1.45f, chrome_.feedViewportDip.height());
    if (state_.applyWheelDeltaDip(stepDip)) rebuildChromeAndTextLayouts();
    startAnimTimer();
}

void CaptionWindow::startAnimTimer() {
    if (!visible_ || minimized_ || !hwnd_ || animTimerRunning_) return;
    animTimerRunning_ = true;
    syncMeterWakeTimer();
    lastTick_ = std::chrono::steady_clock::now();
    if (vsyncReady_) {
        vsyncPacer_.setActive(true);
    } else {
        const POINT center{ winLeftPx_ + winWPx_ / 2, winTopPx_ + winHPx_ / 2 };
        const uint32_t hz = std::max<uint32_t>(30u, platform::win32::queryMonitorRefreshHzAtPoint(center));
        const UINT fallbackMs = std::max<UINT>(1u, static_cast<UINT>(1000u / hz));
        SetTimer(hwnd_, kAnimTimerId, fallbackMs, nullptr);
    }
}

void CaptionWindow::stopAnimTimer() {
    if (!animTimerRunning_) return;
    animTimerRunning_ = false;
    if (vsyncReady_) vsyncPacer_.setActive(false);
    if (hwnd_) KillTimer(hwnd_, kAnimTimerId);
    syncMeterWakeTimer();
}

void CaptionWindow::syncMeterWakeTarget() {
    armToolbarHoldTimerIfNeeded();
    const bool canShowMeter = (hwnd_ != nullptr) && visible_ && !minimized_ &&
                              state_.displayedSnapshot.active && !state_.displayedSnapshot.paused &&
                              state_.isMeterVisible();
    if (!canShowMeter) {
        setWin32CaptionMeterWakeTarget(nullptr, 0, false);
        return;
    }
    setWin32CaptionMeterWakeTarget(hwnd_, WM_APP_CAPTION_METER_WAKE, /*sleepingOnMeter=*/!animTimerRunning_);
    if (!animTimerRunning_ && cbs_.queryLiveMeter && cbs_.queryLiveMeter() > 0.005f) {
        setWin32CaptionMeterSleeping(false);
        startAnimTimer();
    }
}

void CaptionWindow::armToolbarHoldTimerIfNeeded() {
    if (!visible_ || minimized_ || !hwnd_ || state_.toolbarHoldUntilMs == 0 || animTimerRunning_) {
        cancelToolbarHoldTimer();
        return;
    }
    const uint64_t nowMs = platform::monotonicMs();
    if (nowMs >= state_.toolbarHoldUntilMs) {
        cancelToolbarHoldTimer();
        state_.toolbarHoldUntilMs = 0;
        if (!state_.mouseInside) startAnimTimer();
        return;
    }
    const UINT waitMs = static_cast<UINT>(
        std::clamp<uint64_t>(state_.toolbarHoldUntilMs - nowMs, 50ULL, 10000ULL));
    SetTimer(hwnd_, kToolbarHoldTimerId, waitMs, nullptr);
    toolbarHoldTimerArmed_ = true;
}

void CaptionWindow::cancelToolbarHoldTimer() {
    if (toolbarHoldTimerArmed_ && hwnd_) KillTimer(hwnd_, kToolbarHoldTimerId);
    toolbarHoldTimerArmed_ = false;
}

void CaptionWindow::requestVsyncRepaint() {
    if (!visible_ || minimized_ || !hwnd_) return;
    singleFramePending_ = true;
    if (vsyncReady_) vsyncPacer_.requestSingleFrame();
    else renderFrame();
}

void CaptionWindow::armCaretFadeTimerIfNeeded() {
    if (!visible_ || minimized_ || !hwnd_ || caretFadeTimerArmed_) return;
    if (state_.textAnim.hasPendingCursorHold(state_.isSessionLiveUnpaused())) {
        SetTimer(hwnd_, kCaretFadeTimerId, 1600, nullptr);
        caretFadeTimerArmed_ = true;
    }
}

void CaptionWindow::cancelCaretFadeTimer() {
    if (caretFadeTimerArmed_ && hwnd_) KillTimer(hwnd_, kCaretFadeTimerId);
    caretFadeTimerArmed_ = false;
}

bool CaptionWindow::computeActiveDragRect(POINT ptScreen, RectI& outRect) const {
    if (activeDrag_ == DragKind::None) return false;
    outRect = ui::computeCaptionDraggedRect(
        activeDrag_, dragStartWinRect_, ptScreen.x - dragStartScreenPt_.x, ptScreen.y - dragStartScreenPt_.y, dpiScale_);
    return true;
}

bool CaptionWindow::applyActiveDragAtCursor(bool& outSizeChanged, bool& outPosChanged) {
    outSizeChanged = outPosChanged = false;
    if (activeDrag_ == DragKind::None) return false;
    POINT ptScreen = dragLastScreenPt_;
    if (dragUseHardwareCursor_) {
        if (!GetCursorPos(&ptScreen)) return false;
        dragLastScreenPt_ = ptScreen;
    }
    if (std::abs(ptScreen.x - dragStartScreenPt_.x) >= 2 || std::abs(ptScreen.y - dragStartScreenPt_.y) >= 2) dragMoved_ = true;
    RectI r{};
    if (!computeActiveDragRect(ptScreen, r)) return false;
    outSizeChanged = (r.width() != winWPx_ || r.height() != winHPx_);
    outPosChanged  = (r.left != winLeftPx_ || r.top != winTopPx_);
    if (!outSizeChanged && !outPosChanged) return false;
    winLeftPx_ = r.left; winTopPx_ = r.top; winWPx_ = r.width(); winHPx_ = r.height();
    return true;
}

void CaptionWindow::emitGeometryChanged() {
    if (!cbs_.onGeometryChanged) return;
    const float sc = std::max(1.0f, dpiScale_);
    cbs_.onGeometryChanged(winLeftPx_, winTopPx_,
                           static_cast<int>(std::lround(static_cast<float>(winWPx_) / sc)),
                           static_cast<int>(std::lround(static_cast<float>(winHPx_) / sc)));
}

void CaptionWindow::tickAnimation() {
    if (!visible_ || minimized_) { stopAnimTimer(); return; }
    const auto now = std::chrono::steady_clock::now();
    const float dt = std::clamp(std::chrono::duration<float>(now - lastTick_).count(), 0.0005f, 0.05f);
    lastTick_ = now;

    bool keepRunning = false;
    bool visualDirty = singleFramePending_;
    const bool draggingMove = (activeDrag_ == DragKind::MoveWindow);
    const bool draggingResize = isActivelyResizing();

    if (draggingMove || draggingResize) {
        keepRunning = true;
        bool sizeChanged = false, posChanged = false;
        applyActiveDragAtCursor(sizeChanged, posChanged);
        dragPosDirty_ = false;
        if (draggingMove && posChanged && !sizeChanged) {
            SetWindowPos(hwnd_, nullptr, winLeftPx_, winTopPx_, 0, 0,
                         SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSENDCHANGING | SWP_NOREDRAW);
        } else if (draggingResize && (sizeChanged || posChanged)) {
            pendingResizeLayout_ = visualDirty = true;
        }
    }

    if (state_.fadeAlpha < 1.0f) {
        state_.fadeAlpha = std::min(1.0f, easeOutCubic(std::chrono::duration<float, std::milli>(now - showTime_).count() / 95.0f));
        visualDirty = true;
        if (state_.fadeAlpha < 1.0f) keepRunning = true;
    }

    const uint64_t nowMs = platform::monotonicMs();
    if (state_.toolbarHoldUntilMs != 0 && nowMs >= state_.toolbarHoldUntilMs) {
        state_.toolbarHoldUntilMs = 0;
    }
    const bool sampleMeter = !draggingResize;
    const float rawMeter = (sampleMeter && state_.displayedSnapshot.active)
        ? (cbs_.queryLiveMeter ? cbs_.queryLiveMeter() : state_.displayedSnapshot.meterLevel)
        : 0.0f;
    bool chromeMoving = false;
    if (state_.stepChromeAndMeter(dt, nowMs, sampleMeter, rawMeter, chromeMoving, visualDirty)) keepRunning = true;
    if (sampleMeter && cbs_.queryLiveMeter && state_.isMeterVisible() && state_.isSessionLiveUnpaused() &&
        (rawMeter > 0.005f || state_.liveMeterSmoothed > 0.004f)) {
        keepRunning = true;
    }

    const bool liveUnpaused = state_.isSessionLiveUnpaused();
    const bool focusDim = !state_.transparentMode && !chrome_.tallFeedMode;
    if (!state_.hoverFrozen) {
        if (state_.textAnim.tick(dt, liveUnpaused, &visualDirty, focusDim)) layoutDirty_ = visualDirty = true;
    }

    if (layoutDirty_ || pendingResizeLayout_) {
        const bool wasResize = pendingResizeLayout_;
        layoutDirty_ = pendingResizeLayout_ = false;
        rebuildChromeAndTextLayouts(/*viewportOnly=*/draggingResize, /*snapScrollImmediate=*/wasResize);
        visualDirty = true;
    }

    if (!state_.hoverFrozen) {
        if (state_.stepScroll(dt)) visualDirty = true;
        if (state_.isScrollMoving() || state_.textAnim.needsContinuousVSync(liveUnpaused, focusDim)) {
            keepRunning = true;
        }
    }

    if (visualDirty) renderFrame();
    if (keepRunning) {
        cancelCaretFadeTimer();
    } else {
        stopAnimTimer();
        armCaretFadeTimerIfNeeded();
    }
}

void CaptionWindow::finishAnimationsNow() {
    pendingResizeLayout_ = layoutDirty_ = singleFramePending_ = false;
    cancelCaretFadeTimer();
    state_.snapAllAnimations();
    stopAnimTimer();
    if (visible_ && !minimized_) {
        rebuildChromeAndTextLayouts(/*viewportOnly=*/false, /*snapScrollImmediate=*/true);
        renderFrame();
    }
}

LRESULT CaptionWindow::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return (state_.locked || shouldKeepTopmost() || exNoActivateApplied_ ||
                    platform::win32::isOpaqueFullscreenForegroundApp(GetForegroundWindow()))
                ? MA_NOACTIVATE
                : MA_ACTIVATE;
        case WM_NCHITTEST:     return HTCLIENT;

        case WM_CLOSE: if (cbs_.onCloseRequested) cbs_.onCloseRequested(); else hide(); return 0;
        case WM_SIZE:  syncMinimizedFromOsState(); break;
        case WM_DPICHANGED: applyDisplayOrDpiChange(HIWORD(wParam), reinterpret_cast<const RECT*>(lParam)); return 0;
        case WM_DISPLAYCHANGE: applyDisplayOrDpiChange(0, nullptr); break;

        case WM_WINDOWPOSCHANGED: {
            const LRESULT res = DefWindowProcW(hwnd_, msg, wParam, lParam);
            syncMinimizedFromOsState();
            if (visible_ && !minimized_ && lParam) {
                const auto* wp = reinterpret_cast<const WINDOWPOS*>(lParam);
                if ((wp->flags & SWP_NOMOVE) == 0) {
                    if (activeDrag_ == DragKind::None && wp->x > -20000 && wp->y > -20000) { winLeftPx_ = wp->x; winTopPx_ = wp->y; }
                    if (vsyncReady_) vsyncPacer_.updateTargetMonitor(hwnd_);
                }
            }
            return res;
        }
        case WM_APP_CAPTION_METER_WAKE:
            if (visible_ && !minimized_ && state_.isMeterVisible() && !animTimerRunning_) startAnimTimer();
            else syncMeterWakeTarget();
            return 0;
        case WM_APP_CAPTION_VSYNC: {
            platform::win32::VsyncFramePacer::ScopedTickAck ack(vsyncPacer_);
            if (visible_ && !minimized_) {
                if (animTimerRunning_) tickAnimation();
                else if (singleFramePending_) renderFrame();
            }
            return 0;
        }

        case WM_TIMER:
            if (wParam == kAnimTimerId)       { tickAnimation(); return 0; }
            if (wParam == kLockHoverTimerId)  { tickLockUnlockHover(); return 0; }
            if (wParam == kToolbarHoldTimerId) {
                cancelToolbarHoldTimer();
                const uint64_t nowMs = platform::monotonicMs();
                if (state_.toolbarHoldUntilMs != 0 && nowMs >= state_.toolbarHoldUntilMs) {
                    state_.toolbarHoldUntilMs = 0;
                    if (visible_ && !minimized_ && !state_.mouseInside) startAnimTimer();
                } else {
                    armToolbarHoldTimerIfNeeded();
                }
                return 0;
            }
            if (wParam == kCaretFadeTimerId) {
                cancelCaretFadeTimer();
                state_.textAnim.expireCursorHolds();
                if (visible_ && state_.textAnim.needsContinuousVSync(state_.isSessionLiveUnpaused(), isFocusDimEnabled())) {
                    startAnimTimer();
                }
                return 0;
            }
            break;

        case WM_PRINT:
        case WM_PRINTCLIENT:
            if (HDC targetDc = reinterpret_cast<HDC>(wParam)) {
                if (!surf_.backBuffer().valid()) {
                    rebuildChromeAndTextLayouts(/*viewportOnly=*/false, /*snapScrollImmediate=*/true);
                    renderFrame();
                }
                const auto& dib = surf_.backBuffer();
                if (dib.valid()) {
                    BitBlt(targetDc, 0, 0, dib.width(), dib.height(), dib.dc(), 0, 0, SRCCOPY);
                    return 0;
                }
            }
            break;

        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                const DragKind k = (activeDrag_ != DragKind::None) ? activeDrag_ : hoverResizeKind_;
                if (LPCWSTR cur = cursorForDragKind(k)) SetCursor(LoadCursorW(nullptr, cur));
                else if (hoveredControl_ != ui::CaptionControlHit::None) SetCursor(LoadCursorW(nullptr, IDC_HAND));
                else if (activeDrag_ == DragKind::MoveWindow) SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                else SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                return TRUE;
            }
            break;

        case WM_MOUSEMOVE: {
            if (!trackingMouseLeave_) {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd_, 0 };
                if (TrackMouseEvent(&tme)) trackingMouseLeave_ = true;
            }
            if (!state_.mouseInside) { state_.mouseInside = true; startAnimTimer(); }
            if (activeDrag_ != DragKind::None) {
                dragLastScreenPt_ = { winLeftPx_ + GET_X_LPARAM(lParam), winTopPx_ + GET_Y_LPARAM(lParam) };
                dragPosDirty_ = true;
                if (!vsyncReady_ || !animTimerRunning_) {
                    bool sizeChanged = false, posChanged = false;
                    if (applyActiveDragAtCursor(sizeChanged, posChanged)) {
                        if (!sizeChanged) {
                            SetWindowPos(hwnd_, nullptr, winLeftPx_, winTopPx_, 0, 0,
                                         SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSENDCHANGING | SWP_NOREDRAW);
                        } else {
                            pendingResizeLayout_ = true;
                            renderFrame();
                        }
                    }
                }
                return 0;
            }
            updateHoverStateAtClient(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), true);
            return 0;
        }

        case WM_MOUSELEAVE:
            trackingMouseLeave_ = state_.mouseInside = false;
            state_.toolbarHoldUntilMs = 0;
            pressedControl_ = hoveredControl_ = ui::CaptionControlHit::None;
            hoverResizeKind_ = DragKind::None;
            startAnimTimer();
            requestVsyncRepaint();
            return 0;

        case WM_CAPTURECHANGED: {
            const bool wasResizing = isActivelyResizing(), moved = dragMoved_;
            activeDrag_ = DragKind::None;
            dragMoved_ = dragPosDirty_ = false;
            if (wasResizing) {
                pendingResizeLayout_ = false;
                lastResizeRenderCostMs_ = 0.0f;
                rebuildChromeAndTextLayouts(/*viewportOnly=*/false, /*snapScrollImmediate=*/true);
                renderFrame();
            }
            if (visible_ && moved) emitGeometryChanged();
            return 0;
        }

        case WM_MOUSEWHEEL:
            handleWheel(GET_WHEEL_DELTA_WPARAM(wParam), (GET_KEYSTATE_WPARAM(wParam) & MK_CONTROL) != 0);
            return 0;

        case WM_LBUTTONDOWN: {
            if (!state_.mouseInside) { state_.mouseInside = true; startAnimTimer(); }
            const int cx = GET_X_LPARAM(lParam), cy = GET_Y_LPARAM(lParam);
            updateHoverStateAtClient(cx, cy, false);
            if (hoveredControl_ != ui::CaptionControlHit::None) {
                pressedControl_ = hoveredControl_;
                requestVsyncRepaint();
                return 0;
            }
            if (!state_.locked) {
                activeDrag_ = (hoverResizeKind_ != DragKind::None) ? hoverResizeKind_ : DragKind::MoveWindow;
                const int primaryBtn = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
                dragUseHardwareCursor_ = ((GetAsyncKeyState(primaryBtn) & 0x8000) != 0);
                dragStartScreenPt_ = { winLeftPx_ + cx, winTopPx_ + cy };
                if (dragUseHardwareCursor_) GetCursorPos(&dragStartScreenPt_);
                dragLastScreenPt_ = dragStartScreenPt_;
                dragStartWinRect_ = windowScreenRect();
                dragMoved_ = dragPosDirty_ = false;
                if (dragUseHardwareCursor_) SetCapture(hwnd_);
                startAnimTimer();
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            const auto fire = pressedControl_;
            const auto finishedDrag = activeDrag_;
            if (finishedDrag != DragKind::None) {
                bool sizeChanged = false, posChanged = false;
                if (applyActiveDragAtCursor(sizeChanged, posChanged)) {
                    if (!sizeChanged) {
                        SetWindowPos(hwnd_, nullptr, winLeftPx_, winTopPx_, 0, 0,
                                     SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSENDCHANGING | SWP_NOREDRAW);
                    } else {
                        pendingResizeLayout_ = true;
                    }
                }
            }
            const bool changed = dragMoved_;
            pressedControl_ = ui::CaptionControlHit::None;
            activeDrag_ = DragKind::None;
            dragMoved_ = dragPosDirty_ = false;
            lastResizeRenderCostMs_ = 0.0f;
            if (GetCapture() == hwnd_) ReleaseCapture();

            const int cx = GET_X_LPARAM(lParam), cy = GET_Y_LPARAM(lParam);
            if (!state_.locked) {
                state_.mouseInside = true;
                if (!trackingMouseLeave_) {
                    TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd_, 0 };
                    if (TrackMouseEvent(&tme)) trackingMouseLeave_ = true;
                }
            }
            updateHoverStateAtClient(cx, cy, false);

            if ((fire != ui::CaptionControlHit::None && hoveredControl_ == fire) ||
                (fire == ui::CaptionControlHit::None && finishedDrag == DragKind::None &&
                 hoveredControl_ != ui::CaptionControlHit::None)) {
                handleControlClick(hoveredControl_);
                return 0;
            }

            if (finishedDrag != DragKind::None) {
                bool paintedSync = false;
                if (finishedDrag != DragKind::MoveWindow || pendingResizeLayout_) {
                    pendingResizeLayout_ = layoutDirty_ = false;
                    rebuildChromeAndTextLayouts(/*viewportOnly=*/false, /*snapScrollImmediate=*/true);
                    renderFrame();
                    paintedSync = true;
                }
                if (vsyncReady_) vsyncPacer_.updateTargetMonitorAt({ winLeftPx_ + winWPx_ / 2, winTopPx_ + winHPx_ / 2 });
                if (changed) emitGeometryChanged();
                if (!paintedSync) requestVsyncRepaint();
                return 0;
            }
            requestVsyncRepaint();
            return 0;
        }

        default: break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace hoverdict
