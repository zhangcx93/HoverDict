#include "ui/win/word_highlight_overlay.h"
#include "platform/win/cursor_state_win.h"
#include "ui/win/d2d_surface.h"
#include "ui/popup_layout.h"
#include "common/log.h"

#include <algorithm>

namespace hoverdict {

namespace {

constexpr wchar_t kWordHighlightClassName[] = L"HoverDict_WordHighlightWnd";
constexpr DWORD kWdaExcludeFromCapture = 0x00000011u;

WordHighlightOverlay* gActiveWatchHighlightWnd = nullptr;

inline float easeOutQuad(float t) {
    if (t <= 0.0f) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    float inv = 1.0f - t;
    return 1.0f - inv * inv;
}

} // namespace

WordHighlightOverlay::WordHighlightOverlay() = default;
WordHighlightOverlay::~WordHighlightOverlay() { destroy(); }

bool WordHighlightOverlay::create(HINSTANCE hInst, ScreenCapture* capture) {
    if (!renderer_.init()) {
        logErr("WordHighlightOverlay: failed to create Direct2D factory");
        return false;
    }

    WNDCLASSEXW wc{ sizeof(wc), 0,
                    ui::windowThunk<WordHighlightOverlay, &WordHighlightOverlay::hwnd_, &WordHighlightOverlay::handleMessage>,
                    0, 0, hInst, nullptr, nullptr, nullptr, nullptr, kWordHighlightClassName, nullptr };
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kWordHighlightClassName, L"HoverDictWordHighlight", WS_POPUP,
        0, 0, 1, 1, nullptr, nullptr, hInst, this);
    if (!hwnd_) {
        logErr("WordHighlightOverlay: CreateWindowExW failed");
        return false;
    }

    excludedFromCapture_ = (SetWindowDisplayAffinity(hwnd_, kWdaExcludeFromCapture) != FALSE);
    if (!excludedFromCapture_) {
        logWarn("WordHighlightOverlay: WDA_EXCLUDEFROMCAPTURE unavailable; using structural watch fallback");
    }

    frameDriver_.attach(hwnd_, WM_APP_HIGHLIGHT_VSYNC, kDeadlineTimerId, kFallbackAnimTimerId);
    watcher_.startThread(hwnd_, capture, WM_APP_HIGHLIGHT_CONTENT_LOST, WM_APP_HIGHLIGHT_SAMPLE_LOCAL);
    return true;
}

void WordHighlightOverlay::destroy() {
    frameDriver_.reset();
    uninstallWatchHooks();
    watcher_.shutdown();
    renderer_.releaseAll();
    if (hwnd_) { DestroyWindow(hwnd_); hwnd_ = nullptr; }
    phase_ = AnimPhase::Hidden;
    alpha_ = 0.0f;
}

