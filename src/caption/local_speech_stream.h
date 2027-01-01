#pragma once

#include "ai/model_manager.h"
#include "audio/audio_codec.h"
#include "caption/caption_types.h"
#include "caption/speech_runtime.h"
#include "caption/vad_chunker.h"
#include "common/cancel_signal.h"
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

std::string buildLocalAsrSystemContext(const std::string& asrContextHint,
                                       const std::string& priorTranscriptTail,
                                       size_t maxBytes = 280);

std::string buildWhisperNaturalPrompt(const std::string& asrContextHint,
                                      const std::string& priorTranscriptTail,
                                      size_t maxBytes = 240);

bool isLocalAsrSystemPromptEcho(const std::string& rawTranscript,
                                const std::string& asrContextHint,
                                const std::string& systemContext);

std::string computeQwenAsrStablePrefix(const std::string& text,
                                       size_t unfixedWords = 5,
                                       size_t unfixedCjkChars = 8);

std::string computeLocalAgreementPrefix(const std::string& prevText,
                                        const std::string& curText);

bool parseQwenAsrLanguageHeader(const std::string& reasoningText,
                                const std::string& rawContent,
                                std::string& outLangHeader,
                                bool& outIsSilence);

std::string mapQwenAsrLanguageHeaderToBcp47(const std::string& langHeader);

struct LocalSpeechWindowConfig {
    size_t frameSamples = (kCaptionSampleRate * 20) / 1000; // 20 ms = 320 samples @ 16 kHz
    size_t preRollFrames = 14;               // 280 ms onset pre-roll
    size_t onsetSpeechFrames = 3;            // 60 ms consecutive voice to open utterance
    size_t minActiveVoiceFrames = 8;         // 160 ms minimum voiced speech
    size_t endPauseSilenceFrames = 55;       // 1100 ms turn-end pause (absorbs 0.5-1.0s pauses; Stage-2 merge_prev handles longer mid-sentence pauses)
    size_t leadInMinFrames = 28;             // 560 ms fast first interim decode
    size_t redecodeStepFrames = 28;          // 560 ms baseline re-decode cadence (adapts to decode latency)
    size_t softSlideFrames = 1000;           // 20.0 s soft cap for non-stop monologues
    size_t hardSlideFrames = 1300;           // 26.0 s hard ceiling for non-stop monologues
    size_t keepAfterSlideFrames = 4;         // 80 ms onset guard after valley cut
    size_t slideMicroPauseFrames = 9;        // 180 ms breath micro-pause preferred for soft monologue cut
    size_t tailSilenceKeepFrames = 7;        // 140 ms trailing silence pad
    size_t minTrailSilenceForReuse = 6;      // 120 ms trailing silence already in interim -> 0 ms final reuse
    size_t maxPendingFinals = 6;
};

struct LocalAsrDecodeTask {
    std::vector<int16_t> pcm16Mono;
    uint64_t utteranceId = 0;
    uint64_t totalFramesAtSnap = 0;
    size_t windowFramesAtSnap = 0;
    uint64_t totalVoicedAtSnap = 0;
    size_t trailingSilenceFrames = 0;
    size_t maxSilenceFramesSinceSnap = 0;
    bool isFinal = false;
    bool reuseCachedTranscript = false;
    std::string cachedFinalTranscript;
    std::string cachedFinalLangHeader;
};

class LocalSpeechAudioWindow {
public:
    explicit LocalSpeechAudioWindow(LocalSpeechWindowConfig cfg = {});

    void reset();
    void feedPcm16(const int16_t* samples, size_t count);
    void flush();

    bool tryPopNextTask(LocalAsrDecodeTask& outTask);
    bool recordInterimResult(uint64_t utteranceId,
                             uint64_t voicedFramesAtSnap,
                             size_t trailingSilenceAtSnap,
                             const std::string& transcript,
                             uint64_t totalFramesAtSnap = 0,
                             const std::string& langHeader = {});
    void adaptToDecodeLatencyMs(uint64_t decodeMs);

    bool isInUtterance() const { return inUtterance_; }
    bool isHearingSpeech() const { return inUtterance_ && consecutiveSilence_ <= 15; }
    bool hasPendingWork() const;
    size_t activeFrameCount() const { return activeFrames_.size(); }
    size_t effectiveStepFrames() const { return effectiveStepFrames_; }
    size_t effectiveSoftSlideFrames() const { return effectiveSoftSlideFrames_; }

private:
    struct Frame {
        std::vector<int16_t> samples;
        float rms = 0.0f;
        bool isVoice = false;
    };

    void processSingleFrame(const int16_t* frame);
    void finalizeActiveUtterance();
    void cutActiveWindowAtValley(bool triggeredByBreathPause);
    void buildNormalizedPcm(size_t frameCount, std::vector<int16_t>& outPcm) const;
    float computeMeanVoicedRms(size_t frameCount, size_t& outVoicedCount) const;
    size_t trimExcessTrailingSilence(size_t frameCount) const;
    void pushPendingFinal(LocalAsrDecodeTask&& task);

