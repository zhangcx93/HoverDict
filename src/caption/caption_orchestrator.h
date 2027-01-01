#pragma once

#include "ai/model_manager.h"
#include "audio/audio_capture.h"
#include "caption/caption_center.h"
#include "caption/caption_client.h"
#include "caption/caption_context.h"
#include "caption/caption_fallback_pipeline.h"
#include "caption/caption_stage2_coordinator.h"
#include "caption/caption_translator.h"
#include "caption/caption_types.h"
#include "caption/local_speech_stream.h"
#include "caption/realtime_caption_session.h"
#include "capture/screen_capture.h"
#include "common/cancel_signal.h"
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

    void start(const AppConfig& cfg);
    void stopAsync();
    void shutdownBlocking();

    void setPaused(bool paused, const AppConfig& cfg);
    void setSource(AudioCaptureSource source, const AppConfig& cfg);
    void setDisplayMode(CaptionDisplayMode mode, const AppConfig& cfg);
    void updateConfig(const AppConfig& cfg);
    void clearTranscript();
    void retryAfterError(const AppConfig& cfg);
    void dismissError();
    bool unloadIdleSpeechRuntime(uint64_t idleTimeoutMs = 0);
    uint64_t nextSpeechIdleUnloadDeadlineMs(uint64_t nowMs = 0, uint64_t idleTimeoutMs = 0) const {
        return localSpeechStream_.nextIdleUnloadDeadlineMs(nowMs, idleTimeoutMs);
    }
    bool isSpeechRuntimeRunning() const { return localSpeechStream_.isSpeechRuntimeRunning(); }

    bool isActive() const { return active_.load(std::memory_order_acquire); }
    bool isPaused() const { return paused_.load(std::memory_order_acquire); }
    float currentMeterLevel() const { return capture_.currentMeterLevel(); }

    CaptionViewSnapshot snapshot() const;

    // Test-only lifecycle & deterministic audio injection hooks (zero overhead in production).
    size_t debugTotalLiveThreadsForTests() const;
    void setDisableHardwareAudioCaptureForTests(bool disable) {
        disableHwCaptureForTests_.store(disable, std::memory_order_release);
    }
    void setWireTraceForTests(std::function<void(const std::string&, const std::string&)> fn);
    void debugInjectAudioForTests(const int16_t* pcm, size_t count) { routeCapturedPcm(pcm, count); }

private:
    enum class ActiveAudioSink : uint8_t {
        None = 0,
        RealtimeWs,
        LocalSpeech,
        Fallback
    };

    void wireFallbackCallbacks();
    void wireLocalSpeechCallbacks();
    void wireWorkerRetirementCallbacks();
    void reapCtrlRetired();
    void reapAllSubEngines();
    bool hasLiveSubEngineWorkers() const;
    bool hasUnreapedSubEngineWorkers() const;
    void routeCapturedPcm(const int16_t* pcm, size_t count);
    void applyStatusUpdate(uint64_t gen, bool warming, bool isErr, const std::string& st, bool resetListening);
    void ctrlWorkerLoop();
    uint64_t signalCtrlWorker(bool spawnIfNeeded = true);
    void notifyUpdated();
    void notifyCtrlIfSpecPending();
    bool canAcceptTranslationCallback(uint64_t sessGen) const;
    void flushDueSpeculativeTranslations();

    void syncCenterRouteLocked(CaptionDisplayMode mode, bool allowTranslate, uint64_t nowMs = 0);
    void configureTranslationPoolLocked();
    void pushRealtimeContext(const CaptionSessionContext& ctx);
    void dispatchLlmEffects(uint64_t gen,
                            const AppConfig& cfg,
                            const ResolvedCaptionRoute& route,
                            CaptionDisplayMode mode,
                            const std::vector<CaptionLlmEffect>& effects,
                            bool anyPieceFinalized = false);
    void handleTurnUpdate(uint64_t gen, const CaptionTurnUpdate& update);
    void handleRealtimeSessionBoundary(uint64_t gen);
    void handleRealtimeFallbackToRest(uint64_t gen, const std::string& reason);

    // IMPORTANT: Shared state, mutexes, and atomics are declared BEFORE thread-owning sub-engines.
    ModelManager* modelMgr_ = nullptr;
    PrepareLocalLlmFn prepareLocalLlm_;

    mutable std::mutex notifyCbMu_;
    SnapshotUpdatedFn onUpdated_;
    std::function<void(const std::string&, const std::string&)> wireTraceForTests_;

    mutable std::mutex stateMu_;
    AppConfig cfgSnap_;
    ResolvedCaptionRoute cachedRoute_;
    uint64_t translationEpoch_ = 1;
    uint64_t minLocalWindowEpoch_ = 0;
    bool routeResolved_ = false;
    bool wsFallbackForced_ = false;
    bool forceAsrReconnect_ = false;
    CaptionCenter center_;
    LlmTranslationWatcher llmWatcher_{ center_ };
    std::string statusText_;
    bool isErrorStatus_ = false;
    CaptionErrorState errorState_;
    bool warmingUp_ = false;
    std::string providerBadge_;

    mutable std::mutex ctrlMu_;
    std::condition_variable ctrlCv_;
    std::condition_variable ctrlDoneCv_;
    uint64_t ctrlReqSeq_ = 0;
    uint64_t ctrlAckSeq_ = 0;
    bool ctrlWorkerRunning_ = false;
    bool ctrlExit_ = false;
    bool ctrlSpecWake_ = false;
    std::vector<std::thread> ctrlRetired_;
    std::atomic<uint64_t> subEngineRetireSeq_{ 0 };
    std::atomic<bool> disableHwCaptureForTests_{ false };

    std::atomic<bool> shuttingDown_{ false };
    std::atomic<bool> active_{ false };
    std::atomic<bool> paused_{ false };
    std::atomic<uint8_t> audioSink_{ static_cast<uint8_t>(ActiveAudioSink::None) };
    std::atomic<bool> hearingSpeech_{ false };
    std::atomic<uint8_t> source_{ static_cast<uint8_t>(AudioCaptureSource::System) };
    std::atomic<uint8_t> displayMode_{ static_cast<uint8_t>(CaptionDisplayMode::Bilingual) };
    std::atomic<uint64_t> sessionGen_{ 0 };
    std::atomic<uint64_t> clearEpoch_{ 1 };
    LatestCancelSlot sessionCancel_;
    LatestCancelSlot clearCancel_;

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
