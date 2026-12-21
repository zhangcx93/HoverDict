#pragma once

#include "ai/model_manager.h"
#include "audio/audio_codec.h"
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
#include <vector>

namespace hoverdict {

// Combines canonical ASR domain vocabulary hints and the recent finalized transcript tail into
// a clean, meta-language-free `system` context string suitable for Qwen3-ASR.
std::string buildLocalAsrSystemContext(const std::string& asrContextHint,
                                       const std::string& priorTranscriptTail,
                                       size_t maxBytes = 280);

// Returns true if `rawTranscript` merely echoed the supplied `systemContext` (or `asrContextHint`)
// verbatim instead of transcribing actual audio.
bool isLocalAsrSystemPromptEcho(const std::string& rawTranscript,
                                const std::string& asrContextHint,
                                const std::string& systemContext);

// Official Qwen3-ASR streaming rollback helper: rolls back the trailing `unfixedWords` (spaced
// scripts) or `unfixedCjkChars` (unspaced CJK/Kana/Hangul) so the stable leading prefix can be
// passed verbatim as native assistant prefill (`language <Lang><asr_text><prefix>`).
std::string computeQwenAsrStablePrefix(const std::string& text,
                                       size_t unfixedWords = 5,
                                       size_t unfixedCjkChars = 8);

// Extracts Qwen3-ASR's native `language <Name>` header (from llama-server `reasoning_content` or
// raw `<asr_text>` output) and flags `language None` non-speech silence cleanly.
bool parseQwenAsrLanguageHeader(const std::string& reasoningText,
                                const std::string& rawContent,
                                std::string& outLangHeader,
                                bool& outIsSilence);

// Maps Qwen3-ASR's native `language <Name>` metadata tag (e.g. `"language Chinese"`, `"language English"`)
// to its BCP-47 language code (`"zh"`, `"en"`, `"ja"`, etc.) for API-native same-language detection.
std::string mapQwenAsrLanguageHeaderToBcp47(const std::string& langHeader);

struct LocalSpeechWindowConfig {
    size_t frameSamples = (kCaptionSampleRate * 20) / 1000; // 20 ms = 320 samples @ 16 kHz
    size_t preRollFrames = 14;               // 280 ms onset pre-roll (prevents clipping soft opening syllables)
    size_t onsetSpeechFrames = 3;            // 60 ms consecutive voice to open utterance
    size_t minActiveVoiceFrames = 8;         // 160 ms minimum voiced speech
    size_t endPauseSilenceFrames = 90;       // 1800 ms true turn-end pause (absorbs 0.7-1.5s thinking pauses so Stage-2 breaks by meaning!)
    size_t leadInMinFrames = 28;             // 560 ms fast first interim decode
    size_t redecodeStepFrames = 28;          // 560 ms baseline re-decode cadence (adapts to decode latency)
    size_t softSlideFrames = 1000;           // 20.0 s soft cap for non-stop monologues (cuts ONLY on breath pause)
    size_t hardSlideFrames = 1300;           // 26.0 s hard ceiling for non-stop monologues
    size_t keepAfterSlideFrames = 4;         // 80 ms tiny onset guard after valley cut (zero multi-second replay!)
    size_t slideMicroPauseFrames = 9;        // 180 ms breath micro-pause preferred for soft monologue cut
    size_t tailSilenceKeepFrames = 7;        // 140 ms trailing silence pad for crisp final consonants
    size_t minTrailSilenceForReuse = 6;      // 120 ms trailing silence already in interim -> 0 ms final reuse
    size_t maxPendingFinals = 6;             // Retains opening utterances spoken during cold-start model load
};

struct LocalAsrDecodeTask {
    std::vector<int16_t> pcm16Mono;
    uint64_t utteranceId = 0;
    uint64_t totalFramesAtSnap = 0;
    size_t windowFramesAtSnap = 0;
    uint64_t totalVoicedAtSnap = 0;
    size_t trailingSilenceFrames = 0;
    bool isFinal = false;
    bool reuseCachedTranscript = false;
    std::string cachedFinalTranscript;
    std::string cachedFinalLangHeader;
};

// Pure C++17 deterministic growing-window audio buffer + voice-band VAD + monologue valley cutter.
// Holds each natural utterance as ONE continuous `utteranceId` (up to 20-26s) so Qwen3-ASR's native
// assistant-prefix streaming keeps earlier words immutable with zero blind mid-sentence slicing.
class LocalSpeechAudioWindow {
public:
    explicit LocalSpeechAudioWindow(LocalSpeechWindowConfig cfg = {});