    LocalSpeechWindowConfig cfg_;
    VoiceBandFrameDetector detector_;
    std::vector<int16_t> partialFrame_;
    std::deque<Frame> preRoll_;
    std::vector<Frame> activeFrames_;
    std::deque<LocalAsrDecodeTask> pendingFinals_;

    bool inUtterance_ = false;
    uint64_t utteranceId_ = 0;
    uint64_t totalFramesInUtt_ = 0;
    uint64_t totalVoicedInUtt_ = 0;
    size_t activeVoicedCount_ = 0;
    size_t consecutiveVoice_ = 0;
    size_t consecutiveSilence_ = 0;
    size_t maxSilenceSinceSnap_ = 0;

    uint64_t lastSnapUttId_ = 0;
    uint64_t lastSnapTotalFrames_ = 0;
    uint64_t lastSnapVoicedFrames_ = 0;
    size_t lastSnapTrailSilence_ = 0;

    bool hasCachedInterim_ = false;
    uint64_t cachedInterimUttId_ = 0;
    uint64_t cachedInterimVoiced_ = 0;
    size_t cachedInterimTrailSil_ = 0;
    std::string cachedInterimText_;
    std::string cachedInterimLangHeader_;

    double emaDecodeMs_ = 0.0;
    size_t effectiveStepFrames_ = 28;
    size_t effectiveSoftSlideFrames_ = 1000;
    size_t effectiveHardSlideFrames_ = 1300;
};

class LocalSpeechStream {
public:
    struct Callbacks {
        std::function<void(uint64_t gen, const CaptionTurnUpdate& update)> onTurnUpdate;
        std::function<void(uint64_t gen, const std::string& interimText)> onInterimTranscript;
        std::function<void(uint64_t gen, const std::string& finalText)> onFinalTranscript;
        std::function<void(uint64_t gen, bool warming, bool isErr, const std::string& statusText, bool resetListening)> onStatus;
        std::function<void(uint64_t gen, std::string& outAsrHint, std::string& outPriorTail)> queryContext;
    };

    LocalSpeechStream();
    ~LocalSpeechStream();

    LocalSpeechStream(const LocalSpeechStream&) = delete;
    LocalSpeechStream& operator=(const LocalSpeechStream&) = delete;

    void setCallbacks(Callbacks cbs);

    void configureSession(uint64_t gen,
                          const AppConfig& cfg,
                          const InstalledModel& speechModel,
                          const std::shared_ptr<std::atomic<bool>>& cancelFlag,
                          bool requestWarmup,
                          const std::string& externalEndpoint = {},
                          const std::string& externalModel = {},
                          const std::string& externalApiKey = {});

    void setEndpointOverrideForTests(const std::string& endpoint,
                                     const std::string& modelAlias,
                                     LocalSpeechWindowConfig winCfg = {});

    bool pushPcm16(const int16_t* samples, size_t count, bool acceptAudio);
    void setPaused(bool paused);
    void flushActiveSpeech();
    void resetWindow();

    void requestStopAndUnload(uint64_t newGen);
    bool unloadIfIdle(uint64_t idleTimeoutMs = 0);
    uint64_t nextIdleUnloadDeadlineMs(uint64_t nowMs = 0, uint64_t idleTimeoutMs = 0) const;
    void shutdownBlocking();
    void shutdownWorker();
    void reapRetiredThreads();
    bool hasLiveWorkers() const;
    bool hasUnreapedWorkers() const;
    void setOnWorkerRetired(std::function<void()> fn);

    bool isSpeechRuntimeRunning() const { return speechRuntime_.isRunning(); }
    bool hasActiveWork() const;
    uint64_t currentWindowEpoch() const { return windowEpoch_.load(std::memory_order_acquire); }
    uint64_t activeCallbackEpoch() const;

private:
    void ensureWorkerStartedLocked();
    void workerLoop();
    Callbacks copyCallbacks() const;

    mutable std::mutex cbMu_;
    Callbacks cbs_;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::condition_variable idleCv_;
    LocalSpeechAudioWindow window_;
    AdaptiveSpeechLeveler16k speechLeveler_;
    std::vector<int16_t> levelScratch_;

    uint64_t activeGen_ = 0;
    std::atomic<uint64_t> windowEpoch_{ 1 };
    uint64_t warmupReqGen_ = 0;
    uint64_t unloadReqGen_ = 0;
    uint64_t lastActivityMs_ = 0;
    AppConfig cfgSnap_;
    InstalledModel speechModel_;
    std::shared_ptr<std::atomic<bool>> cancelFlag_;
    LatestCancelSlot decodeCancel_;
    std::string testEndpointOverride_;
    std::string testModelOverride_;
    std::string externalEndpoint_;
    std::string externalModel_;
    std::string externalApiKey_;
    bool sessionReady_ = false;
    bool paused_ = false;
    bool warmupPending_ = false;
    bool unloadRequested_ = false;
    bool workerExit_ = false;
    bool workerBusy_ = false;
    bool workerRunning_ = false;

    std::atomic<bool> decoding_{ false };
    SpeechRuntimeRunner speechRuntime_;
    std::vector<std::thread> retiredWorkers_;
    std::function<void()> onWorkerRetired_;
    std::thread worker_;
};

} // namespace hoverdict
