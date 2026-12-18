#pragma once

#include "app/app_types.h"
#include "app/ui_presenters.h"
#include "capture/screen_capture.h"
#include "common/latest_worker.h"
#include "dict/dict_manager.h"
#include "ocr/cjk_glyph_matcher.h"
#include "ocr/ocr_engine.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace hoverdict {

// Orchestrates hover capture -> OCR -> offline dict -> speculative prefetch -> AI explanation -> popup/highlight.
class LookupOrchestrator {
public:
    struct Deps {
        IScreenCapture* capture = nullptr;
        IOcrEngine* ocr = nullptr;
        CjkGlyphMatcher* cjkGlyphMatcher = nullptr;
        DictManager* dictMgr = nullptr;
        IPopupPresenter* popup = nullptr;
        IWordHighlightPresenter* wordHighlight = nullptr;
        const AppConfig* cfg = nullptr;
        std::function<void(UiEvent)> postUiEvent;
        std::function<void(uint64_t reqId, const OcrHit& hit, const DictEntry& entry)> onHistoryOffline;
        std::function<void(uint64_t reqId, const AiExplainResult& ai, const DictEntry* correctedDict)> onHistoryAi;
        std::function<void(uint64_t reqId, const std::vector<WordAlignment>& alignments)> onHistoryAlignments;
        std::function<bool()> isLocalAiStandby;
        std::function<bool(const AppConfig& cfg, const std::atomic<bool>* cancelFlag,
                           std::shared_ptr<void>& outGuard, std::string& outError)> prepareLocalAi;
        std::function<bool(int cursorX, int cursorY, OcrHit& outHit)> resolveDirectHit;
        std::function<void(bool frozen)> onCaptionHoverFreeze;
    };

    void attach(Deps deps) { deps_ = std::move(deps); }
    void start();
    void stop();

    void cancelActive();
    void beginPrefetchAt(int cursorX, int cursorY);
    void cancelPrefetch();
    void onHoldTriggeredAt(int cursorX, int cursorY);
    void startParagraphTranslate(const RectI& regionRect);
    void onPopupDismissed(bool isEscape);
    void notifyPopupHidden();

    void handleOfflineReady(std::unique_ptr<OfflinePayload> off);
    void handleLookupMissed(uint64_t reqId, bool captureFailed);
    void handleAiResult(std::unique_ptr<AiPayload> ai);
    void handleAiAlignments(uint64_t reqId, std::vector<WordAlignment> alignments);
    void handleAiDone(uint64_t reqId, bool hideIfBlank, const std::string& errorMessage = "");
    void handleParagraphStarted(std::unique_ptr<ParagraphStartPayload> payload);
    void handleParagraphChunk(uint64_t reqId, const std::string& deltaUtf8);
    void handleParagraphDone(uint64_t reqId, bool ok, const std::string& providerLabel, const std::string& errorMessage);

private:
    struct AiGate {
        std::mutex mu;
        std::condition_variable cv;
        bool released = false;
        bool cancelled = false;

        void release() {
            {
                std::lock_guard<std::mutex> lock(mu);
                released = true;
            }
            cv.notify_all();
        }
        void cancel() {
            {
                std::lock_guard<std::mutex> lock(mu);
                cancelled = true;
            }
            cv.notify_all();
        }
        bool waitUntilReleasedOrCancelled(const std::atomic<bool>& cancelFlag) {
            std::unique_lock<std::mutex> lock(mu);
            cv.wait(lock, [&]() {
                return released || cancelled || cancelFlag.load(std::memory_order_acquire);
            });
            return released && !cancelled && !cancelFlag.load(std::memory_order_acquire);
        }
    };

    struct LookupJob {
        uint64_t reqId = 0;
        bool isParagraphRegion = false;
        int cursorX = 0;
        int cursorY = 0;
        RectI regionRect{};
        AppConfig cfgSnap;
        std::shared_ptr<std::atomic<bool>> cancelFlag;
        std::shared_ptr<AiGate> aiGate; // Non-null for CloudApi prefetch: waits for hold confirm before calling API
        bool hasDirectHit = false;
        OcrHit directHit{};
    };

    void setCaptionHoverFrozen(bool frozen);
    void resetPrefetchState(bool armed);
    void releaseActiveAiGate();
    uint64_t submitJob(bool isParagraphRegion, int cursorX, int cursorY, const RectI& regionRect, bool deferCloudAi);
    bool probeVisionCapability(const AppConfig& cfgSnap, bool aiEnabled, const std::atomic<bool>* cancelFlag);
    void publishAiAndAlignments(uint64_t reqId, const AppConfig& cfgSnap, bool runPhase2Align,
                                std::unique_ptr<AiPayload> aip, AiExplainResult&& aiRes,
                                const std::function<DictEntry(const std::string&)>& dictLookupFn,
                                const std::atomic<bool>* cancelFlag);
    void executeLookupJob(const LookupJob& job);
    void executeParagraphJob(const LookupJob& job);
    void presentOfflinePayload(const OfflinePayload& p);
    void applyAiPayload(const AiPayload& p);

    Deps deps_;
    LatestSlotWorker<LookupJob> worker_;

    std::atomic<uint64_t> currentReqId_{ 0 };
    std::mutex cancelMu_;
    std::shared_ptr<std::atomic<bool>> activeCancel_;
    std::shared_ptr<AiGate> activeAiGate_;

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
    std::string bufferedAiDoneError_;
    bool captionHoverFrozen_ = false;
};

} // namespace hoverdict
