#pragma once

#include "capture/screen_capture.h"
#include "common/types.h"
#include "ui/word_highlight_core.h"

#include <windows.h>
#include <d2d1.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

namespace hoverdict {

// Structural Win32 anchor captured alongside the word so Tier-1 monitoring can detect
// window close, minimize, virtual-desktop cloak, move, resize, Alt-Tab, or z-order occlusion
// in ~0.02ms with zero pixel copies.
struct WordHighlightAnchor {
    HWND targetRootHwnd = nullptr;
    RECT initialWindowRect{};
    bool hasInitialWindowRect = false;
    bool isFullscreenApp = false;
    HWND initialForegroundHwnd = nullptr;
    bool preferDxgiWatch = false;
    bool enableContentWatch = true;
};

// Captures structural anchor metadata for `wordRect` (thread-safe read-only Win32 queries;
// safe to invoke on the lookup worker right after OCR finishes).
WordHighlightAnchor captureWordHighlightAnchor(const CapturedImage& capInfo, const RectI& wordRect);

// Click-through, capture-excluded layered Direct2D overlay that draws a soft translucent
// natural-stroke highlighter directly over the picked word, smoothly fades & sweeps in during
// the hold-wait window, and automatically removes itself whenever the underlying word content
// moves, scrolls, changes, or disappears (e.g. games, videos, scrolling docs, window moves).
class WordHighlightOverlay {
public:
    WordHighlightOverlay();
    ~WordHighlightOverlay();

    WordHighlightOverlay(const WordHighlightOverlay&) = delete;
    WordHighlightOverlay& operator=(const WordHighlightOverlay&) = delete;

    bool create(HINSTANCE hInst, ScreenCapture* capture = nullptr);
    void destroy();

    // Displays (and starts smooth left-to-right fade-in of) the natural highlight stroke over `wordRect`.
    void showWord(uint64_t requestId,
                  const RectI& wordRect,
                  uint32_t dpi,
                  const RectI& monitorRect,
                  const WordBackdropStyle& backdrop,
                  const WordContentSignature& signature,
                  const WordHighlightAnchor& anchor,
                  float fadeInMs,
                  bool armed);

    // Promotes an already-fading/visible prefetch highlight for `requestId` to armed state
    // without restarting or flickering its animation. Returns true if `requestId` is already
    // represented (either still active or already auto-removed due to content loss during hold).
    bool promoteOrAcknowledgeArmed(uint64_t requestId);

    // Smoothly fades out an un-armed prefetch highlight when the user cancels the hold early.
    void cancelUnarmed(uint64_t requestId = 0);

    // Called when the dictionary popup is dismissed by user interaction:
    // - quickFade == true (Esc): immediate brisk fade-out
    // - quickFade == false (auto-leave / click outside): brief reading-reacquisition hold
    //   while content-loss watching stays active, followed by a gentle dissolve.
    void onPopupDismissed(bool quickFade);

    void hideImmediate();
    void handleDisplayOrDpiChange();

    // Inspection & QA helpers
    bool isVisible() const { return phase_ != AnimPhase::Hidden; }
    bool isArmed() const { return armed_; }
    bool isExcludedFromCapture() const { return excludedFromCapture_; }
    bool wasContentLost() const { return contentLost_; }
    float currentAlpha() const { return alpha_; }
    uint64_t activeRequestId() const { return activeReqId_; }
    RectI highlightedWordRect() const { return wordRect_; }
    HWND hwnd() const { return hwnd_; }
    void finishAnimationsNow();
    bool saveSnapshotPng(const std::wstring& path, uint32_t backdropRgb = 0x181C26) const;
    bool saveCompositeOnImagePng(const std::wstring& path, const CapturedImage& bgImg) const;

private:
    enum class AnimPhase : uint8_t {
        Hidden = 0,
        FadingIn,
        Steady,
        PostDismissHold,
        FadingOut
    };

    struct WatchJob {
        bool active = false;
        uint64_t sessionId = 0;
        WordContentSignature refSig;
        HWND targetRootHwnd = nullptr;
        bool isFullscreenApp = false;
        bool preferDxgi = false;
    };

    static constexpr UINT_PTR kAnimTimerId  = 3101;
    static constexpr UINT_PTR kWatchTimerId = 3102;
    static constexpr UINT WM_APP_HIGHLIGHT_CONTENT_LOST = WM_APP + 160;
    static constexpr UINT WM_APP_HIGHLIGHT_SAMPLE_LOCAL = WM_APP + 161;

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool initDeviceResources();
    bool ensureRenderSurface(int widthPx, int heightPx);
    void releaseRenderSurface();
    void rebuildStrokeGeometries();

    void startAnimTimer();
    void stopAnimTimer();
    void startWatchTimer();
    void stopWatchTimer();
    void tickAnimation();
    void tickStructuralWatch();
    void startFadeOut(float durationMs);
    void onContentLost(uint64_t sessionId);
    void sampleSameProcessFallbackOnUiThread(uint64_t sessionId);
    bool checkStructuralIntact() const;
    void renderFrame(bool isRetry = false);

    // Persistent Tier-2 background content-loss watcher (0% CPU when idle)
    void startBgWatch(uint64_t sessionId, const WordContentSignature& sig, const WordHighlightAnchor& anchor);
    void stopBgWatch();
    void watchWorkerLoop();

    HWND hwnd_ = nullptr;
    ScreenCapture* capture_ = nullptr;
    bool excludedFromCapture_ = false;

    uint64_t activeReqId_ = 0;
    uint64_t watchSessionId_ = 0;
    bool armed_ = false;
    bool contentLost_ = false;
    int localFallbackMisses_ = 0;
    RectI wordRect_{};
    WordBackdropStyle backdrop_{};
    WordContentSignature refSig_{};
    WordHighlightAnchor anchor_{};
    NaturalStrokeSpec spec_{};

    AnimPhase phase_ = AnimPhase::Hidden;
    std::chrono::steady_clock::time_point phaseStart_;
    float fadeInDurationMs_ = 160.0f;
    float fadeOutDurationMs_ = 120.0f;
    float postDismissHoldMs_ = 650.0f;
    float fadeStartAlpha_ = 0.0f;
    float alpha_ = 0.0f;
    float sweepProgress_ = 0.0f;
    bool animTimerRunning_ = false;
    bool watchTimerRunning_ = false;

    // Software Direct2D + cached DIB surface (zero GPU/DWM contention, zero leaks)
    Microsoft::WRL::ComPtr<ID2D1Factory> d2dFactory_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> dcRT_;
    Microsoft::WRL::ComPtr<ID2D1Layer> sweepLayer_;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> strokeBodyGeo_;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> strokeOuterGeo_;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> underlineRibbonGeo_;

    int surfW_ = 0;
    int surfH_ = 0;
    HDC memDC_ = nullptr;
    HBITMAP dibBmp_ = nullptr;
    HGDIOBJ oldBmp_ = nullptr;

    // Background content watcher thread state
    std::atomic<bool> watchShutdown_{ false };
    std::mutex watchMu_;
    std::condition_variable watchCv_;
    WatchJob watchJob_{};
    std::thread watchThread_;
};

} // namespace hoverdict

