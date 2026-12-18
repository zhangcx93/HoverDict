#include "ui/win/caption_window.h"

#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"
#include "ui/popup_layout.h"
#include "ui/win/tray_icon.h"

#include <windowsx.h>
#include <algorithm>
#include <cmath>

namespace hoverdict {

namespace {

constexpr wchar_t kCaptionClassName[] = L"HoverDict_LiveCaptionWnd";

CaptionWindow* gActiveTopmostCaptionWnd = nullptr;

void queryMonitorBoundsForWindow(HMONITOR hMon, RectI& outWork, RectI& outMon, float& outScale) {
    if (!hMon) hMon = ui::monitorForCursor(true);
    MONITORINFO mi{ sizeof(mi) };
    if (hMon && GetMonitorInfoW(hMon, &mi)) {
        outWork = { mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom };
        outMon  = { mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom };
    } else {
        const int sw = GetSystemMetrics(SM_CXSCREEN);
        const int sh = GetSystemMetrics(SM_CYSCREEN);
        outWork = outMon = { 0, 0, std::max(800, sw), std::max(600, sh) };
    }
    const uint32_t dpi = platform::win32::queryMonitorDpi(hMon);
    outScale = ui::dpiToScale(dpi);
}

} // namespace

CaptionWindow::CaptionWindow() = default;
CaptionWindow::~CaptionWindow() { destroy(); }

bool CaptionWindow::create(HINSTANCE hInst, Callbacks cbs) {
    cbs_ = std::move(cbs);
    if (!initFactories()) {
        logErr("CaptionWindow: failed to initialize Direct2D/DirectWrite factories");
        return false;
    }

    WNDCLASSEXW wc{
        sizeof(wc), 0,
        ui::windowThunk<CaptionWindow, &CaptionWindow::hwnd_, &CaptionWindow::handleMessage>,
        0, 0, hInst, nullptr, LoadCursorW(nullptr, IDC_ARROW),
        nullptr, nullptr, kCaptionClassName, nullptr
    };
    applyAppIconToWndClass(wc, hInst);
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kCaptionClassName, L"HoverDict Live Caption",
        WS_POPUP | WS_CLIPSIBLINGS,
        0, 0, 1, 1, nullptr, nullptr, hInst, this);
    if (!hwnd_) return false;

    vsyncReady_ = vsyncPacer_.start(hwnd_, WM_APP_CAPTION_VSYNC);
    return true;
}

