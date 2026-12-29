#pragma once

#include "capture/win/screen_capture_win.h"
#include "common/types.h"
#include "platform/display.h"
#include "ui/word_highlight_core.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

namespace hoverdict {

bool checkStructuralAnchorIntact(const WordHighlightAnchor& anchor, const RectI& wordRect);
bool captureWindowPatchPrintWindow(HWND targetRootHwnd, const RectI& sampleRect, CapturedImage& outPatch);

// Event-driven Tier-2 background content-loss watcher: verifies pixel content over a concise
// 1,200ms active window on session start or input/scroll/window activity, then parks at 0.0 Hz
// (0% CPU and 0 GDI handles) while stationary.
class WordContentWatcher {
public:
    static constexpr int kActiveWindowMs = 1200;
    static constexpr int kActiveSampleIntervalMs = 100;

    ~WordContentWatcher() { shutdown(); }

    void startThread(HWND notifyHwnd, ScreenCapture* capture,
                     UINT msgContentLost, UINT msgSampleLocal);
    void shutdown();
    void startSession(uint64_t sessionId, const WordContentSignature& sig,
                      const WordHighlightAnchor& anchor);
    void notifyActivity();
    void stopSession();

private:
    struct WatchJob {
        bool active = false;
        uint64_t sessionId = 0;
        WordContentSignature refSig;
        HWND targetRootHwnd = nullptr;
        bool isFullscreenApp = false;
        bool preferDxgi = false;
    };

    void workerLoop();

    HWND notifyHwnd_ = nullptr;
    ScreenCapture* capture_ = nullptr;
    UINT msgContentLost_ = 0;
    UINT msgSampleLocal_ = 0;

    std::atomic<bool> shutdown_{ false };
    std::mutex mu_;
    std::condition_variable cv_;
    bool started_ = false;
    bool workerActive_ = false;
    uint64_t activityGen_ = 0;
    std::chrono::steady_clock::time_point activeUntil_{};
    WatchJob job_{};
    std::thread thread_;
};

} // namespace hoverdict
