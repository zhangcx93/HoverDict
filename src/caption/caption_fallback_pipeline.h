#pragma once

#include "ai/model_manager.h"
#include "caption/caption_client.h"
#include "caption/caption_context.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_translator.h"
#include "caption/caption_types.h"
#include "caption/speech_runtime.h"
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
#include <unordered_map>
#include <vector>

namespace hoverdict {

bool isLocalFallbackCaptionRoute(CaptionRouteKind k);
void applyForcedRestCaptionFallback(ResolvedCaptionRoute& route);
CaptionTranslateTarget buildCaptionTranslateTarget(const AppConfig& cfg, const ResolvedCaptionRoute& route);
std::string formatDefaultCaptionListeningStatus(const AppConfig& cfg, AudioCaptureSource src, bool isPaused);

// Reconciles a completed fallback chunk (`executeCaptionChunk` outcome) into `reconciler` and emits
// any decoupled Stage-2 async translation actions needed.
void reconcileCompletedFallbackChunk(CaptionReconciler& reconciler,
                                     uint64_t segId,
                                     bool isCont,
                                     bool extendingExisting,
                                     CaptionDisplayMode dispMode,
                                     const ResolvedCaptionRoute& route,
                                     const CaptionTurnOutcome& res,
                                     uint64_t nowMs,
                                     std::vector<RealtimeSegmentAction>& outAsyncTransActions,
                                     bool& outNotifyContext);

class CaptionSpeculativeGate;

// Filters, deduplicates pure-target-language lines, gates speculative interims, and dispatches
// translation jobs to `translationPool` (returning true if visible segment state mutated synchronously).
bool dispatchCaptionTranslationActions(uint64_t gen,
                                       const AppConfig& cfg,
                                       const ResolvedCaptionRoute& route,
                                       CaptionDisplayMode mode,
                                       const std::vector<RealtimeSegmentAction>& actions,
                                       std::mutex& stateMu,
                                       CaptionReconciler& reconciler,
                                       CaptionSpeculativeGate& specGate,
                                       CaptionTranslationPool& translationPool,
                                       CaptionContextAccumulator& contextAccumulator);

// Pure signal + wall-clock pacing gate for live (!isFinal) translation requests.
// Uses zero content-based heuristics (no word/script/comma/diff guessing):
// - First live translation fires after a short initial delay (`firstDelayMs`) so speech translates live
//   while the speaker is still talking (never waiting for a pause).
// - Subsequent live updates fire on a steady wall-clock cadence (`cadenceMs`) while the text changes.
// - Model-closed earlier sentences inside a multi-sentence turn (`forceImmediate`) dispatch immediately.
class CaptionSpeculativeGate {
public:
    bool shouldSubmit(uint64_t segId,
                      const std::string& text,
                      CaptionDisplayMode mode,
                      uint64_t nowMs,
                      bool isLocalEndpoint = false,
                      bool forceImmediate = false);

    void erase(uint64_t segId) { stateBySeg_.erase(segId); }
    void clear() { stateBySeg_.clear(); }
    size_t trackedCount() const { return stateBySeg_.size(); }

private:
    struct SegState {
        uint64_t firstSeenMs = 0;
        uint64_t lastSubmitMs = 0;
        std::string lastText;
    };

    std::unordered_map<uint64_t, SegState> stateBySeg_;
};

// Decoupled VAD + coalescing audio chunk queue + dual REST / local-omni worker pool.
// Tracks active per-worker segment ownership so concurrent cloud REST workers never collide on the same `segId`,
// maintains a latency-adaptive growing audio window for SinglePassLocalOmni (Gemma 4 E2B/E4B, Voxtral, Qwen-Omni)
// for in-place auto-correction, and provides deterministic `shutdownBlocking()` drain on app exit.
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

    void setLocalOnly(bool localOnly) { localOnly_.store(localOnly, std::memory_order_release); }
    void resetForNewSession(uint64_t newGen);
    void stopSession(uint64_t newGen);

    void shutdownBlocking();
    void shutdownWorkers();

    bool hasActiveWork() const;

    static bool coalesceQueuedAudioChunk(SpeechAudioChunk& tail,
                                         SpeechAudioChunk&& incoming,
                                         size_t maxCoalescedSamples = kMaxCoalescedSamples);

private:
    void ensureWorkersStartedLocked();
    bool peerOwnsLatestTurnLocked(size_t selfIdx) const;
    void workerLoop(size_t workerIdx);
    Callbacks copyCallbacks() const;

    mutable std::mutex cbMu_;
    Callbacks cbs_;

    mutable std::mutex vadMu_;
    VadClauseChunker vad_;

    mutable std::mutex queueMu_;
    std::condition_variable queueCv_;
    std::condition_variable idleCv_;
    std::deque<SpeechAudioChunk> chunkQueue_;
    uint64_t activeQueueGen_ = 0;
    bool workerExit_ = false;
    size_t busyWorkers_ = 0;
    uint64_t workerOwnedSegId_[2]{ 0, 0 };
    bool workerPreparingTurn_[2]{ false, false };
    uint64_t latestAllocatedSegId_ = 0;

    // Growing active-utterance PCM window for SinglePassLocalOmni (Gemma 4 E2B/E4B, etc.)
    uint64_t omniAccumSegId_ = 0;
    std::vector<int16_t> omniAccumPcm_;
    double omniEmaDecodeMs_ = 0.0;

    std::atomic<int> inFlightChunks_{ 0 };
    std::atomic<bool> localOnly_{ true };

    std::thread workers_[2];
};

} // namespace hoverdict