void WordHighlightOverlay::showWord(uint64_t requestId, const RectI& wordRect, uint32_t dpi,
                                    const RectI& monitorRect, const WordBackdropStyle& backdrop,
                                    const WordContentSignature& signature, const WordHighlightAnchor& anchor,
                                    float fadeInMs, bool armed, const std::vector<RectI>& extraWordRects) {
    if (!hwnd_) return;
    std::vector<RectI> allRects;
    allRects.reserve(1 + extraWordRects.size());
    if (!wordRect.empty()) allRects.push_back(wordRect);
    for (const auto& er : extraWordRects) {
        if (!er.empty()) allRects.push_back(er);
    }
    MultiStrokeLayout nextLayout = buildMultiStrokeLayout(allRects, monitorRect, dpi);
    if (!nextLayout.valid) { hideImmediate(); return; }

    frameDriver_.disarmDeadline(kDeadlinePostDismissHold);
    const bool sameRequestUpdate = (requestId != 0 && activeReqId_ == requestId &&
                                    phase_ != AnimPhase::Hidden && phase_ != AnimPhase::FadingOut);

    activeReqId_ = requestId;
    uint64_t sessionId = ++watchSessionId_;
    armed_ = sameRequestUpdate ? (armed_ || armed) : armed;
    contentLost_ = false;
    localFallbackMisses_ = 0;
    wordRect_ = wordRect;
    extraWordRects_ = extraWordRects;
    backdrop_ = backdrop;
    refSig_ = signature;
    anchor_ = anchor;
    layout_ = std::move(nextLayout);

    if (sameRequestUpdate) {
        if (phase_ == AnimPhase::PostDismissHold) phase_ = AnimPhase::Steady;
        if (alpha_ < 0.04f) alpha_ = 0.04f;
        if (sweepProgress_ < 0.04f) sweepProgress_ = 0.04f;
    } else {
        fadeInDurationMs_ = std::max(50.0f, std::min(2000.0f, fadeInMs));
        phase_ = AnimPhase::FadingIn;
        phaseStart_ = std::chrono::steady_clock::now();
        fadeStartAlpha_ = 0.0f;
        alpha_ = sweepProgress_ = 0.04f;
    }

    renderer_.rebuildGeometries(layout_);
    if (!renderer_.ensureReady(layout_.surfaceWidthPx, layout_.surfaceHeightPx)) return;

    frameDriver_.updateTargetMonitorAt({ layout_.surfaceLeftPx, layout_.surfaceTopPx });
    SetWindowPos(hwnd_, HWND_TOPMOST, layout_.surfaceLeftPx, layout_.surfaceTopPx,
                 layout_.surfaceWidthPx, layout_.surfaceHeightPx, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    renderFrame();
    if (phase_ == AnimPhase::FadingIn) frameDriver_.requestAnimation();

    if (anchor_.enableContentWatch) {
        installWatchHooks();
        if (!anchor_.disablePixelWatch && excludedFromCapture_ && signature.valid) {
            watcher_.startSession(sessionId, signature, anchor_);
        } else {
            watcher_.stopSession();
        }
    } else {
        stopContentWatch();
    }
}

bool WordHighlightOverlay::promoteOrAcknowledgeArmed(uint64_t requestId) {
    if (requestId == 0 || activeReqId_ != requestId) return false;
    armed_ = true;
    if (contentLost_ || phase_ == AnimPhase::Hidden || phase_ == AnimPhase::FadingOut) return true;
    if (phase_ == AnimPhase::PostDismissHold) {
        frameDriver_.disarmDeadline(kDeadlinePostDismissHold);
        phase_ = AnimPhase::Steady;
    }
    return true;
}

void WordHighlightOverlay::cancelUnarmed(uint64_t requestId) {
    if (phase_ == AnimPhase::Hidden || armed_ || (requestId != 0 && activeReqId_ != requestId)) return;
    ++watchSessionId_;
    frameDriver_.disarmDeadline(kDeadlinePostDismissHold);
    stopContentWatch();
    startFadeOut(100.0f);
}

void WordHighlightOverlay::onPopupDismissed(bool quickFade) {
    if (phase_ == AnimPhase::Hidden || phase_ == AnimPhase::FadingOut) return;
    if (quickFade) {
        ++watchSessionId_;
        frameDriver_.disarmDeadline(kDeadlinePostDismissHold);
        stopContentWatch();
        startFadeOut(110.0f);
        return;
    }
    phase_ = AnimPhase::PostDismissHold;
    phaseStart_ = std::chrono::steady_clock::now();
    postDismissHoldMs_ = 650.0f;
    if (alpha_ < 0.85f) { alpha_ = sweepProgress_ = 1.0f; renderFrame(); }
    frameDriver_.cancelAnimation();
    frameDriver_.armDeadlineAfter(kDeadlinePostDismissHold, 650ULL);
}

void WordHighlightOverlay::hideImmediate() {
    const bool wasVisible = (phase_ != AnimPhase::Hidden);
    ++watchSessionId_;
    frameDriver_.cancelAnimation();
    frameDriver_.disarmDeadline(kDeadlinePostDismissHold);
    stopContentWatch();
    phase_ = AnimPhase::Hidden;
    armed_ = false;
    alpha_ = sweepProgress_ = 0.0f;
    if (hwnd_) ShowWindow(hwnd_, SW_HIDE);
    renderer_.resetDeviceResources();
    if (wasVisible && onHidden_) onHidden_();
}

void WordHighlightOverlay::handleDisplayOrDpiChange() {
    hideImmediate();
}

void WordHighlightOverlay::finishAnimationsNow() {
    if (phase_ == AnimPhase::FadingIn) {
        alpha_ = sweepProgress_ = 1.0f;
        phase_ = AnimPhase::Steady;
        frameDriver_.cancelAnimation();
        renderFrame();
    } else if (phase_ == AnimPhase::FadingOut) {
        hideImmediate();
    }
}

bool WordHighlightOverlay::saveSnapshotPng(const std::wstring& path, uint32_t backdropRgb) const {
    return (phase_ != AnimPhase::Hidden) && renderer_.saveSnapshotPng(path, backdropRgb, alpha_);
}

bool WordHighlightOverlay::saveCompositeOnImagePng(const std::wstring& path, const CapturedImage& bgImg) const {
    return (phase_ != AnimPhase::Hidden) && renderer_.saveCompositeOnImagePng(path, layout_, bgImg, alpha_);
}

void CALLBACK WordHighlightOverlay::winEventHookProc(HWINEVENTHOOK, DWORD event, HWND hwnd,
                                                     LONG idObject, LONG, DWORD, DWORD) {
    if (idObject == OBJID_CURSOR || idObject == OBJID_CARET) return;
    if (gActiveWatchHighlightWnd) {
        gActiveWatchHighlightWnd->onWatchWinEvent(event, hwnd, idObject);
    }
}

void WordHighlightOverlay::installWatchHooks() {
    gActiveWatchHighlightWnd = this;
    if (!sysEventHook_) {
        sysEventHook_ = SetWinEventHook(
            EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_MINIMIZEEND, nullptr,
            &WordHighlightOverlay::winEventHookProc, 0, 0, WINEVENT_OUTOFCONTEXT);
    }
    if (!objEventHook_) {
        objEventHook_ = SetWinEventHook(
            EVENT_OBJECT_DESTROY, EVENT_OBJECT_VALUECHANGE, nullptr,
            &WordHighlightOverlay::winEventHookProc, 0, 0, WINEVENT_OUTOFCONTEXT);
    }
    auto& cs = platform::win32::cursorState();
    cs.highlightActivityQueued.store(false, std::memory_order_release);
    cs.highlightNotifyMsg.store(WM_APP_HIGHLIGHT_ACTIVITY, std::memory_order_release);
    cs.highlightNotifyHwnd.store(hwnd_, std::memory_order_release);
}

void WordHighlightOverlay::uninstallWatchHooks() {
    auto& cs = platform::win32::cursorState();
    if (cs.highlightNotifyHwnd.load(std::memory_order_relaxed) == hwnd_) {
        cs.highlightNotifyHwnd.store(nullptr, std::memory_order_release);
        cs.highlightActivityQueued.store(false, std::memory_order_release);
    }
    if (objEventHook_) { UnhookWinEvent(objEventHook_); objEventHook_ = nullptr; }
    if (sysEventHook_) { UnhookWinEvent(sysEventHook_); sysEventHook_ = nullptr; }
    if (gActiveWatchHighlightWnd == this) gActiveWatchHighlightWnd = nullptr;
}

void WordHighlightOverlay::stopContentWatch() {
    uninstallWatchHooks();
    watcher_.stopSession();
}

void WordHighlightOverlay::onWatchWinEvent(DWORD event, HWND hwnd, LONG idObject) {
    if (phase_ == AnimPhase::Hidden || phase_ == AnimPhase::FadingOut || !anchor_.enableContentWatch) {
        return;
    }
    if (hwnd == hwnd_) return;

    bool relevant = false;
    if (event == EVENT_SYSTEM_FOREGROUND ||
        event == EVENT_SYSTEM_MOVESIZESTART ||
        event == EVENT_SYSTEM_MOVESIZEEND ||
        event == EVENT_SYSTEM_MINIMIZESTART ||
        event == EVENT_SYSTEM_MINIMIZEEND ||
        event == EVENT_SYSTEM_SCROLLINGSTART ||
        event == EVENT_SYSTEM_SCROLLINGEND) {
        relevant = true;
    } else if (event == EVENT_OBJECT_DESTROY ||
               event == EVENT_OBJECT_SHOW ||
               event == EVENT_OBJECT_HIDE ||
               event == EVENT_OBJECT_REORDER ||
               event == EVENT_OBJECT_LOCATIONCHANGE) {
        relevant = (idObject == OBJID_WINDOW);
    } else if (event == EVENT_OBJECT_VALUECHANGE) {
        relevant = (idObject == OBJID_VSCROLL || idObject == OBJID_HSCROLL);
    }
    if (!relevant) return;
    if (hwnd && platform::win32::isHoverDictOverlayWindow(hwnd)) return;

    if (!checkStructuralAnchorIntact(anchor_, wordRect_)) {
        onContentLost(watchSessionId_);
        return;
    }
    watcher_.notifyActivity();
}

void WordHighlightOverlay::onInputActivityNotification() {
    platform::win32::cursorState().highlightActivityQueued.store(false, std::memory_order_release);
    if (phase_ == AnimPhase::Hidden || phase_ == AnimPhase::FadingOut || !anchor_.enableContentWatch) {
        return;
    }
    if (!checkStructuralAnchorIntact(anchor_, wordRect_)) {
        onContentLost(watchSessionId_);
        return;
    }
    watcher_.notifyActivity();
}

void WordHighlightOverlay::startFadeOut(float durationMs) {
    if (phase_ == AnimPhase::Hidden) return;
    frameDriver_.disarmDeadline(kDeadlinePostDismissHold);
    stopContentWatch();
    if (alpha_ <= 0.01f) { hideImmediate(); return; }
    phase_ = AnimPhase::FadingOut;
    phaseStart_ = std::chrono::steady_clock::now();
    fadeStartAlpha_ = alpha_;
    fadeOutDurationMs_ = std::max(50.0f, durationMs);
    frameDriver_.requestAnimation();
}

void WordHighlightOverlay::onContentLost(uint64_t sessionId) {
    if (sessionId != watchSessionId_ || phase_ == AnimPhase::Hidden) return;
    contentLost_ = true;
    ++watchSessionId_;
    frameDriver_.disarmDeadline(kDeadlinePostDismissHold);
    stopContentWatch();
    startFadeOut(120.0f);
}

void WordHighlightOverlay::sampleSameProcessFallbackOnUiThread(uint64_t sessionId) {
    HWND targetRoot = reinterpret_cast<HWND>(anchor_.targetRootHandle);
    if (sessionId != watchSessionId_ || phase_ == AnimPhase::Hidden ||
        !refSig_.valid || !targetRoot || !IsWindow(targetRoot)) return;

    CapturedImage patch;
    if (!captureWindowPatchPrintWindow(targetRoot, refSig_.sampleRect, patch) || !patch.valid()) return;
    WordContentSignature curSig = extractWordContentSignature(
        patch.bgra.data(), patch.width, patch.height, patch.screenX, patch.screenY, refSig_.sampleRect);
    if (!curSig.valid) return;

    auto match = evaluateWordContentMatch(refSig_, curSig);
    if (match.verdict == ContentMatchVerdict::Intact) localFallbackMisses_ = 0;
    else if (match.verdict == ContentMatchVerdict::Uncertain) ++localFallbackMisses_;
    else localFallbackMisses_ = 2;
    if (localFallbackMisses_ >= 2) onContentLost(sessionId);
}

bool WordHighlightOverlay::tickAnimation(const ui::FrameTime& ft) {
    if (phase_ == AnimPhase::Hidden) return false;
    const float elapsedMs = ft.elapsedMsSince(phaseStart_);
    if (phase_ == AnimPhase::FadingIn) {
        const float t = std::clamp(elapsedMs / fadeInDurationMs_, 0.0f, 1.0f);
        alpha_ = std::max(0.04f, easeOutCubic(t));
        sweepProgress_ = std::min(1.0f, easeOutQuad(std::min(1.0f, t * 1.08f)));
        if (t >= 1.0f) {
            alpha_ = sweepProgress_ = 1.0f;
            phase_ = AnimPhase::Steady;
            renderFrame();
            return false;
        }
        renderFrame();
        return true;
    }
    if (phase_ == AnimPhase::FadingOut) {
        const float t = std::clamp(elapsedMs / fadeOutDurationMs_, 0.0f, 1.0f);
        alpha_ = fadeStartAlpha_ * (1.0f - easeOutCubic(t));
        if (t >= 1.0f || alpha_ <= 0.005f) { hideImmediate(); return false; }
        renderFrame();
        return true;
    }
    return false;
}

void WordHighlightOverlay::renderFrame() {
    if (!hwnd_ || phase_ == AnimPhase::Hidden || !layout_.valid) return;
    renderer_.render(hwnd_, layout_, backdrop_, alpha_, phase_ == AnimPhase::FadingIn, sweepProgress_);
}

LRESULT WordHighlightOverlay::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_NCHITTEST:     return HTTRANSPARENT;
        case WM_TIMER:
            if (frameDriver_.handleTimer(
                    wParam,
                    [this](const ui::FrameTime& ft) { return tickAnimation(ft); },
                    [this](size_t slot) {
                        if (slot == kDeadlinePostDismissHold && phase_ == AnimPhase::PostDismissHold) {
                            startFadeOut(420.0f);
                        }
                    })) {
                return 0;
            }
            break;
        case WM_APP_HIGHLIGHT_VSYNC:
            frameDriver_.handleVsync([this](const ui::FrameTime& ft) { return tickAnimation(ft); });
            return 0;
        case WM_APP_HIGHLIGHT_ACTIVITY:     onInputActivityNotification(); return 0;
        case WM_APP_HIGHLIGHT_CONTENT_LOST: onContentLost(static_cast<uint64_t>(wParam)); return 0;
        case WM_APP_HIGHLIGHT_SAMPLE_LOCAL: sampleSameProcessFallbackOnUiThread(static_cast<uint64_t>(wParam)); return 0;
        default: break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace hoverdict
