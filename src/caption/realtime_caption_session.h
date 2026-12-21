#pragma once

#include "audio/audio_codec.h"
#include "caption/caption_types.h"
#include "platform/websocket.h"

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

enum class RealtimeStreamKind : uint8_t {
    None = 0,
    GeminiLiveTranscribe,
    GeminiLiveTranslate,
    OpenAiRealtimeTranscribe
};

enum class GeminiLiveWireMode : uint8_t {
    DedicatedTranscribe = 0,
    NativeAudioFallback = 1,
    LiveTranslate = 2
};

inline bool isGeminiRealtimeKind(RealtimeStreamKind k) {
    return k == RealtimeStreamKind::GeminiLiveTranscribe ||
           k == RealtimeStreamKind::GeminiLiveTranslate;
}

struct RealtimeSessionConfig {
    RealtimeStreamKind kind = RealtimeStreamKind::None;
    std::string endpoint; // User's configured HTTP/HTTPS endpoint (e.g. https://generativelanguage.googleapis.com/v1beta)
    std::string apiKey;
    // Optional explicit model override (empty = latest provider default: gemini-transcribe-live-1 / gemini-4-live-translate / gpt-live-transcribe)
    std::string modelOverride;
    // Optional canonical vocabulary bias prompt for ASR backends that support it
    std::string initialPromptHint;
    // Optional BCP-47 spoken language hints for cloud live ASR (empty = automatic language detection)
    std::vector<std::string> initialLanguageCodes;
    // Target BCP-47 language code for native simultaneous translation (e.g. "zh-CN", "ja", "en")
    std::string targetLanguageCode;
    // Optional domain glossary hint (`Term=译名; ...`) injected into `gemini-4-live-translate` systemInstruction
    std::string initialGlossaryHint;
    // Optional session-hygiene overrides (0 = production defaults; overridden in deterministic unit tests).
    uint64_t freshRolloverSoftAudioMs = 0; // Default 95,000 ms total streamed audio before pre-warming fresh socket
    uint64_t freshRolloverHardAudioMs = 0; // Default 125,000 ms hard total streamed audio ceiling before cutover
    uint64_t stallWatchdogMs = 0;          // Default 10,000 ms continuous audible speech with zero server transcripts
    uint64_t vocabRefreshMinAgeMs = 0;     // Default 25,000 ms cooldown between Gemini customVocabulary pre-warm refreshes
};

struct RealtimeCaptionCallbacks {
    // Primary canonical turn-level callback carrying explicit adapter-owned `turnId` & `isFinal`.
    std::function<void(const CaptionTurnUpdate& update)> onTurnUpdate;
    // Optional legacy callbacks invoked alongside `onTurnUpdate` when registered.
    std::function<void(const std::string& interimText)> onInterimTranscript;
    std::function<void(const std::string& finalText)> onFinalTranscript;
    // Status updates (connecting / reconnecting / active model).
    std::function<void(const std::string& statusText, bool isError)> onStatus;
    // Fired when a WebSocket connection closes/rolls over/sleeps so the reconciler seals any open turn cleanly.
    std::function<void()> onSessionBoundary;
    // Fired if WebSocket streaming is unavailable on this endpoint/key so orchestrator can fall back to pipelined REST.
    std::function<void(const std::string& reason)> onFatalFallbackToRest;
};

// Pure protocol helpers (exposed for deterministic unit tests & mock WebSocket verification).
struct GeminiLiveServerEvent {
    bool isSetupComplete = false;
    bool isGoAway = false;
    bool turnComplete = false;
    bool generationComplete = false;
    bool interrupted = false;
    bool inputFinished = false;
    bool outputFinished = false;
    bool voiceActivityStart = false;
    bool voiceActivityEnd = false;
    bool hasModelOutput = false;
    bool hasInputTransObj = false;
    bool hasOutputTransObj = false;
    std::string interimText;
    std::string finalText;
    std::string inputLanguageCode;
    std::string outputTransText;
    std::string outputLanguageCode;
    std::string resumptionHandle;
    bool resumptionValid = false;
    std::string goAwayTimeLeft;
};

struct OpenAiRealtimeServerEvent {
    std::string type;
    std::string itemId;
    std::string delta;
    std::string transcript;
    std::string errorMessage;
    std::string errorCode;
};

std::string buildGeminiLiveWsUrl(const std::string& endpoint, const std::string& apiKey);
std::string buildOpenAiRealtimeWsUrl(const std::string& endpoint);

// Maps HoverDict display target language names (e.g. "Simplified Chinese", "Japanese") or BCP-47 tags
// to Google's `translationConfig.targetLanguageCode` BCP-47 string (empty if unrecognized custom language).
std::string mapTargetLanguageToBcp47(const std::string& targetLang);

