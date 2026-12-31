#pragma once

#include "ai/model_manager.h"
#include "caption/caption_client.h"
#include "caption/caption_context.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_stage2_coordinator.h"
#include "caption/caption_translator.h"
#include "caption/caption_types.h"
#include "caption/vad_chunker.h"
#include "common/types.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hoverdict {

bool isLocalFallbackCaptionRoute(CaptionRouteKind k);
void applyForcedRestCaptionFallback(ResolvedCaptionRoute& route);
std::string formatDefaultCaptionListeningStatus(const AppConfig& cfg, AudioCaptureSource src, bool isPaused);

void reconcileCompletedFallbackChunk(CaptionReconciler& reconciler,
                                     uint64_t segId,
                                     bool isCont,
                                     bool extendingExisting,
                                     CaptionDisplayMode dispMode,
                                     const ResolvedCaptionRoute& route,
                                     const CaptionTurnOutcome& res,
                                     uint64_t nowMs,
                                     std::vector<RealtimeSegmentAction>& outAsyncTransActions,
                                     bool& outNotifyContext,
                                     const std::string& glossary = {},
                                     const std::string& targetLanguage = {});

// Decoupled VAD + coalescing audio chunk queue + dual REST / local-omni worker pool.
class CaptionFallbackPipeline {
public:
    static constexpr size_t kMaxQueuedChunks = 4;
    static constexpr size_t kMaxCoalescedSamples = (kCaptionSampleRate * 24) / 10; // 2.4s cap
    static constexpr size_t kMaxLocalOmniWindowSamples = kCaptionSampleRate * 14;  // 14.0s growing window for local omni

    using PrepareLocalLlmFn = std::function<bool(const AppConfig& cfg,
                                                 const std::atomic<bool>* cancelFlag,
                                                 std::shared_ptr<void>& outGuard,
                                                 std::string& outError)>;

    struct SessionContextSnapshot {
        uint64_t gen = 0;
        uint64_t clearEpoch = 0;
        bool active = false;
        CaptionDisplayMode displayMode = CaptionDisplayMode::Bilingual;
        AppConfig cfg;
        ModelManager* modelMgr = nullptr;
        PrepareLocalLlmFn prepareLocalLlm;
        std::shared_ptr<std::atomic<bool>> cancelFlag;
        ResolvedCaptionRoute route;
        bool routeResolved = false;
    };

    struct Callbacks {
        std::function<bool(SessionContextSnapshot& out)> querySession;
        std::function<void(uint64_t gen, const ResolvedCaptionRoute& route)> cacheResolvedRoute;
        std::function<bool(uint64_t gen, bool clearWarmingUp, const std::function<void(CaptionReconciler&)>& fn)> withReconciler;
        std::function<void(uint64_t gen, bool warming, bool isErr, const std::string& statusText, bool resetListening)> onStatus;
        std::function<void(uint64_t gen, uint64_t segId, bool isCont, bool extendingExisting,
                           CaptionDisplayMode mode, const AppConfig& cfg,
                           const ResolvedCaptionRoute& route, const CaptionTurnOutcome& res)> onChunkFinished;
        std::function<CaptionSessionContext()> querySceneContext;
        std::function<void()> notifyUi;
    };

    CaptionFallbackPipeline();
    ~CaptionFallbackPipeline();

    CaptionFallbackPipeline(const CaptionFallbackPipeline&) = delete;
    CaptionFallbackPipeline& operator=(const CaptionFallbackPipeline&) = delete;

    void setCallbacks(Callbacks cbs);

    bool feedPcm16(const int16_t* pcm, size_t count, bool acceptChunks);
    void enqueueChunk(SpeechAudioChunk&& chunk);
    void resetVad();
    void flushVadToQueue();

    void setLocalOnly(bool localOnly);
    void resetSession(uint64_t newGen);
    void stopSession(uint64_t newGen);

    void shutdownBlocking();
    void shutdownWorkers();
    void reapRetiredThreads();
    size_t liveWorkerCount() const;
    bool hasLiveWorkers() const { return liveWorkerCount() > 0; }
    bool hasUnreapedWorkers() const;
    void setIdleTimeoutMsForTests(uint32_t ms);
    void setOnWorkerRetired(std::function<void()> fn);

    bool hasActiveWork() const;
    bool isCurrentCallbackCancelled(uint64_t expectedClearEpoch = 0) const;

    static bool coalesceQueuedAudioChunk(SpeechAudioChunk& tail,
                                         SpeechAudioChunk&& incoming,
                                         size_t maxCoalescedSamples = kMaxCoalescedSamples);

private:
    struct QueuedAudioChunk {
        SpeechAudioChunk chunk;
        uint64_t gen = 0;
        uint64_t epoch = 0;
    };

    void rotateQueueEpochLocked();
    void resetQueueSession(uint64_t newGen, bool keepSessionActive);
    bool isChunkEpochCurrent(uint64_t gen, uint64_t epoch) const;
    void spawnSlotLocked(size_t idx);
    void scaleWorkersLocked();
    bool peerOwnsLatestTurnLocked(size_t selfIdx) const;
    void workerLoop(size_t workerIdx);
    Callbacks copyCallbacks() const;

    mutable std::mutex cbMu_;
    Callbacks cbs_;

    mutable std::mutex vadMu_;
    VadClauseChunker vad_;
    AdaptiveSpeechLeveler16k speechLeveler_;
    std::vector<int16_t> levelScratch_;

    mutable std::mutex queueMu_;
    std::condition_variable queueCv_;
    std::condition_variable idleCv_;
    std::deque<QueuedAudioChunk> chunkQueue_;
    uint64_t activeQueueGen_ = 0;
    uint64_t queueEpoch_ = 1;
    std::shared_ptr<std::atomic<bool>> decodeCancel_;
    bool workerExit_ = false;
    bool sessionActive_ = false;
    bool slotLive_[2]{ false, false };
    uint32_t idleTimeoutMs_ = 15000;
    size_t busyWorkers_ = 0;
    uint64_t workerOwnedSegId_[2]{ 0, 0 };
    bool workerPreparingTurn_[2]{ false, false };
    uint64_t latestAllocatedSegId_ = 0;

    uint64_t omniAccumSegId_ = 0;
    std::vector<int16_t> omniAccumPcm_;
    double omniEmaDecodeMs_ = 0.0;

    std::atomic<int> inFlightChunks_{ 0 };
    std::atomic<bool> localOnly_{ true };

    std::vector<std::thread> retiredWorkers_;
    std::function<void()> onWorkerRetired_;
    std::thread workers_[2];
};

} // namespace hoverdict
