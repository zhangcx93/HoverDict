#pragma once

#include "ai/model_manager.h"
#include "audio/audio_capture.h"
#include "caption/caption_client.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_translator.h"
#include "caption/realtime_caption_session.h"
#include "caption/speech_runtime.h"
#include "caption/vad_chunker.h"
#include "common/types.h"

#include <atomic>
#include <condition_variable>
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

struct CaptionViewSnapshot {
    bool active = false;
    bool paused = false;
    bool warmingUp = false;
    bool hearingSpeech = false; // Instant (<30ms) speech-detected indicator
    bool transcribing = false;  // Active ASR or translation indicator
    AudioCaptureSource source = AudioCaptureSource::System;
    CaptionDisplayMode displayMode = CaptionDisplayMode::Bilingual;
    float meterLevel = 0.0f;
    std::string statusText;     // Non-empty when warming up, paused, idle hint, or error
    bool isErrorStatus = false;
    std::string providerBadge;
    uint64_t lastSpeechMs = 0;
    std::vector<CaptionSegment> segments;
};

// Non-blocking cross-platform Live Caption coordinator shared by Windows and macOS.
// Primary path (Gemini Live / OpenAI Realtime): full-duplex WebSocket PCM streaming (100ms chunks)
// with millisecond interim captions + decoupled concurrent HTTP/2 SSE translation pool.
// Fallback & offline path (Qwen3-ASR / Gemma 4 / OpenRouter): fast VAD chunking + decoupled async translation.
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
                SnapshotUpdatedFn onUpdated);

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
    struct SpecTranslateState {
        size_t lastUnits = 0;
        uint64_t lastSubmitMs = 0;
        std::string lastText;
    };

    static constexpr size_t kMaxQueuedChunks = 2;
    static constexpr size_t kMaxCoalescedSamples = (kCaptionSampleRate * 24) / 10; // 2.4s cap for REST/local fallback

    void ctrlWorkerLoop();
    void fallbackWorkerLoop(size_t workerIdx);
    void enqueueAudioChunk(SpeechAudioChunk&& chunk);
    uint64_t signalCtrlWorker();
    void notifyUpdated();
    void notifyUpdatedThrottled(uint64_t minIntervalMs);
    std::string defaultListeningStatusText(const AppConfig& cfg, AudioCaptureSource src, bool isPaused) const;

    void configureTranslationPoolLocked();
    CaptionTranslateTarget buildTranslateTarget(const AppConfig& cfg, const ResolvedCaptionRoute& route) const;
    void submitTranslationActions(uint64_t gen,
                                  const AppConfig& cfg,
                                  const ResolvedCaptionRoute& route,
                                  CaptionDisplayMode mode,
                                  const std::vector<RealtimeSegmentAction>& actions);
    bool shouldSubmitSpeculativeLocked(uint64_t segId, const std::string& text, uint64_t nowMs);
    void handleRealtimeInterim(uint64_t gen, const std::string& interimText);
    void handleRealtimeFinal(uint64_t gen, const std::string& finalText);
    void handleRealtimeSessionBoundary(uint64_t gen);
    void handleRealtimeFallbackToRest(uint64_t gen, const std::string& reason);

    ModelManager* modelMgr_ = nullptr;
    PrepareLocalLlmFn prepareLocalLlm_;
    SnapshotUpdatedFn onUpdated_;

    AudioCaptureEngine capture_;
    RealtimeCaptionSession realtimeSession_;
    CaptionTranslationPool translationPool_;
    SpeechRuntimeRunner speechRuntime_;

    std::mutex vadMu_;
    VadClauseChunker vad_;

    mutable std::mutex stateMu_;
    AppConfig cfgSnap_;
    ResolvedCaptionRoute cachedRoute_;
    bool routeResolved_ = false;
    bool wsFallbackForced_ = false;
    CaptionReconciler reconciler_;
    std::unordered_map<uint64_t, SpecTranslateState> specStateBySeg_;
    std::string statusText_;
    bool isErrorStatus_ = false;
    bool warmingUp_ = false;
    std::string providerBadge_;
    uint64_t lastUiNotifyMs_ = 0;

    std::mutex queueMu_;
    std::condition_variable queueCv_;
    std::deque<SpeechAudioChunk> chunkQueue_;
    bool unloadSpeechRequested_ = false;
    bool workerExit_ = false;
    bool warmupPending_ = false;
    std::atomic<int> fallbackInFlight_{ 0 };

    std::mutex ctrlMu_;
    std::condition_variable ctrlCv_;
    std::condition_variable ctrlDoneCv_;
    uint64_t ctrlReqSeq_ = 0;
    uint64_t ctrlAckSeq_ = 0;
    bool ctrlExit_ = false;

    std::atomic<bool> active_{ false };
    std::atomic<bool> paused_{ false };
    std::atomic<bool> useRealtimeWs_{ false };
    std::atomic<bool> fallbackLocalOnly_{ true };
    std::atomic<bool> hearingSpeech_{ false };
    std::atomic<bool> transcribing_{ false };
    std::atomic<uint8_t> source_{ static_cast<uint8_t>(AudioCaptureSource::System) };
    std::atomic<uint8_t> displayMode_{ static_cast<uint8_t>(CaptionDisplayMode::Bilingual) };
    std::atomic<uint64_t> sessionGen_{ 0 };
    std::shared_ptr<std::atomic<bool>> sessionCancel_;

    std::thread ctrlWorker_;
    std::thread fallbackWorkers_[2];
};

} // namespace hoverdict
