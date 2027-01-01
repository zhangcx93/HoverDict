#pragma once

#include "app/ui_presenters.h"
#include "capture/win/screen_capture_win.h"
#include "common/types.h"
#include "platform/win/win32_window_utils.h"
#include "ui/word_highlight_core.h"
#include "ui/win/word_highlight_renderer.h"
#include "ui/win/word_highlight_watcher.h"

#include <windows.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

namespace hoverdict {

// Click-through, capture-excluded layered Direct2D overlay drawing a natural highlighter
// stroke over the picked word, auto-removing itself when underlying screen content changes.
class WordHighlightOverlay final : public IWordHighlightPresenter {
public:
    WordHighlightOverlay();
    ~WordHighlightOverlay() override;

    WordHighlightOverlay(const WordHighlightOverlay&) = delete;
    WordHighlightOverlay& operator=(const WordHighlightOverlay&) = delete;

    bool create(HINSTANCE hInst, ScreenCapture* capture = nullptr);
    void destroy();
    void setHiddenCallback(std::function<void()> cb) { onHidden_ = std::move(cb); }

    void showWord(uint64_t requestId,
                  const RectI& wordRect,
                  uint32_t dpi,
                  const RectI& monitorRect,
                  const WordBackdropStyle& backdrop,
                  const WordContentSignature& signature,
                  const WordHighlightAnchor& anchor,
                  float fadeInMs,
                  bool armed,
                  const std::vector<RectI>& extraWordRects = {}) override;

    bool promoteOrAcknowledgeArmed(uint64_t requestId) override;
    void cancelUnarmed(uint64_t requestId = 0) override;
    void onPopupDismissed(bool quickFade) override;
    void hideImmediate() override;
    void handleDisplayOrDpiChange();

    // Inspection & QA helpers
    bool isVisible() const override { return phase_ != AnimPhase::Hidden; }
    bool isArmed() const { return armed_; }
    bool isExcludedFromCapture() const { return excludedFromCapture_; }
    bool wasContentLost() const { return contentLost_; }
    float currentAlpha() const { return alpha_; }
    RectI activeWordRectForQa() const { return wordRect_; }
    const std::vector<RectI>& activeExtraWordRectsForQa() const { return extraWordRects_; }
    uint64_t activeRequestId() const override { return activeReqId_; }
    HWND hwnd() const { return hwnd_; }
    void finishAnimationsNow();
    bool saveSnapshotPng(const std::wstring& path, uint32_t backdropRgb = 0x181C26) const;
    bool saveCompositeOnImagePng(const std::wstring& path, const CapturedImage& bgImg) const;

private:
    enum class AnimPhase : uint8_t { Hidden = 0, FadingIn, Steady, PostDismissHold, FadingOut };

    static constexpr UINT_PTR kAnimTimerId            = 3101;
    static constexpr UINT_PTR kPostDismissHoldTimerId = 3102;
    static constexpr UINT WM_APP_HIGHLIGHT_CONTENT_LOST = WM_APP + 160;
    static constexpr UINT WM_APP_HIGHLIGHT_SAMPLE_LOCAL = WM_APP + 161;
    static constexpr UINT WM_APP_HIGHLIGHT_VSYNC        = WM_APP + 162;
    static constexpr UINT WM_APP_HIGHLIGHT_ACTIVITY     = WM_APP + 163;

    static void CALLBACK winEventHookProc(HWINEVENTHOOK hHook, DWORD event, HWND hwnd,
                                          LONG idObject, LONG idChild, DWORD dwEventThread, DWORD dwmsEventTime);

    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    void startAnimTimer();
    void stopAnimTimer();
    void armPostDismissHoldTimer();
    void stopPostDismissHoldTimer();
    void installWatchHooks();
    void uninstallWatchHooks();
    void stopContentWatch();
    void onWatchWinEvent(DWORD event, HWND hwnd, LONG idObject);
    void onInputActivityNotification();
    void tickAnimation();
    void startFadeOut(float durationMs);
    void onContentLost(uint64_t sessionId);
    void sampleSameProcessFallbackOnUiThread(uint64_t sessionId);
    void renderFrame();

    HWND hwnd_ = nullptr;
    bool excludedFromCapture_ = false;
    uint64_t activeReqId_ = 0;
    uint64_t watchSessionId_ = 0;
    bool armed_ = false;
    bool contentLost_ = false;
    int localFallbackMisses_ = 0;

    RectI wordRect_{};
    std::vector<RectI> extraWordRects_;
    WordBackdropStyle backdrop_{};
    WordContentSignature refSig_{};
    WordHighlightAnchor anchor_{};
    MultiStrokeLayout layout_{};

    AnimPhase phase_ = AnimPhase::Hidden;
    std::chrono::steady_clock::time_point phaseStart_;
    float fadeInDurationMs_ = 160.0f;
    float fadeOutDurationMs_ = 120.0f;
    float postDismissHoldMs_ = 650.0f;
    float fadeStartAlpha_ = 0.0f;
    float alpha_ = 0.0f;
    float sweepProgress_ = 0.0f;
    bool animTimerRunning_ = false;
    bool postDismissTimerRunning_ = false;
    HWINEVENTHOOK sysEventHook_ = nullptr;
    HWINEVENTHOOK objEventHook_ = nullptr;

    WordHighlightRenderer renderer_;
    WordContentWatcher watcher_;
    platform::win32::VsyncFramePacer vsyncPacer_;
    bool vsyncReady_ = false;
    std::function<void()> onHidden_;
};

} // namespace hoverdict