void CaptionWindow::destroy() {
    uninstallForegroundTopmostHook();
    stopAnimTimer();
    if (hwnd_) {
        KillTimer(hwnd_, kLockHoverTimerId);
        KillTimer(hwnd_, kTopmostGuardTimer);
        KillTimer(hwnd_, kMeterWakeTimerId);
    }
    vsyncPacer_.shutdown();
    vsyncReady_ = false;
    renderedLines_.clear();
    visualBlocks_.clear();
    lineLayoutCache_.clear();
    toolbarMeasureValid_ = false;
    glassSurface_.reset();
    surf_.releaseTargetOnly();
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    visible_ = false;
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
    if (!hwnd_) return;

    dark_ = ui::resolveDarkTheme(cfg.theme);
    uiLang_ = resolveUiLanguage(cfg.uiLanguage);
    fontSizePt_ = ui::clampCaptionFontSizePt(cfg.captionFontSize);
    transparentMode_ = cfg.captionTransparent;
    transStyle_ = ui::resolveCaptionTransStyle(cfg.captionTransFontColor, cfg.captionTransBgStyle);
    backdropMix_ = transparentMode_ ? 0.0f : 1.0f;
    layoutDirty_ = false;
    rebuildCaptionTextFormats();

    HMONITOR hMon = nullptr;
    if (cfg.captionPosX > -99999 && cfg.captionPosY > -99999) {
        POINT ptSaved{ cfg.captionPosX + 80, cfg.captionPosY + 30 };
        hMon = MonitorFromPoint(ptSaved, MONITOR_DEFAULTTONEAREST);
    } else {
        hMon = ui::monitorForCursor(true);
    }
    RectI workR{}, monR{};
    queryMonitorBoundsForWindow(hMon, workR, monR, dpiScale_);

    RectI placed = ui::computeCaptionWindowPlacement(
        cfg.captionPosX, cfg.captionPosY,
        cfg.captionWidth, cfg.captionHeight,
        dpiScale_, workR, monR);

    winLeftPx_ = placed.left;
    winTopPx_  = placed.top;
    winWPx_    = placed.width();
    winHPx_    = placed.height();

    liveSnapshot_ = initialSnap;
    displayedSnapshot_ = initialSnap;
    hasPendingFrozenSnapshot_ = false;
    hoverFrozen_ = false;
    pendingResizeLayout_ = false;
    pinnedToLive_ = true;
    scrollY_ = targetScrollY_ = minScrollY_ = maxScrollY_ = 0.0f;
    unlockZoneHovered_ = unlockPillHovered_ = false;
    unlockReveal_ = 0.0f;
    syncStreamTargetFromSnapshot(/*snapImmediate=*/true);

    fadeAlpha_ = 0.0f;
    showTime_ = lastTick_ = std::chrono::steady_clock::now();
    toolbarHoldUntilMs_ = locked_ ? 0 : (platform::monotonicMs() + 2400ULL);
    toolbarReveal_ = locked_ ? 0.0f : 1.0f;
    glassMix_ = (transparentMode_ && !locked_) ? 1.0f : 0.0f;

    SetWindowPos(hwnd_, HWND_TOPMOST, winLeftPx_, winTopPx_, winWPx_, winHPx_,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    visible_ = true;
    syncLayeredClickThroughStyle(locked_ && !unlockPillHovered_);
    if (vsyncReady_) {
        vsyncPacer_.updateTargetMonitorAt({ winLeftPx_ + winWPx_ / 2, winTopPx_ + winHPx_ / 2 });
    }

    installForegroundTopmostHook();
    SetTimer(hwnd_, kTopmostGuardTimer, 1200, nullptr);
    SetTimer(hwnd_, kMeterWakeTimerId, 60, nullptr);
    if (locked_) SetTimer(hwnd_, kLockHoverTimerId, 90, nullptr);

    rebuildChromeAndTextLayouts();
    scrollY_ = targetScrollY_ = maxScrollY_;
    renderFrame();
    reassertTopmostZOrder();
    startAnimTimer();
}

void CaptionWindow::hide() {
    if (!hwnd_) return;
    visible_ = false;
    hoverFrozen_ = false;
    hasPendingFrozenSnapshot_ = false;
    activeDrag_ = DragKind::None;
    dragPosDirty_ = false;
    pendingResizeLayout_ = false;
    hoveredControl_ = pressedControl_ = ui::CaptionControlHit::None;
    mouseInside_ = trackingMouseLeave_ = false;
    toolbarHoldUntilMs_ = 0;
    toolbarReveal_ = 0.0f;
    glassMix_ = 0.0f;

    uninstallForegroundTopmostHook();
    stopAnimTimer();
    KillTimer(hwnd_, kLockHoverTimerId);
    KillTimer(hwnd_, kTopmostGuardTimer);
    KillTimer(hwnd_, kMeterWakeTimerId);
    if (GetCapture() == hwnd_) ReleaseCapture();
    ShowWindow(hwnd_, SW_HIDE);
}

void CaptionWindow::applyConfig(const AppConfig& cfg) {
    const bool newDark = ui::resolveDarkTheme(cfg.theme);
    const UiLang newLang = resolveUiLanguage(cfg.uiLanguage);
    const int newFontPt = ui::clampCaptionFontSizePt(cfg.captionFontSize);
    const ui::CaptionTransStyle newTransStyle =
        ui::resolveCaptionTransStyle(cfg.captionTransFontColor, cfg.captionTransBgStyle);
    const bool transChanged = (cfg.captionTransparent != transparentMode_);
    const bool styleChanged =
        (newDark != dark_) ||
        (newTransStyle.textColor.r != transStyle_.textColor.r ||
         newTransStyle.textColor.g != transStyle_.textColor.g ||
         newTransStyle.textColor.b != transStyle_.textColor.b ||
         newTransStyle.drawOutline != transStyle_.drawOutline ||
         newTransStyle.drawShadow != transStyle_.drawShadow ||
         newTransStyle.lineStripAlpha != transStyle_.lineStripAlpha);
    const bool layoutChanged = (newLang != uiLang_ || newFontPt != fontSizePt_);

    dark_ = newDark;
    uiLang_ = newLang;
    fontSizePt_ = newFontPt;
    transparentMode_ = cfg.captionTransparent;
    transStyle_ = newTransStyle;

    if (layoutChanged) {
        lineLayoutCache_.clear();
        toolbarMeasureValid_ = false;
        rebuildCaptionTextFormats();
        if (visible_) {
            layoutDirty_ = true;
            startAnimTimer();
            requestVsyncRepaint();
        }
    } else if (visible_ && (transChanged || styleChanged)) {
        if (transChanged) startAnimTimer();
        requestVsyncRepaint();
    }
}

void CaptionWindow::applySnapshot(const CaptionViewSnapshot& snap) {
    liveSnapshot_ = snap;
    if (hoverFrozen_) {
        hasPendingFrozenSnapshot_ = true;
        return;
    }

    displayedSnapshot_ = snap;
    syncStreamTargetFromSnapshot(/*snapImmediate=*/false);

    if (visible_) {
        // Defer layout rebuild to the next coalesced VSync frame (O(1) cached) so rapid
        // dictation snapshots never block WM_APP_DRAIN_UI or starve mouse clicks!
        layoutDirty_ = true;
        startAnimTimer();
        requestVsyncRepaint();
    }
}

void CaptionWindow::setHoverLookupFreeze(bool frozen) {
    if (hoverFrozen_ == frozen) return;
    hoverFrozen_ = frozen;
    if (!frozen && hasPendingFrozenSnapshot_) {
        hasPendingFrozenSnapshot_ = false;
        applySnapshot(liveSnapshot_);
    } else if (visible_) {
        requestVsyncRepaint();
    }
}

void CaptionWindow::setTransparentMode(bool transparent) {
    if (transparentMode_ == transparent) return;
    transparentMode_ = transparent;
    // Pre-arm frosted glass underneath the dissolving solid card when cursor is inside
    // so Solid Card -> Frosted Glass transitions monotonically with ZERO transparent dip!
    if (transparentMode_ && !locked_ && mouseInside_) {
        glassMix_ = 1.0f;
    }
    // Pure visual cross-fade (0 layout rebuilds, 0 geometry work, 0 word repositioning!)
    if (visible_) {
        startAnimTimer();
        requestVsyncRepaint();
    }
}

void CaptionWindow::setClickThroughLocked(bool locked) {
    if (locked_ == locked) return;
    locked_ = locked;
    unlockZoneHovered_ = false;
    unlockPillHovered_ = false;
    unlockReveal_ = 0.0f;
    hoveredControl_ = pressedControl_ = ui::CaptionControlHit::None;
    hoverResizeKind_ = DragKind::None;
    if (hwnd_) {
        if (locked_ && visible_) {
            SetTimer(hwnd_, kLockHoverTimerId, 55, nullptr);
            syncLayeredClickThroughStyle(true);
        } else {
            KillTimer(hwnd_, kLockHoverTimerId);
            syncLayeredClickThroughStyle(false);
        }
    }
    if (visible_) {
        rebuildChromeAndTextLayouts();
        startAnimTimer();
        requestVsyncRepaint();
    }
}

void CaptionWindow::syncLayeredClickThroughStyle(bool passThrough) {
    if (!hwnd_ || exTransparentApplied_ == passThrough) return;
    exTransparentApplied_ = passThrough;
    LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    if (passThrough) ex |= WS_EX_TRANSPARENT;
    else             ex &= ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT);
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex);
}