// Returns true when an ASR-reported BCP-47 language code matches the target BCP-47 code
// (handling `zh` / `cmn-Hans-CN` <-> `zh-Hans`, `zh-TW` / `zh-Hant` <-> `zh-Hant`).
bool bcp47MatchesTargetLanguage(const std::string& inLang, const std::string& targetCode);

std::string buildGeminiLiveSetupJson(const std::string& modelName,
                                     bool isDedicatedTranscribe,
                                     bool minimalSetup,
                                     const std::string& resumptionHandle = {},
                                     const std::string& promptHint = {},
                                     const std::vector<std::string>& languageCodes = {},
                                     bool manualActivityDetection = false);
std::string buildGeminiLiveTranslateSetupJson(const std::string& modelName,
                                              const std::string& targetLanguageCode,
                                              bool minimalSetup,
                                              const std::string& resumptionHandle = {},
                                              const std::string& promptHint = {},
                                              const std::string& glossaryHint = {});
std::string buildGeminiLiveAudioChunkJson(const int16_t* pcm16Mono16k, size_t sampleCount);
std::string buildGeminiLiveAudioStreamEndJson();
std::string buildGeminiLiveActivityStartJson();
std::string buildGeminiLiveActivityEndJson();
bool parseGeminiLiveServerMessage(const std::string& jsonText, GeminiLiveServerEvent& out);

std::string buildOpenAiRealtimeSetupJson(const std::string& modelName,
                                         bool useServerVad,
                                         const std::string& promptHint = {});
std::string buildOpenAiRealtimeAudioAppendJson(const int16_t* pcm16Mono24k, size_t sampleCount);
std::string buildOpenAiRealtimeAudioCommitJson();
bool parseOpenAiRealtimeServerMessage(const std::string& jsonText, OpenAiRealtimeServerEvent& out);

// Stateful causal 16 kHz -> 24 kHz mono PCM16 upsampler (exact 3:2 ratio for OpenAI Realtime API).
struct Upsampler16kTo24k {
    int16_t prevSample = 0;
    int16_t pendingOdd = 0;
    bool hasPrev = false;
    bool hasPendingOdd = false;

    void reset() {
        prevSample = 0;
        pendingOdd = 0;
        hasPrev = false;
        hasPendingOdd = false;
    }

    void process(const int16_t* in16k, size_t count, std::vector<int16_t>& out24k);
    void flushTail(std::vector<int16_t>& out24k);
};

// Full-duplex real-time WebSocket ASR streamer for Gemini Live (gemini-transcribe-live-1) and
// OpenAI Realtime (gpt-live-transcribe / gpt-4o-mini-transcribe).
// Streams 100ms raw PCM16 chunks continuously with zero audio-thread blocking, handles automatic
// model negotiation, idle connection sleep, and seamless pre-warmed socket rollover.
class RealtimeCaptionSession {
public:
    RealtimeCaptionSession();
    ~RealtimeCaptionSession();

    RealtimeCaptionSession(const RealtimeCaptionSession&) = delete;
    RealtimeCaptionSession& operator=(const RealtimeCaptionSession&) = delete;

    void start(const RealtimeSessionConfig& cfg, RealtimeCaptionCallbacks cbs);
    void stop();

    // Non-blocking PCM16 16kHz mono audio feeder (called from WASAPI / ScreenCaptureKit thread).
    void pushPcm16(const int16_t* samples, size_t count);

    // Flushes trailing active utterance (e.g. when switching audio source or ending a clip).
    void flushActiveSpeech();

    // Updates ASR vocabulary bias prompt mid-session (sends in-band session.update on OpenAI Realtime
    // without disconnecting; pre-warms a clean standby socket on Gemini Live while preserving language hints).
    void updatePromptHint(const std::string& promptHint);

    // Updates both ASR vocabulary bias, BCP-47 spoken language hints, and optional glossary hint mid-session.
    void updateSessionContext(const std::string& promptHint,
                              const std::vector<std::string>& languageCodes,
                              const std::string& glossaryHint = {});

    // Suspends or resumes streaming cleanly: pausing closes the active WebSocket, clears stale
    // audio queues & resumption handles, and sleeps at 0% CPU; resuming opens a fresh low-latency socket.
    void setPaused(bool paused);

    bool isRunning() const { return running_.load(std::memory_order_acquire); }
    bool isConnected() const { return connected_.load(std::memory_order_acquire); }
    bool isHearingSpeech() const { return hearingSpeech_.load(std::memory_order_acquire); }
    std::string activeModelName() const;

private:
    struct OutboundItem {
        enum class Kind : uint8_t { AudioPcm16k, FlushEnd, UpdatePrompt };
        Kind kind = Kind::AudioPcm16k;
        std::vector<int16_t> pcm;
        std::string promptHint;
        bool isAudible = false;
    };

