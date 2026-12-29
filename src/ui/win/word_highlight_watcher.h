#pragma once

#include "capture/win/screen_capture_win.h"
#include "common/types.h"
#include "platform/display.h"
#include "ui/word_highlight_core.h"

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

namespace hoverdict {

bool checkStructuralAnchorIntact(const WordHighlightAnchor& anchor, const RectI& wordRect);
bool captureWindowPatchPrintWindow(HWND targetRootHwnd, const RectI& sampleRect, CapturedImage& outPatch);

// Persistent Tier-2 background content-loss watcher (0% CPU and 0 GDI handles when idle).
class WordContentWatcher {
public:
    ~WordContentWatcher() { shutdown(); }

    void startThread(HWND notifyHwnd, ScreenCapture* capture,
                     UINT msgContentLost, UINT msgSampleLocal);
    void shutdown();
    void startSession(uint64_t sessionId, const WordContentSignature& sig,
                      const WordHighlightAnchor& anchor);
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
    WatchJob job_{};
    std::thread thread_;
};

} // namespace hoverdict