    void reset();
    void feedPcm16(const int16_t* samples, size_t count);
    void flush();

    // Pops highest-priority pending work: finalized utterances first, then a fresh growing-window
    // interim snapshot of the active utterance if enough new audio has accumulated.
    bool tryPopNextTask(LocalAsrDecodeTask& outTask);

    // Records a completed interim transcript so if the speaker finishes cleanly without further voice,
    // the 700 ms pause commits immediately with 0 ms latency and 0 redundant GPU compute.
    bool recordInterimResult(uint64_t utteranceId,
                             uint64_t voicedFramesAtSnap,
                             size_t trailingSilenceAtSnap,
                             const std::string& transcript,
                             uint64_t totalFramesAtSnap = 0,
                             const std::string& langHeader = {});

    // Dynamically adapts re-decode cadence and monologue ceiling to actual local GPU/CPU speed.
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

    uint64_t lastSnapUttId_ = 0;
    uint64_t lastSnapTotalFrames_ = 0;
    uint64_t lastSnapVoicedFrames_ = 0;
    size_t lastSnapTrailSilence_ = 0;

    bool hasCachedInterim_ = false;
    uint64_t cachedInterimUttId_ = 0;
    uint64_t cachedInterimTotalFrames_ = 0;
    uint64_t cachedInterimVoiced_ = 0;
    size_t cachedInterimTrailSil_ = 0;
    std::string cachedInterimText_;
    std::string cachedInterimLangHeader_;

    double emaDecodeMs_ = 0.0;
    size_t effectiveStepFrames_ = 28;
    size_t effectiveSoftSlideFrames_ = 1000;
    size_t effectiveHardSlideFrames_ = 1300;
};

// Dedicated native local speech adapter for `CaptionRouteKind::TwoStageLocalSpeech`
// (Qwen3-ASR 0.6B / 1.7B on port 18082). Utilizes Qwen3-ASR's native assistant-prefix rollback
// streaming (`language <Lang><asr_text><stable_prefix>`) and frozen per-turn system context,
// emitting explicit `CaptionTurnUpdate` events with monotonic `turnId` and `stablePrefix`.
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
                          bool requestWarmup);

    // Optional loopback endpoint override for deterministic unit tests (bypasses llama-server spawn).
    void setEndpointOverrideForTests(const std::string& endpoint,
                                     const std::string& modelAlias,
                                     LocalSpeechWindowConfig winCfg = {});

    bool pushPcm16(const int16_t* samples, size_t count, bool acceptAudio);
    void updatePromptHint(const std::string& hint);
    void setPaused(bool paused);
    void flushActiveSpeech();
    void resetWindow();

    void requestStopAndUnload(uint64_t newGen);
    void shutdownBlocking();
    void shutdownWorker();

    bool isSpeechRuntimeRunning() const { return speechRuntime_.isRunning(); }
    bool hasActiveWork() const;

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

    uint64_t activeGen_ = 0;
    uint64_t warmupReqGen_ = 0;
    uint64_t unloadReqGen_ = 0;
    AppConfig cfgSnap_;
    InstalledModel speechModel_;
    std::shared_ptr<std::atomic<bool>> cancelFlag_;
    std::string cachedPromptHint_;
    std::string testEndpointOverride_;
    std::string testModelOverride_;
    bool sessionReady_ = false;
    bool paused_ = false;
    bool warmupPending_ = false;
    bool unloadRequested_ = false;
    bool workerExit_ = false;
    bool workerBusy_ = false;

    std::atomic<bool> decoding_{ false };
    SpeechRuntimeRunner speechRuntime_;
    std::thread worker_;
};

} // namespace hoverdict