void CaptionWindow::tickLockUnlockHover() {
    if (!visible_ || !locked_ || !hwnd_) return;
    POINT pt{};
    if (!GetCursorPos(&pt)) return;
    const float xDip = static_cast<float>(pt.x - winLeftPx_) / std::max(1.0f, dpiScale_);
    const float yDip = static_cast<float>(pt.y - winTopPx_) / std::max(1.0f, dpiScale_);
    const bool overZone = chrome_.unlockRevealZoneDip.contains(xDip, yDip);
    const bool overPill = chrome_.unlockPillDip.contains(xDip, yDip);
    bool changed = false;
    if (overPill != unlockPillHovered_) {
        unlockPillHovered_ = overPill;
        syncLayeredClickThroughStyle(!overPill);
        hoveredControl_ = overPill ? ui::CaptionControlHit::LockToggle : ui::CaptionControlHit::None;
        changed = true;
    }
    if (overZone != unlockZoneHovered_) {
        unlockZoneHovered_ = overZone;
        changed = true;
    }
    if (changed) {
        startAnimTimer();
        requestVsyncRepaint();
    }
}

void CALLBACK CaptionWindow::winEventHookProc(HWINEVENTHOOK, DWORD, HWND hwnd,
                                              LONG idObject, LONG, DWORD, DWORD) {
    if (idObject != OBJID_WINDOW || !gActiveTopmostCaptionWnd) return;
    if (!gActiveTopmostCaptionWnd->isVisible()) return;
    if (hwnd == gActiveTopmostCaptionWnd->hwnd()) return;
    gActiveTopmostCaptionWnd->reassertTopmostZOrder();
}

