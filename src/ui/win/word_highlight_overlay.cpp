#include "ui/win/word_highlight_overlay.h"
#include "ui/win/d2d_surface.h"
#include "ui/popup_layout.h"
#include "common/log.h"

#include <algorithm>

namespace hoverdict {

namespace {

constexpr wchar_t kWordHighlightClassName[] = L"HoverDict_WordHighlightWnd";
constexpr DWORD kWdaExcludeFromCapture = 0x00000011u;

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

    vsyncReady_ = vsyncPacer_.start(hwnd_, WM_APP_HIGHLIGHT_VSYNC);
    watcher_.startThread(hwnd_, capture, WM_APP_HIGHLIGHT_CONTENT_LOST, WM_APP_HIGHLIGHT_SAMPLE_LOCAL);
    return true;
}

void WordHighlightOverlay::destroy() {
    stopAnimTimer();
    vsyncPacer_.shutdown();
    vsyncReady_ = false;
    stopWatchTimer();
    watcher_.shutdown();
    renderer_.releaseAll();
    if (hwnd_) { DestroyWindow(hwnd_); hwnd_ = nullptr; }
    phase_ = AnimPhase::Hidden;
    alpha_ = 0.0f;
}

void WordHighlightOverlay::showWord(uint64_t requestId, const RectI& wordRect, uint32_t dpi,
                                    const RectI& monitorRect, const WordBackdropStyle& backdrop,
                                    const WordContentSignature& signature, const WordHighlightAnchor& anchor,
                                    float fadeInMs, bool armed) {
    if (!hwnd_) return;
    NaturalStrokeSpec nextSpec = buildNaturalStrokeSpec(wordRect, monitorRect, dpi);
    if (!nextSpec.valid) { hideImmediate(); return; }

    const bool sameRequestUpdate = (requestId != 0 && activeReqId_ == requestId &&
                                    phase_ != AnimPhase::Hidden && phase_ != AnimPhase::FadingOut);

    activeReqId_ = requestId;
    uint64_t sessionId = ++watchSessionId_;
    armed_ = sameRequestUpdate ? (armed_ || armed) : armed;
    contentLost_ = false;
    localFallbackMisses_ = 0;
    wordRect_ = wordRect;
    backdrop_ = backdrop;
    refSig_ = signature;
    anchor_ = anchor;
    spec_ = nextSpec;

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

    renderer_.rebuildGeometries(spec_);
    if (!renderer_.ensureReady(spec_.surfaceWidthPx, spec_.surfaceHeightPx)) return;

    vsyncPacer_.updateTargetMonitorAt({ spec_.surfaceLeftPx, spec_.surfaceTopPx });
    SetWindowPos(hwnd_, HWND_TOPMOST, spec_.surfaceLeftPx, spec_.surfaceTopPx,
                 spec_.surfaceWidthPx, spec_.surfaceHeightPx, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    renderFrame();
    if (phase_ == AnimPhase::FadingIn) startAnimTimer();

    if (anchor_.enableContentWatch) {
        startWatchTimer();
        if (!anchor_.disablePixelWatch && excludedFromCapture_ && signature.valid) {
            watcher_.startSession(sessionId, signature, anchor_);
        } else {
            watcher_.stopSession();
        }
    } else {
        stopWatchTimer();
        watcher_.stopSession();
    }
}

bool WordHighlightOverlay::promoteOrAcknowledgeArmed(uint64_t requestId) {
    if (requestId == 0 || activeReqId_ != requestId) return false;
    armed_ = true;
    if (contentLost_ || phase_ == AnimPhase::Hidden || phase_ == AnimPhase::FadingOut) return true;
    if (phase_ == AnimPhase::PostDismissHold) phase_ = AnimPhase::Steady;
    return true;
}

void WordHighlightOverlay::cancelUnarmed(uint64_t requestId) {
    if (phase_ == AnimPhase::Hidden || armed_ || (requestId != 0 && activeReqId_ != requestId)) return;
    ++watchSessionId_;
    watcher_.stopSession();
    stopWatchTimer();
    startFadeOut(100.0f);
}

void WordHighlightOverlay::onPopupDismissed(bool quickFade) {
    if (phase_ == AnimPhase::Hidden || phase_ == AnimPhase::FadingOut) return;
    if (quickFade) {
        ++watchSessionId_;
        watcher_.stopSession();
        stopWatchTimer();
        startFadeOut(110.0f);
        return;
    }
    phase_ = AnimPhase::PostDismissHold;
    phaseStart_ = std::chrono::steady_clock::now();
    postDismissHoldMs_ = 650.0f;
    if (alpha_ < 0.85f) { alpha_ = sweepProgress_ = 1.0f; renderFrame(); }
    stopAnimTimer();
    startWatchTimer();
}

void WordHighlightOverlay::hideImmediate() {
    const bool wasVisible = (phase_ != AnimPhase::Hidden);
    ++watchSessionId_;
    stopAnimTimer();
    stopWatchTimer();
    watcher_.stopSession();
    phase_ = AnimPhase::Hidden;
    armed_ = false;
    alpha_ = sweepProgress_ = 0.0f;
    if (hwnd_) ShowWindow(hwnd_, SW_HIDE);
    if (wasVisible && onHidden_) onHidden_();
}

void WordHighlightOverlay::handleDisplayOrDpiChange() {
    hideImmediate();
    renderer_.resetDeviceResources();
}

void WordHighlightOverlay::finishAnimationsNow() {
    if (phase_ == AnimPhase::FadingIn) {
        alpha_ = sweepProgress_ = 1.0f;
        phase_ = AnimPhase::Steady;
        stopAnimTimer();
        renderFrame();
    } else if (phase_ == AnimPhase::FadingOut) {
        hideImmediate();
    }
}

bool WordHighlightOverlay::saveSnapshotPng(const std::wstring& path, uint32_t backdropRgb) const {
    return (phase_ != AnimPhase::Hidden) && renderer_.saveSnapshotPng(path, backdropRgb, alpha_);
}

bool WordHighlightOverlay::saveCompositeOnImagePng(const std::wstring& path, const CapturedImage& bgImg) const {
    return (phase_ != AnimPhase::Hidden) && renderer_.saveCompositeOnImagePng(path, spec_, bgImg, alpha_);
}

void WordHighlightOverlay::startAnimTimer() {
    if (!animTimerRunning_ && hwnd_) {
        if (vsyncReady_) {
            vsyncPacer_.setActive(true);
        } else {
            const UINT fbMs = static_cast<UINT>(std::max(1, 1000 / std::max(30, vsyncPacer_.refreshHz())));
            SetTimer(hwnd_, kAnimTimerId, fbMs, nullptr);
        }
        animTimerRunning_ = true;
    }
}
void WordHighlightOverlay::stopAnimTimer() {
    if (animTimerRunning_ && hwnd_) {
        if (vsyncReady_) {
            vsyncPacer_.setActive(false);
        } else {
            KillTimer(hwnd_, kAnimTimerId);
        }
        animTimerRunning_ = false;
    }
}
void WordHighlightOverlay::startWatchTimer() {
    if (!watchTimerRunning_ && hwnd_) { SetTimer(hwnd_, kWatchTimerId, 75, nullptr); watchTimerRunning_ = true; }
}
void WordHighlightOverlay::stopWatchTimer() {
    if (watchTimerRunning_ && hwnd_) { KillTimer(hwnd_, kWatchTimerId); watchTimerRunning_ = false; }
}

void WordHighlightOverlay::startFadeOut(float durationMs) {
    if (phase_ == AnimPhase::Hidden) return;
    if (alpha_ <= 0.01f) { hideImmediate(); return; }
    phase_ = AnimPhase::FadingOut;
    phaseStart_ = std::chrono::steady_clock::now();
    fadeStartAlpha_ = alpha_;
    fadeOutDurationMs_ = std::max(50.0f, durationMs);
    startAnimTimer();
}

void WordHighlightOverlay::onContentLost(uint64_t sessionId) {
    if (sessionId != watchSessionId_ || phase_ == AnimPhase::Hidden) return;
    contentLost_ = true;
    ++watchSessionId_;
    watcher_.stopSession();
    stopWatchTimer();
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

void WordHighlightOverlay::tickStructuralWatch() {
    if (phase_ == AnimPhase::Hidden) { stopWatchTimer(); return; }
    if (anchor_.enableContentWatch && !checkStructuralAnchorIntact(anchor_, wordRect_)) {
        onContentLost(watchSessionId_);
        return;
    }
    if (phase_ == AnimPhase::PostDismissHold) {
        float elapsedMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - phaseStart_).count();
        if (elapsedMs >= postDismissHoldMs_) startFadeOut(420.0f);
    }
}

void WordHighlightOverlay::tickAnimation() {
    if (phase_ == AnimPhase::Hidden) { stopAnimTimer(); return; }
    float elapsedMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - phaseStart_).count();
    if (phase_ == AnimPhase::FadingIn) {
        float t = std::max(0.0f, std::min(1.0f, elapsedMs / fadeInDurationMs_));
        alpha_ = std::max(0.04f, easeOutCubic(t));
        sweepProgress_ = std::min(1.0f, easeOutQuad(std::min(1.0f, t * 1.08f)));
        renderFrame();
        if (t >= 1.0f) {
            alpha_ = sweepProgress_ = 1.0f;
            phase_ = AnimPhase::Steady;
            renderFrame();
            stopAnimTimer();
        }
        return;
    }
    if (phase_ == AnimPhase::FadingOut) {
        float t = std::max(0.0f, std::min(1.0f, elapsedMs / fadeOutDurationMs_));
        alpha_ = fadeStartAlpha_ * (1.0f - easeOutCubic(t));
        if (t >= 1.0f || alpha_ <= 0.005f) { hideImmediate(); return; }
        renderFrame();
        return;
    }
    stopAnimTimer();
}

void WordHighlightOverlay::renderFrame() {
    if (!hwnd_ || phase_ == AnimPhase::Hidden || !spec_.valid) return;
    renderer_.render(hwnd_, spec_, backdrop_, alpha_, phase_ == AnimPhase::FadingIn, sweepProgress_);
}

LRESULT WordHighlightOverlay::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_NCHITTEST:     return HTTRANSPARENT;
        case WM_TIMER:
            if (wParam == kAnimTimerId)  { tickAnimation(); return 0; }
            if (wParam == kWatchTimerId) { tickStructuralWatch(); return 0; }
            break;
        case WM_APP_HIGHLIGHT_VSYNC: {
            platform::win32::VsyncFramePacer::ScopedTickAck ack(vsyncPacer_);
            tickAnimation();
            return 0;
        }
        case WM_APP_HIGHLIGHT_CONTENT_LOST: onContentLost(static_cast<uint64_t>(wParam)); return 0;
        case WM_APP_HIGHLIGHT_SAMPLE_LOCAL: sampleSameProcessFallbackOnUiThread(static_cast<uint64_t>(wParam)); return 0;
        default: break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace hoverdict
