#pragma once

#include "app/app_types.h"
#include "capture/screen_capture.h"
#include "common/latest_worker.h"
#include "dict/dict_manager.h"
#include "ocr/winrt_ocr.h"
#include "ui/popup_window.h"
#include "ui/word_highlight_overlay.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>

namespace hoverdict {

// Orchestrates hover capture -> OCR -> offline dict -> speculative prefetch -> AI explanation -> popup/highlight.
class LookupOrchestrator {
public:
    struct Deps {
        ScreenCapture* capture = nullptr;
        WinrtOcrEngine* ocr = nullptr;
        DictManager* dictMgr = nullptr;
        PopupWindow* popup = nullptr;
        WordHighlightOverlay* wordHighlight = nullptr;
        const AppConfig* cfg = nullptr;
        std::function<void(UiEvent)> postUiEvent;
    };

    void attach(Deps deps) { deps_ = std::move(deps); }
    void start();
    void stop();

    void cancelActive();
    void beginPrefetchAt(int cursorX, int cursorY);
    void cancelPrefetch();
    void onHoldTriggeredAt(int cursorX, int cursorY);
    void onPopupDismissed(bool isEscape);

    void handleOfflineReady(std::unique_ptr<OfflinePayload> off);
    void handleLookupMissed(uint64_t reqId, bool captureFailed);
    void handleAiResult(std::unique_ptr<AiPayload> ai);
    void handleAiDone(uint64_t reqId, bool hideIfBlank);

    void triggerPreviewCard(std::function<void(BoundedTaskWorker::Task)> enqueueBg);

private:
    struct LookupJob {
        uint64_t reqId = 0;
        int cursorX = 0;
        int cursorY = 0;
        AppConfig cfgSnap;
        std::shared_ptr<std::atomic<bool>> cancelFlag;
    };

    void resetPrefetchState(bool armed);
    uint64_t startLookupAt(int cursorX, int cursorY);
    void executeLookupJob(const LookupJob& job);
    void presentOfflinePayload(const OfflinePayload& p);
    void applyAiPayload(const AiPayload& p);

    Deps deps_;
    LatestSlotWorker<LookupJob> worker_;

    std::atomic<uint64_t> currentReqId_{ 0 };
    std::mutex cancelMu_;
    std::shared_ptr<std::atomic<bool>> activeCancel_;

    uint64_t prefetchReqId_ = 0;
    std::chrono::steady_clock::time_point prefetchStartTime_{};
    int prefetchCursorX_ = 0;
    int prefetchCursorY_ = 0;
    bool prefetchMissed_ = false;
    bool prefetchCaptureFailed_ = false;
    bool uiArmed_ = false;
    std::unique_ptr<OfflinePayload> bufferedOffline_;
    std::unique_ptr<AiPayload> bufferedAi_;
    bool bufferedAiDone_ = false;
    bool bufferedAiDoneHideIfBlank_ = false;
};

} // namespace hoverdict