    struct WsConnState {
        std::mutex mu;
        std::condition_variable cv;
        bool setupComplete = false;
        bool peerClosed = false;
        uint16_t peerCloseCode = 0;
        std::string peerCloseReason;
        std::string peerError;
        bool goAwayReceived = false;
        std::string resumptionHandle;
        std::atomic<bool> wakeLoop{ false };
        std::atomic<bool> routingActive{ false };
    };

    void runLoop();
    bool connectAndSetup(platform::WebSocketClient& ws,
                         const std::shared_ptr<WsConnState>& connState,
                         int setupTier,
                         const std::string& resumptionHandle,
                         bool manualActivityDetection,
                         std::string& outModelName,
                         GeminiLiveWireMode& outWireMode,
                         bool& outUseManualCommit,
                         std::string& outError,
                         bool& outPermanentModelReject);
    void handleIncomingJson(const std::shared_ptr<WsConnState>& connState,
                            const std::string& jsonText,
                            GeminiLiveWireMode wireMode);
    void flushFallbackAccumIfNeeded(bool force);
    void flushLiveTranslateAccumIfNeeded(bool force);
    bool hasActiveUnfinalizedTurn(GeminiLiveWireMode wireMode);
    void resetPerConnectionParserState();
    void emitTurnUpdate(const CaptionTurnUpdate& update);

    static constexpr size_t kChunkSamples100Ms = (kCaptionSampleRate * 100) / 1000; // 1600 samples = 100 ms
    static constexpr size_t kPreRollChunks = 5;                                     // 500 ms pre-roll protects soft onsets
    static constexpr size_t kMaxQueuedChunks = 50;                                  // 5.0 s buffer covers 2s rollover drains cleanly

    RealtimeSessionConfig cfg_;
    RealtimeCaptionCallbacks cbs_;

    std::atomic<bool> running_{ false };
    std::atomic<bool> stopRequested_{ false };
    std::atomic<bool> paused_{ false };
    std::atomic<bool> connected_{ false };
    std::atomic<bool> hearingSpeech_{ false };
    std::atomic<uint32_t> silentAudioChunks_{ 99 };
    std::atomic<bool> useManualCommit_{ false };
    std::atomic<uint64_t> serverFinalSeq_{ 0 };
    std::atomic<uint64_t> lastServerRxMs_{ 0 };
    std::atomic<uint64_t> promptHintSeq_{ 0 };
    std::atomic<bool> sawServerVadEvent_{ false };
    std::atomic<bool> serverInActivity_{ false };

    mutable std::mutex metaMu_;
    std::string activeModelName_;
    std::string promptHint_;
    std::string glossaryHint_;
    std::vector<std::string> languageCodes_;

    // Audio ingress gate state (protected by audioMu_)
    std::mutex audioMu_;
    std::vector<int16_t> chunkAccum_;
    std::deque<std::vector<int16_t>> preRoll_;
    bool streamAwake_ = false;
    uint32_t silentChunksSinceVoice_ = 0;
    uint32_t activeChunksSinceCommit_ = 0;
    float noiseFloorRms_ = 0.0015f;
    float prevAudibleRms_ = 0.0f;

    // Outbound send queue (protected by queueMu_)
    std::mutex queueMu_;
    std::condition_variable queueCv_;
    std::deque<OutboundItem> sendQueue_;
    bool wakeRequested_ = false;
    uint64_t lastAudioEnqueueMs_ = 0;

    // Active / standby socket state & session resumption token (protected by connMu_)
    std::mutex connMu_;
    std::shared_ptr<WsConnState> activeConn_;
    std::shared_ptr<WsConnState> standbyConn_;
    std::string savedResumptionHandle_;

    // Parser accumulation & explicit adapter turn-ID state (protected by parseMu_)
    std::mutex parseMu_;
    uint64_t nextTurnId_ = 0; // Strictly monotonic across reconnects & rollovers
    uint64_t geminiTurnId_ = 0;
    std::string fallbackAccum_;
    uint64_t fallbackLastUpdateMs_ = 0;
    std::unordered_map<std::string, std::string> openaiItemDeltas_;
    std::unordered_map<std::string, uint64_t> openaiItemTurnIds_;
    std::deque<std::string> openaiItemOrder_;
    std::string activeOpenAiItemId_;
    std::string lastEmittedInterim_;
    std::string lastActivitySealedNorm_;
    std::string lastActivitySealedAnchor_;
    bool hadInterimInOpenTurn_ = false;
    // Append-only simultaneous translate accumulators for `gemini-4-live-translate`
    std::string liveTransInAccum_;
    std::string liveTransOutAccum_;
    std::string liveTransLastInLang_;
    uint64_t liveTransTurnId_ = 0;
    uint64_t liveTransLastUpdateMs_ = 0;

    std::thread worker_;
};

} // namespace hoverdict
