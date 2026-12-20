#pragma once

#include "ai/model_manager.h"
#include "audio/audio_capture.h"
#include "caption/caption_client.h"
#include "caption/caption_context.h"
#include "caption/caption_fallback_pipeline.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_translator.h"
#include "caption/caption_types.h"
#include "caption/local_speech_stream.h"
#include "caption/realtime_caption_session.h"
#include "capture/screen_capture.h"
#include "common/types.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hoverdict {

// Non-blocking cross-platform Live Caption coordinator shared by Windows and macOS.
// Streaming paths:
//  - Gemini Live / OpenAI Realtime: full-duplex WebSocket PCM streaming + concurrent async SSE translation
//  - Local Speech (Qwen3-ASR 0.6B/1.7B): rolling growing-window local re-decoding + concurrent async translation
// Fallback & Omni path (Gemma 4 E2B/E4B / OpenRouter / REST fallback): CaptionFallbackPipeline.
class CaptionOrchestrator {
public:
    using PrepareLocalLlmFn = std::function<bool(const AppConfig& cfg,
                                                 const std::atomic<bool>* cancelFlag,
                                                 std::shared_ptr<void>& outGuard,
                                                 std::string& outError)>;
    using SnapshotUpdatedFn = std::function<void()>;

    CaptionOrchestrator();
    ~CaptionOrchestrator();

    CaptionOrchestrator(const CaptionOrchestrator&) = delete;
    CaptionOrchestrator& operator=(const CaptionOrchestrator&) = delete;

    void attach(ModelManager* modelMgr,
                PrepareLocalLlmFn prepareLocalLlm,
                SnapshotUpdatedFn onUpdated,
                IScreenCapture* screenCapture = nullptr);

    // Non-blocking UI control APIs (never join audio/network threads or scan disk on caller thread).
    void start(const AppConfig& cfg);
    void stopAsync();

    // Synchronous full shutdown (used at app exit or on background worker before deleting a model).
    void shutdownBlocking();

    void setPaused(bool paused, const AppConfig& cfg);
    void setSource(AudioCaptureSource source, const AppConfig& cfg);
    void setDisplayMode(CaptionDisplayMode mode, const AppConfig& cfg);
    void updateConfig(const AppConfig& cfg);
    void clearTranscript();

    bool isActive() const { return active_.load(std::memory_order_acquire); }
    bool isPaused() const { return paused_.load(std::memory_order_acquire); }
    float currentMeterLevel() const { return capture_.currentMeterLevel(); }

    CaptionViewSnapshot snapshot() const;

private:
    void wireFallbackCallbacks();
    void wireLocalSpeechCallbacks();
    void ctrlWorkerLoop();
    uint64_t signalCtrlWorker(bool spawnIfNeeded = true);
    void notifyUpdated();

    void configureTranslationPoolLocked();
    void pushRealtimeContext(const CaptionSessionContext& ctx);
    void submitTranslationActions(uint64_t gen,
                                  const AppConfig& cfg,
                                  const ResolvedCaptionRoute& route,
                                  CaptionDisplayMode mode,
                                  const std::vector<RealtimeSegmentAction>& actions);
    void handleTurnUpdate(uint64_t gen, const CaptionTurnUpdate& update);
    void handleRealtimeSessionBoundary(uint64_t gen);
    void handleRealtimeFallbackToRest(uint64_t gen, const std::string& reason);

    // IMPORTANT: Shared state, mutexes, and atomics are declared BEFORE thread-owning sub-engines
    // so C++ reverse member destruction destroys all background workers while state remains 100% alive.
    ModelManager* modelMgr_ = nullptr;
    PrepareLocalLlmFn prepareLocalLlm_;

    mutable std::mutex notifyCbMu_;
    SnapshotUpdatedFn onUpdated_;

    mutable std::mutex stateMu_;
    AppConfig cfgSnap_;
    ResolvedCaptionRoute cachedRoute_;
    uint64_t translationEpoch_ = 1;
    bool routeResolved_ = false;
    bool wsFallbackForced_ = false;
    bool pendingBackfillOnRouteResolve_ = false;
    CaptionReconciler reconciler_;
    CaptionSpeculativeGate specGate_;
    std::string statusText_;
    bool isErrorStatus_ = false;
    bool warmingUp_ = false;
    std::string providerBadge_;

    std::mutex ctrlMu_;
    std::condition_variable ctrlCv_;
    std::condition_variable ctrlDoneCv_;
    uint64_t ctrlReqSeq_ = 0;
    uint64_t ctrlAckSeq_ = 0;
    bool ctrlExit_ = false;

    std::atomic<bool> shuttingDown_{ false };
    std::atomic<bool> active_{ false };
    std::atomic<bool> paused_{ false };
    std::atomic<bool> useRealtimeWs_{ false };
    std::atomic<bool> useLocalSpeech_{ false };
    std::atomic<bool> hearingSpeech_{ false };
    std::atomic<uint8_t> source_{ static_cast<uint8_t>(AudioCaptureSource::System) };
    std::atomic<uint8_t> displayMode_{ static_cast<uint8_t>(CaptionDisplayMode::Bilingual) };
    std::atomic<uint64_t> sessionGen_{ 0 };
    std::shared_ptr<std::atomic<bool>> sessionCancel_;

    // Thread-owning sub-engines (destroyed first in reverse declaration order).
    CaptionTranslationPool translationPool_;
    CaptionContextAccumulator contextAccumulator_;
    LocalSpeechStream localSpeechStream_;
    CaptionFallbackPipeline fallbackPipeline_;
    RealtimeCaptionSession realtimeSession_;
    AudioCaptureEngine capture_;
    std::thread ctrlWorker_;
};

} // namespace hoverdict