void CaptionWindow::installForegroundTopmostHook() {
    gActiveTopmostCaptionWnd = this;
    if (!fgEventHook_) {
        fgEventHook_ = SetWinEventHook(
            EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_MOVESIZEEND,
            nullptr, &CaptionWindow::winEventHookProc,
            0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    }
}

void CaptionWindow::uninstallForegroundTopmostHook() {
    if (fgEventHook_) {
        UnhookWinEvent(fgEventHook_);
        fgEventHook_ = nullptr;
    }
    if (gActiveTopmostCaptionWnd == this) {
        gActiveTopmostCaptionWnd = nullptr;
    }
}

void CaptionWindow::reassertTopmostZOrder() {
    if (!visible_ || !hwnd_ || activeDrag_ != DragKind::None) return;
    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
    if (cbs_.onEnsureOverlaysAbove) {
        cbs_.onEnsureOverlaysAbove(hwnd_);
    }
}

void CaptionWindow::handleDisplayOrDpiChange() {
    if (!hwnd_) return;
    POINT center{ winLeftPx_ + winWPx_ / 2, winTopPx_ + winHPx_ / 2 };
    HMONITOR hMon = MonitorFromPoint(center, MONITOR_DEFAULTTONEAREST);
    RectI workR{}, monR{};
    const float prevScale = std::max(1.0f, dpiScale_);
    const int curWDip = static_cast<int>(std::lround(static_cast<float>(winWPx_) / prevScale));
    const int curHDip = static_cast<int>(std::lround(static_cast<float>(winHPx_) / prevScale));
    queryMonitorBoundsForWindow(hMon, workR, monR, dpiScale_);

    RectI clamped = ui::computeCaptionWindowPlacement(
        winLeftPx_, winTopPx_, curWDip, curHDip, dpiScale_, workR, monR);
    winLeftPx_ = clamped.left;
    winTopPx_  = clamped.top;
    winWPx_    = clamped.width();
    winHPx_    = clamped.height();

    if (visible_) {
        SetWindowPos(hwnd_, HWND_TOPMOST, winLeftPx_, winTopPx_, winWPx_, winHPx_,
                     SWP_NOACTIVATE | SWP_NOZORDER);
        if (vsyncReady_) {
            vsyncPacer_.updateTargetMonitorAt({ winLeftPx_ + winWPx_ / 2, winTopPx_ + winHPx_ / 2 });
        }
        rebuildChromeAndTextLayouts();
        if (pinnedToLive_) scrollY_ = targetScrollY_ = maxScrollY_;
        renderFrame();
    }
}

CaptionWindow::DragKind CaptionWindow::hitTestResizeGripDip(float xDip, float yDip) const {
    if (locked_) return DragKind::None;
    const float wDip = static_cast<float>(winWPx_) / std::max(1.0f, dpiScale_);
    const float hDip = static_cast<float>(winHPx_) / std::max(1.0f, dpiScale_);
    const float g = ui::kCaptionResizeGripDip;
    const float c = 13.0f;

    const bool left   = (xDip >= 0.0f && xDip < g);
    const bool right  = (xDip <= wDip && xDip > wDip - g);
    const bool top    = (yDip >= 0.0f && yDip < g);
    const bool bottom = (yDip <= hDip && yDip > hDip - g);

    const bool cLeft   = (xDip >= 0.0f && xDip < c);
    const bool cRight  = (xDip <= wDip && xDip > wDip - c);
    const bool cTop    = (yDip >= 0.0f && yDip < c);
    const bool cBottom = (yDip <= hDip && yDip > hDip - c);

    if ((left && cTop) || (top && cLeft))         return DragKind::ResizeTL;
    if ((right && cTop) || (top && cRight))       return DragKind::ResizeTR;
    if ((left && cBottom) || (bottom && cLeft))   return DragKind::ResizeBL;
    if ((right && cBottom) || (bottom && cRight)) return DragKind::ResizeBR;
    if (left)   return DragKind::ResizeL;
    if (right)  return DragKind::ResizeR;
    if (top)    return DragKind::ResizeT;
    if (bottom) return DragKind::ResizeB;
    return DragKind::None;
}

LPCWSTR CaptionWindow::cursorForDragKind(DragKind kind) const {
    switch (kind) {
        case DragKind::ResizeL:
        case DragKind::ResizeR:  return IDC_SIZEWE;
        case DragKind::ResizeT:
        case DragKind::ResizeB:  return IDC_SIZENS;
        case DragKind::ResizeTL:
        case DragKind::ResizeBR: return IDC_SIZENWSE;
        case DragKind::ResizeTR:
        case DragKind::ResizeBL: return IDC_SIZENESW;
        default:                 return nullptr;
    }
}

void CaptionWindow::updateHoverStateAtClient(int clientX, int clientY, bool schedulePaint) {
    const float sc = std::max(1.0f, dpiScale_);
    const float xDip = static_cast<float>(clientX) / sc;
    const float yDip = static_cast<float>(clientY) / sc;

    const bool toolbarVis = locked_ || !transparentMode_ || mouseInside_ || toolbarReveal_ > 0.12f;
    const auto newCtrl = ui::hitTestCaptionControls(chrome_, xDip, yDip, locked_, toolbarVis);
    const DragKind newResize = (newCtrl == ui::CaptionControlHit::None)
        ? hitTestResizeGripDip(xDip, yDip)
        : DragKind::None;

    if (newCtrl != hoveredControl_ || newResize != hoverResizeKind_) {
        hoveredControl_ = newCtrl;
        hoverResizeKind_ = newResize;
        if (schedulePaint) requestVsyncRepaint();
    }
}

void CaptionWindow::handleControlClick(ui::CaptionControlHit ctrl) {
    auto repaintImmediate = [&]() {
        layoutDirty_ = false;
        rebuildChromeAndTextLayouts();
        if (pinnedToLive_) {
            scrollY_ = targetScrollY_ = maxScrollY_;
        }
        renderFrame();
    };

    switch (ctrl) {
        case ui::CaptionControlHit::CloseButton:
            if (cbs_.onCloseRequested) cbs_.onCloseRequested();
            else hide();
            break;
        case ui::CaptionControlHit::TransparentToggle: {
            toolbarHoldUntilMs_ = 0;
            const bool nextTrans = !transparentMode_;
            setTransparentMode(nextTrans);
            if (cbs_.onToggleTransparent) cbs_.onToggleTransparent(nextTrans);
            break;
        }
        case ui::CaptionControlHit::LockToggle:
            toolbarHoldUntilMs_ = 0;
            setClickThroughLocked(!locked_);
            break;
        case ui::CaptionControlHit::LivePauseToggle: {
            const bool nextPaused = !displayedSnapshot_.paused;
            displayedSnapshot_.paused = nextPaused;
            liveSnapshot_.paused = nextPaused;
            if (nextPaused) liveMeterSmoothed_ = 0.0f;
            repaintImmediate();
            if (cbs_.onTogglePause) cbs_.onTogglePause(nextPaused);
            break;
        }
        case ui::CaptionControlHit::SourceSystemToggle:
        case ui::CaptionControlHit::SourceMicToggle: {
            const bool toggleMic = (ctrl == ui::CaptionControlHit::SourceMicToggle);
            const auto nextSrc = ui::toggleCaptionAudioSource(displayedSnapshot_.source, toggleMic);
            displayedSnapshot_.source = nextSrc;
            liveSnapshot_.source = nextSrc;
            repaintImmediate();
            if (cbs_.onChangeSource) cbs_.onChangeSource(nextSrc);
            break;
        }
        case ui::CaptionControlHit::ModeOrig:
            displayedSnapshot_.displayMode = CaptionDisplayMode::OriginalOnly;
            liveSnapshot_.displayMode = CaptionDisplayMode::OriginalOnly;
            repaintImmediate();
            if (cbs_.onChangeDisplayMode) cbs_.onChangeDisplayMode(CaptionDisplayMode::OriginalOnly);
            break;
        case ui::CaptionControlHit::ModeTrans:
            displayedSnapshot_.displayMode = CaptionDisplayMode::TranslationOnly;
            liveSnapshot_.displayMode = CaptionDisplayMode::TranslationOnly;
            repaintImmediate();
            if (cbs_.onChangeDisplayMode) cbs_.onChangeDisplayMode(CaptionDisplayMode::TranslationOnly);
            break;
        case ui::CaptionControlHit::ModeBilingual:
            displayedSnapshot_.displayMode = CaptionDisplayMode::Bilingual;
            liveSnapshot_.displayMode = CaptionDisplayMode::Bilingual;
            repaintImmediate();
            if (cbs_.onChangeDisplayMode) cbs_.onChangeDisplayMode(CaptionDisplayMode::Bilingual);
            break;
        case ui::CaptionControlHit::JumpLivePill:
            pinnedToLive_ = true;
            targetScrollY_ = maxScrollY_;
            rebuildChromeAndTextLayouts();
            startAnimTimer();
            requestVsyncRepaint();
            break;
        case ui::CaptionControlHit::None:
        default:
            break;
    }
}

void CaptionWindow::handleWheel(int wheelDelta, bool ctrlDown) {
    if (wheelDelta == 0 || locked_) return;
    if (ctrlDown) {
        const int step = (wheelDelta > 0) ? 1 : -1;
        const int nextPt = ui::clampCaptionFontSizePt(fontSizePt_ + step);
        if (nextPt != fontSizePt_) {
            fontSizePt_ = nextPt;
            rebuildCaptionTextFormats();
            rebuildChromeAndTextLayouts();
            if (pinnedToLive_) {
                scrollY_ = targetScrollY_ = maxScrollY_;
            }
            renderFrame();
            if (cbs_.onChangeFontSize) cbs_.onChangeFontSize(fontSizePt_);
        }
        return;
    }

    const float scrollRange = std::max(0.0f, maxScrollY_ - minScrollY_);
    if (scrollRange <= 1.0f) return;
    const float stepDip = platform::win32::querySystemWheelScrollDip(
        wheelDelta, static_cast<float>(fontSizePt_) * 1.45f, chrome_.bodyViewportDip.height());
    targetScrollY_ = std::max(minScrollY_, std::min(maxScrollY_, targetScrollY_ - stepDip));
    const bool wasPinned = pinnedToLive_;
    pinnedToLive_ = (targetScrollY_ >= maxScrollY_ - 8.0f);
    if (pinnedToLive_) targetScrollY_ = maxScrollY_;
    if (wasPinned != pinnedToLive_) rebuildChromeAndTextLayouts();
    startAnimTimer();
}

void CaptionWindow::startAnimTimer() {
    if (!visible_ || !hwnd_) return;
    if (!animTimerRunning_) {
        animTimerRunning_ = true;
        lastTick_ = std::chrono::steady_clock::now();
        if (vsyncReady_) vsyncPacer_.setActive(true);
        else SetTimer(hwnd_, kAnimTimerId, 16, nullptr);
    }
}

void CaptionWindow::stopAnimTimer() {
    if (!animTimerRunning_) return;
    animTimerRunning_ = false;
    if (vsyncReady_) vsyncPacer_.setActive(false);
    if (hwnd_) KillTimer(hwnd_, kAnimTimerId);
}

void CaptionWindow::requestVsyncRepaint() {
    if (!visible_ || !hwnd_) return;
    if (vsyncReady_) vsyncPacer_.requestSingleFrame();
    else renderFrame();
}

// Lightweight passive sensor: never renders at 16fps in WM_TIMER; wakes full-framerate VSync pacer
// only when initial toolbar hold expires or live audio meter transitions out of silence.
void CaptionWindow::tickMeterWakeCheck() {
    if (!visible_ || !hwnd_) return;
    const uint64_t nowMs = platform::monotonicMs();
    if (toolbarHoldUntilMs_ != 0 && nowMs >= toolbarHoldUntilMs_) {
        toolbarHoldUntilMs_ = 0;
        if (!mouseInside_) startAnimTimer();
        return;
    }
    if (animTimerRunning_) return;

    // Never wake a 240Hz render loop for an audio meter that is hidden (e.g. unhovered Transparent mode)!
    const bool meterVisible = !locked_ && !displayedSnapshot_.paused &&
                              (toolbarReveal_ > 0.02f || backdropMix_ > 0.02f);
    if (!meterVisible) return;

    const float rawMeter = (displayedSnapshot_.active && cbs_.queryLiveMeter)
        ? cbs_.queryLiveMeter()
        : 0.0f;
    if (std::fabs(rawMeter - liveMeterSmoothed_) >= 0.03f) {
        startAnimTimer();
    }
}

bool CaptionWindow::computeActiveDragRect(POINT ptScreen, RectI& outRect) const {
    if (activeDrag_ == DragKind::None) return false;
    const int dx = ptScreen.x - dragStartScreenPt_.x;
    const int dy = ptScreen.y - dragStartScreenPt_.y;
    const float sc = std::max(1.0f, dpiScale_);
    const int minW = static_cast<int>(std::lround(ui::kCaptionMinWidthDip * sc));
    const int maxW = static_cast<int>(std::lround(ui::kCaptionMaxWidthDip * sc));
    const int minH = static_cast<int>(std::lround(ui::kCaptionMinHeightDip * sc));
    const int maxH = static_cast<int>(std::lround(ui::kCaptionMaxHeightDip * sc));

    RectI r = dragStartWinRect_;
    if (activeDrag_ == DragKind::MoveWindow) {
        r.left += dx; r.right += dx;
        r.top  += dy; r.bottom += dy;
    } else {
        if (activeDrag_ == DragKind::ResizeL || activeDrag_ == DragKind::ResizeTL || activeDrag_ == DragKind::ResizeBL) {
            r.left = std::max(r.right - maxW, std::min(r.right - minW, r.left + dx));
        }
        if (activeDrag_ == DragKind::ResizeR || activeDrag_ == DragKind::ResizeTR || activeDrag_ == DragKind::ResizeBR) {
            r.right = std::max(r.left + minW, std::min(r.left + maxW, r.right + dx));
        }
        if (activeDrag_ == DragKind::ResizeT || activeDrag_ == DragKind::ResizeTL || activeDrag_ == DragKind::ResizeTR) {
            r.top = std::max(r.bottom - maxH, std::min(r.bottom - minH, r.top + dy));
        }
        if (activeDrag_ == DragKind::ResizeB || activeDrag_ == DragKind::ResizeBL || activeDrag_ == DragKind::ResizeBR) {
            r.bottom = std::max(r.top + minH, std::min(r.top + maxH, r.bottom + dy));
        }
    }
    outRect = r;
    return true;
}

bool CaptionWindow::applyActiveDragAtCursor(bool& outSizeChanged, bool& outPosChanged) {
    outSizeChanged = false;
    outPosChanged = false;
    if (activeDrag_ == DragKind::None) return false;
    POINT ptScreen = dragLastScreenPt_;
    if (dragUseHardwareCursor_) {
        if (!GetCursorPos(&ptScreen)) return false;
        dragLastScreenPt_ = ptScreen;
    }
    if (std::abs(ptScreen.x - dragStartScreenPt_.x) >= 2 || std::abs(ptScreen.y - dragStartScreenPt_.y) >= 2) {
        dragMoved_ = true;
    }
    RectI r{};
    if (!computeActiveDragRect(ptScreen, r)) return false;
    outSizeChanged = (r.width() != winWPx_ || r.height() != winHPx_);
    outPosChanged  = (r.left != winLeftPx_ || r.top != winTopPx_);
    if (!outSizeChanged && !outPosChanged) return false;

    winLeftPx_ = r.left;
    winTopPx_  = r.top;
    winWPx_    = r.width();
    winHPx_    = r.height();
    return true;
}

// Full native monitor framerate (60 / 120 / 144 / 240 Hz) VSync animation & drag loop.
void CaptionWindow::tickAnimation() {
    if (!visible_) { stopAnimTimer(); return; }
    const auto now = std::chrono::steady_clock::now();
    float dt = std::chrono::duration<float>(now - lastTick_).count();
    lastTick_ = now;
    dt = std::max(0.001f, std::min(0.05f, dt));

    bool keepRunning = false;
    bool visualDirty = false;
    const bool draggingMove = (activeDrag_ == DragKind::MoveWindow);
    const bool draggingResize = isActivelyResizing();

    // Sample live cursor strictly at compositor VBlank for zero-queue-lag 120/144/240Hz drag & resize!
    if (draggingMove || draggingResize) {
        keepRunning = true;
        bool sizeChanged = false, posChanged = false;
        const bool moved = applyActiveDragAtCursor(sizeChanged, posChanged);
        dragPosDirty_ = false;
        if (draggingMove && posChanged && !sizeChanged) {
            // Pure GPU-compositor reposition (< 0.05ms, ZERO software D2D redraw!)
            lastDragCommitMs_ = platform::monotonicMs();
            SetWindowPos(hwnd_, HWND_TOPMOST, winLeftPx_, winTopPx_, 0, 0,
                         SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSENDCHANGING | SWP_NOREDRAW);
        } else if (draggingResize && (sizeChanged || posChanged)) {
            lastDragCommitMs_ = platform::monotonicMs();
            pendingResizeLayout_ = true;
            visualDirty = true;
        }
        (void)moved;
    }

    if (fadeAlpha_ < 1.0f) {
        fadeAlpha_ = std::min(1.0f, easeOutCubic(std::chrono::duration<float, std::milli>(now - showTime_).count() / 95.0f));
        visualDirty = true;
        if (fadeAlpha_ < 1.0f) keepRunning = true;
    }

    auto approach = [&](float& val, float target, float rate, float eps) {
        if (std::fabs(target - val) > eps) {
            val += (target - val) * (1.0f - std::exp(-rate * dt));
            visualDirty = true;
            if (std::fabs(target - val) > eps) keepRunning = true;
            else val = target;
        } else {
            val = target;
        }
    };

    const uint64_t nowMs = platform::monotonicMs();
    const bool holdToolbar = (toolbarHoldUntilMs_ != 0 && nowMs < toolbarHoldUntilMs_);
    // Non-transparent mode: toolbar stays persistently visible even when cursor moves away!
    // Transparent mode: direct smooth morph to frosted glass while hovered, dissolving to pure
    // transparent subtitles the instant the cursor leaves.
    const bool keepGlassUnderCard = (!transparentMode_ && backdropMix_ < 0.99f && glassMix_ > 0.01f);
    const bool wantGlass = !locked_ && ((transparentMode_ && (mouseInside_ || holdToolbar)) || keepGlassUnderCard);
    const float targetToolbar = locked_ ? 0.0f : ((!transparentMode_ || mouseInside_ || holdToolbar) ? 1.0f : 0.0f);
    approach(toolbarReveal_, targetToolbar, 18.0f, 0.006f);
    approach(unlockReveal_, (locked_ && (unlockZoneHovered_ || unlockPillHovered_)) ? 1.0f : 0.0f, 18.0f, 0.006f);
    approach(backdropMix_, transparentMode_ ? 0.0f : 1.0f, 16.0f, 0.006f);
    if (!transparentMode_ && backdropMix_ >= 0.99f) {
        glassMix_ = 0.0f;
    } else {
        approach(glassMix_, wantGlass ? 1.0f : 0.0f, wantGlass ? 22.0f : 16.0f, 0.006f);
    }

    if (advanceStreamReveal(dt)) {
        layoutDirty_ = true;
        visualDirty = true;
    }
    if (isActivelyRevealingStream()) keepRunning = true;

    // During pure drag-move, keep window movement locked at native 120-240Hz without stalling on
    // software D2D uploads; throttle concurrent live-speech text repaints to ~30Hz while dragging.
    if (draggingMove) {
        if (!layoutDirty_ && !visualDirty) return;
        if (nowMs - lastDragTextPaintMs_ < 33ULL) return;
        lastDragTextPaintMs_ = nowMs;
    }

    if (layoutDirty_ || pendingResizeLayout_) {
        const bool wasResize = pendingResizeLayout_;
        layoutDirty_ = false;
        pendingResizeLayout_ = false;
        rebuildChromeAndTextLayouts(/*viewportOnly=*/draggingResize);
        if (pinnedToLive_) {
            if (wasResize) scrollY_ = targetScrollY_ = maxScrollY_;
            else targetScrollY_ = maxScrollY_;
        }
        visualDirty = true;
    }

    approach(scrollY_, targetScrollY_, 13.5f, 0.25f);
    const bool meterVisible = !locked_ && !displayedSnapshot_.paused &&
                              (toolbarReveal_ > 0.02f || backdropMix_ > 0.02f);
    if (meterVisible && !draggingMove && !draggingResize) {
        const float rawMeter = displayedSnapshot_.active
            ? (cbs_.queryLiveMeter ? cbs_.queryLiveMeter() : displayedSnapshot_.meterLevel)
            : 0.0f;
        approach(liveMeterSmoothed_, rawMeter, (rawMeter > liveMeterSmoothed_) ? 22.0f : 10.0f, 0.01f);
    }

    if (visualDirty || (!draggingMove && !draggingResize)) {
        renderFrame();
    }
    if (!keepRunning) stopAnimTimer();
}

void CaptionWindow::finishAnimationsNow() {
    fadeAlpha_ = 1.0f;
    toolbarHoldUntilMs_ = 0;
    pendingResizeLayout_ = false;
    layoutDirty_ = false;
    toolbarReveal_ = locked_ ? 0.0f : ((!transparentMode_ || mouseInside_) ? 1.0f : 0.0f);
    unlockReveal_ = (locked_ && (unlockZoneHovered_ || unlockPillHovered_)) ? 1.0f : 0.0f;
    backdropMix_ = transparentMode_ ? 0.0f : 1.0f;
    glassMix_ = (transparentMode_ && !locked_ && mouseInside_) ? 1.0f : 0.0f;
    syncStreamTargetFromSnapshot(/*snapImmediate=*/true);
    stopAnimTimer();
    if (visible_) {
        rebuildChromeAndTextLayouts();
        if (pinnedToLive_) targetScrollY_ = maxScrollY_;
        scrollY_ = targetScrollY_;
        renderFrame();
    }
}

LRESULT CaptionWindow::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_NCHITTEST:
            return HTCLIENT;

        case WM_APP_CAPTION_VSYNC:
            vsyncPacer_.acknowledgeTick();
            if (visible_) {
                if (animTimerRunning_) tickAnimation();
                else renderFrame();
            }
            return 0;

        case WM_TIMER:
            if (wParam == kAnimTimerId) { tickAnimation(); return 0; }
            if (wParam == kLockHoverTimerId) { tickLockUnlockHover(); return 0; }
            if (wParam == kTopmostGuardTimer) { reassertTopmostZOrder(); return 0; }
            if (wParam == kMeterWakeTimerId) { tickMeterWakeCheck(); return 0; }
            break;

        case WM_DPICHANGED:
            handleDisplayOrDpiChange();
            return 0;

        case WM_DISPLAYCHANGE:
            handleDisplayOrDpiChange();
            break;

        case WM_PRINT:
        case WM_PRINTCLIENT: {
            HDC targetDc = reinterpret_cast<HDC>(wParam);
            if (targetDc) {
                if (!surf_.backBuffer().valid()) {
                    rebuildChromeAndTextLayouts();
                    renderFrame();
                }
                const auto& dib = surf_.backBuffer();
                if (dib.valid()) {
                    BitBlt(targetDc, 0, 0, dib.width(), dib.height(), dib.dc(), 0, 0, SRCCOPY);
                    return 0;
                }
            }
            break;
        }

        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                const DragKind k = (activeDrag_ != DragKind::None) ? activeDrag_ : hoverResizeKind_;
                if (LPCWSTR cur = cursorForDragKind(k)) {
                    SetCursor(LoadCursorW(nullptr, cur));
                } else if (hoveredControl_ != ui::CaptionControlHit::None) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                } else if (activeDrag_ == DragKind::MoveWindow) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                } else {
                    SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                }
                return TRUE;
            }
            break;

        case WM_MOUSEMOVE: {
            if (!trackingMouseLeave_) {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd_, 0 };
                if (TrackMouseEvent(&tme)) trackingMouseLeave_ = true;
            }
            if (!mouseInside_) {
                mouseInside_ = true;
                startAnimTimer();
            }

            if (activeDrag_ != DragKind::None) {
                // Record screen point for non-hardware/synthetic moves, while real physical drags
                // read live GetCursorPos() directly at compositor VBlank (zero queue lag!).
                dragLastScreenPt_ = { winLeftPx_ + GET_X_LPARAM(lParam), winTopPx_ + GET_Y_LPARAM(lParam) };
                dragPosDirty_ = true;
                const uint64_t nowMs = platform::monotonicMs();
                if (!vsyncReady_ || !animTimerRunning_ ||
                    (activeDrag_ == DragKind::MoveWindow && dragUseHardwareCursor_ && nowMs - lastDragCommitMs_ >= 6ULL)) {
                    bool sizeChanged = false, posChanged = false;
                    if (applyActiveDragAtCursor(sizeChanged, posChanged)) {
                        lastDragCommitMs_ = nowMs;
                        if (!sizeChanged) {
                            SetWindowPos(hwnd_, HWND_TOPMOST, winLeftPx_, winTopPx_, 0, 0,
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
            trackingMouseLeave_ = false;
            mouseInside_ = false;
            toolbarHoldUntilMs_ = 0;
            pressedControl_ = ui::CaptionControlHit::None;
            hoveredControl_ = ui::CaptionControlHit::None;
            hoverResizeKind_ = DragKind::None;
            startAnimTimer();
            return 0;

        case WM_LBUTTONDOWN: {
            if (!mouseInside_) {
                mouseInside_ = true;
                startAnimTimer();
            }
            const int cx = GET_X_LPARAM(lParam);
            const int cy = GET_Y_LPARAM(lParam);
            updateHoverStateAtClient(cx, cy, false);
            if (hoveredControl_ != ui::CaptionControlHit::None) {
                // Identical to PopupWindow & MainWindow: do NOT call SetCapture on button clicks
                // so WM_CAPTURECHANGED on a non-activating window can never cancel a click!
                pressedControl_ = hoveredControl_;
                requestVsyncRepaint();
                return 0;
            }
            if (!locked_) {
                activeDrag_ = (hoverResizeKind_ != DragKind::None) ? hoverResizeKind_ : DragKind::MoveWindow;
                const int primaryBtn = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
                dragUseHardwareCursor_ = ((GetAsyncKeyState(primaryBtn) & 0x8000) != 0);
                dragStartScreenPt_ = { winLeftPx_ + cx, winTopPx_ + cy };
                if (dragUseHardwareCursor_) GetCursorPos(&dragStartScreenPt_);
                dragLastScreenPt_ = dragStartScreenPt_;
                dragStartWinRect_ = windowScreenRect();
                dragMoved_ = false;
                dragPosDirty_ = false;
                lastDragCommitMs_ = 0;
                lastDragTextPaintMs_ = 0;
                if (dragUseHardwareCursor_) SetCapture(hwnd_);
                // Boost compositor VSync / DRR clock immediately for native 120/144/240Hz drag & resize!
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
                        SetWindowPos(hwnd_, HWND_TOPMOST, winLeftPx_, winTopPx_, 0, 0,
                                     SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSENDCHANGING | SWP_NOREDRAW);
                    } else {
                        pendingResizeLayout_ = true;
                    }
                }
            }
            const bool changed = dragMoved_;
            pressedControl_ = ui::CaptionControlHit::None;
            activeDrag_ = DragKind::None;
            dragMoved_ = false;
            dragPosDirty_ = false;
            if (GetCapture() == hwnd_) ReleaseCapture();

            const int cx = GET_X_LPARAM(lParam);
            const int cy = GET_Y_LPARAM(lParam);
            if (!locked_) {
                mouseInside_ = true;
                if (!trackingMouseLeave_) {
                    TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd_, 0 };
                    if (TrackMouseEvent(&tme)) trackingMouseLeave_ = true;
                }
            }
            updateHoverStateAtClient(cx, cy, false);

            // Allow click if pressedControl_ matched OR if user clicked directly on a button
            if ((fire != ui::CaptionControlHit::None && hoveredControl_ == fire) ||
                (fire == ui::CaptionControlHit::None && finishedDrag == DragKind::None &&
                 hoveredControl_ != ui::CaptionControlHit::None)) {
                handleControlClick(hoveredControl_);
                return 0;
            }

            if (finishedDrag != DragKind::None) {
                if (finishedDrag != DragKind::MoveWindow || pendingResizeLayout_) {
                    // Restore full 80-segment scroll feed + crisp 8-way outline + exact-sized DIB!
                    pendingResizeLayout_ = false;
                    layoutDirty_ = false;
                    rebuildChromeAndTextLayouts(/*viewportOnly=*/false);
                    if (pinnedToLive_) scrollY_ = targetScrollY_ = maxScrollY_;
                    renderFrame();
                }
                if (vsyncReady_) {
                    vsyncPacer_.updateTargetMonitorAt({ winLeftPx_ + winWPx_ / 2, winTopPx_ + winHPx_ / 2 });
                }
                if (changed && cbs_.onGeometryChanged) {
                    const float sc = std::max(1.0f, dpiScale_);
                    cbs_.onGeometryChanged(
                        winLeftPx_, winTopPx_,
                        static_cast<int>(std::lround(static_cast<float>(winWPx_) / sc)),
                        static_cast<int>(std::lround(static_cast<float>(winHPx_) / sc)));
                }
                requestVsyncRepaint();
                return 0;
            }
            requestVsyncRepaint();
            return 0;
        }

        case WM_CAPTURECHANGED:
            if (isActivelyResizing()) {
                activeDrag_ = DragKind::None;
                pendingResizeLayout_ = false;
                rebuildChromeAndTextLayouts(/*viewportOnly=*/false);
                if (pinnedToLive_) scrollY_ = targetScrollY_ = maxScrollY_;
                renderFrame();
            } else {
                activeDrag_ = DragKind::None;
            }
            dragMoved_ = false;
            dragPosDirty_ = false;
            return 0;

        case WM_MOUSEWHEEL: {
            const bool ctrlDown = (GET_KEYSTATE_WPARAM(wParam) & MK_CONTROL) != 0;
            handleWheel(GET_WHEEL_DELTA_WPARAM(wParam), ctrlDown);
            return 0;
        }

        default:
            break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace hoverdict
