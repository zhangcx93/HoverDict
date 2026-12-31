#pragma once

#include "audio/audio_codec.h"
#include "caption/caption_types.h"
#include "caption/realtime_interim_stabilizer.h"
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
    OpenAiRealtimeTranscribe,
    BailianRealtimeTranscribe,
    BailianLiveTranslate
};

enum class GeminiLiveWireMode : uint8_t {
    DedicatedTranscribe = 0,
    LiveTranslate = 2
};

inline bool isGeminiRealtimeKind(RealtimeStreamKind k) {
    return k == RealtimeStreamKind::GeminiLiveTranscribe ||
           k == RealtimeStreamKind::GeminiLiveTranslate;
}

inline bool isBailianRealtimeKind(RealtimeStreamKind k) {
    return k == RealtimeStreamKind::BailianRealtimeTranscribe ||
           k == RealtimeStreamKind::BailianLiveTranslate;
}

struct RealtimeSessionConfig {
    RealtimeStreamKind kind = RealtimeStreamKind::None;
    std::string endpoint;
    std::string apiKey;
    std::string modelOverride;
    std::string initialPromptHint;
    std::vector<std::string> initialLanguageCodes;
    std::string targetLanguageCode;
    std::string initialGlossaryHint;
    // Optional session-hygiene overrides (0 = production defaults; overridden in deterministic unit tests).
    uint64_t freshRolloverSoftTokens = 0;  // Default 2,400 cumulative session tokens (~88s) before clean turn-boundary swap
    uint64_t freshRolloverHardTokens = 0;  // Default 4,000 cumulative session tokens (~145s safety ceiling)
    uint64_t stallWatchdogMs = 0;          // Default mid-turn server hang watchdog (0 = never interrupt quiet Auto-VAD)
    uint64_t vocabRefreshMinAgeMs = 0;     // Default 45,000 ms cooldown between Gemini customVocabulary pre-warm refreshes
};

struct RealtimeCaptionCallbacks {
    std::function<void(const CaptionTurnUpdate& update)> onTurnUpdate;
    std::function<void(const std::string& interimText)> onInterimTranscript;
    std::function<void(const std::string& finalText)> onFinalTranscript;
    std::function<void(const std::string& statusText, bool isError)> onStatus;
    std::function<void()> onSessionBoundary;
    std::function<void(const std::string& reason)> onFatalFallbackToRest;
    std::function<void(const std::string& tag, const std::string& payload)> onWireTrace;
};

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
    bool hasVoiceActivityOffset = false;
    uint64_t voiceActivityOffsetMs = 0;
    bool hasModelOutput = false;
    bool hasInputTransObj = false;
    bool hasOutputTransObj = false;
    bool hasResumptionUpdate = false;
    std::string interimText;
    std::string finalText;
    std::string inputLanguageCode;
    std::string outputTransText;
    std::string resumptionHandle;
    bool resumptionValid = false;
    std::string goAwayTimeLeft;
    uint32_t usagePromptTokens = 0;
    uint32_t usageTotalTokens = 0;
};

struct OpenAiRealtimeServerEvent {
    std::string type;
    std::string itemId;
    std::string delta;
    std::string stablePrefix;
    std::string transcript;
    std::string languageCode;
    std::string errorMessage;
    std::string errorCode;
    uint32_t usageTotalTokens = 0;
    bool isFullInterimReplace = false;
    bool hasTranscriptField = false;
};

std::vector<std::string> sanitizeGeminiLanguageCodes(const std::vector<std::string>& rawCodes);
std::string buildGeminiLiveWsUrl(const std::string& endpoint, const std::string& apiKey);
std::string buildOpenAiRealtimeWsUrl(const std::string& endpoint);
bool isBailianInferenceWsAsrModel(const std::string& modelName);
std::string makeBailianInferenceTaskId();
std::string buildBailianRealtimeWsUrl(const std::string& endpoint, const std::string& modelName);
std::string mapTargetLanguageToBcp47(const std::string& targetLang);
std::string mapTargetLanguageToBailianLiveTranslateCode(const std::string& targetLang);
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
                                              const std::string& glossaryHint = {},
                                              const std::vector<std::string>& languageCodes = {});
std::string sanitizeRealtimeGlossaryHint(const std::string& raw, size_t maxBytes = 960);
std::string buildGeminiLiveAudioChunkJson(const int16_t* pcm16Mono16k, size_t sampleCount);
std::string buildGeminiLiveAudioStreamEndJson();
std::string buildGeminiLiveActivityStartJson();
std::string buildGeminiLiveActivityEndJson();
bool parseGeminiLiveServerMessage(const std::string& jsonText, GeminiLiveServerEvent& out);

inline constexpr uint64_t kGeminiLiveAudioMsPerToken = 40ULL;
uint64_t estimateCaptionUtf8Tokens(const std::string& utf8);
bool isRealtimeAuthOrBillingFatalError(const std::string& msg);
bool isSignificantRealtimeVocabUpdate(const std::string& prev, const std::string& next);

std::string buildOpenAiRealtimeSetupJson(const std::string& modelName,
                                         bool useServerVad,
                                         const std::string& promptHint = {});
std::string buildBailianAsrRealtimeSetupJson(const std::string& modelName,
                                             bool useServerVad,
                                             bool minimalSetup,
                                             const std::string& promptHint = {},
                                             const std::vector<std::string>& languageCodes = {});
std::string buildBailianInferenceRunTaskJson(const std::string& modelName,
                                             const std::string& taskId,
                                             bool minimalSetup,
                                             const std::string& promptHint = {},
                                             const std::vector<std::string>& languageCodes = {});
std::string buildBailianInferenceContinueTaskJson(const std::string& taskId,
                                                  const std::string& promptHint);
std::string buildBailianInferenceFinishTaskJson(const std::string& taskId);
std::string buildBailianLiveTranslateSetupJson(const std::string& modelName,
                                               const std::string& targetLanguageCode,
                                               bool minimalSetup,
                                               const std::string& glossaryHint = {});
std::string buildOpenAiRealtimeAudioAppendJson(const int16_t* pcm16Mono24k, size_t sampleCount);
std::string buildOpenAiRealtimeAudioCommitJson();
bool parseOpenAiRealtimeServerMessage(const std::string& jsonText, OpenAiRealtimeServerEvent& out);

struct Upsampler16kTo24k {
    int16_t prevSample = 0;
    int16_t pendingOdd = 0;
    bool hasPrev = false;
    bool hasPendingOdd = false;

    void reset() { prevSample = 0; pendingOdd = 0; hasPrev = false; hasPendingOdd = false; }
    void process(const int16_t* in16k, size_t count, std::vector<int16_t>& out24k);
    void flushTail(std::vector<int16_t>& out24k);
};

// Full-duplex real-time WebSocket ASR / Live-Translate streamer for Gemini Live
// (`gemini-transcribe-live-1`, `gemini-4-live-translate`) and OpenAI Realtime
// (`gpt-live-transcribe`, `gpt-4o-mini-transcribe`). Pure API-driven turn ownership with zero
// content-based splitting or fake turn sealing.
class RealtimeCaptionSession {
public:
    RealtimeCaptionSession();
    ~RealtimeCaptionSession();

    RealtimeCaptionSession(const RealtimeCaptionSession&) = delete;
    RealtimeCaptionSession& operator=(const RealtimeCaptionSession&) = delete;

    void start(const RealtimeSessionConfig& cfg, RealtimeCaptionCallbacks cbs);
    void stop();

    void pushPcm16(const int16_t* samples, size_t count);
    void flushActiveSpeech();
    void updatePromptHint(const std::string& promptHint);
    void updateSessionContext(const std::string& promptHint,
                              const std::vector<std::string>& languageCodes,
                              const std::string& glossaryHint = {});
    void setPaused(bool paused);
    void discardOpenTurn();
    std::vector<int16_t> drainPendingPcm16();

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
        bool hasVoice = false;
        bool isPreRoll = false;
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
        bool bailianInferenceTask = false;
        std::string bailianTaskId;
        size_t bailianTrailingQuietSamples16k = 0;
        size_t bailianUnflushedAudibleSamples16k = 0;
        std::string resumptionHandle;
        bool resumptionCleared = false;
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
    void handleGeminiIncomingJson(const std::shared_ptr<WsConnState>& connState,
                                  const std::string& jsonText,
                                  GeminiLiveWireMode wireMode);
    void handleOpenAiIncomingJson(const std::shared_ptr<WsConnState>& connState,
                                  const std::string& jsonText);
    void handleBailianLiveTranslateIncomingJson(const std::shared_ptr<WsConnState>& connState,
                                                const std::string& jsonText);
    void handleBailianInferenceIncomingJson(const std::shared_ptr<WsConnState>& connState,
                                            const std::string& jsonText);
    bool sendBailianOutboundItem(platform::WebSocketClient& ws,
                                 const std::shared_ptr<WsConnState>& connState,
                                 const OutboundItem& item,
                                 GeminiLiveWireMode wireMode,
                                 const std::string& modelName,
                                 bool useManualCommit,
                                 size_t& ioUncommittedSamples16k);
    void drainBailianInferenceBeforeClose(platform::WebSocketClient& ws,
                                          const std::shared_ptr<WsConnState>& connState,
                                          GeminiLiveWireMode wireMode,
                                          uint64_t maxWaitMs);
    bool evaluateContextRefreshNeed(bool isLiveTrans,
                                    bool nearFreshRollover,
                                    uint64_t sessionStartMs,
                                    uint64_t vocabRefreshMinAgeMs,
                                    uint64_t nowMs,
                                    uint64_t& ioActivePromptSeq,
                                    std::string& ioActivePromptHint,
                                    std::string& ioActiveGlossaryHint,
                                    const std::vector<std::string>& activeLanguageCodes,
                                    uint64_t& outLatestPromptSeq,
                                    std::string& outLatestHintSnap,
                                    std::vector<std::string>& outLatestLangsSnap);
    void flushLiveTranslateAccumIfNeeded(bool force);
    void flushPendingActivityEndIfNeeded(bool force);
    void flushPendingActivityEndLocked(bool force);
    void flushOpenAiPendingItems(bool force);
    void noteClientActivityBoundary(bool isStart);
    bool hasActiveUnfinalizedTurn(GeminiLiveWireMode wireMode);
    uint64_t nextProtocolFlushDeadlineMs(GeminiLiveWireMode wireMode);
    void notifyLoopWake();
    void resetPerConnectionParserState();
    void emitTurnUpdateLocked(const CaptionTurnUpdate& update);
    void noteServerRx(uint64_t nowMs) {
        lastServerRxMs_.store(nowMs, std::memory_order_release);
        serverRxSeq_.fetch_add(1, std::memory_order_acq_rel);
    }

    static constexpr size_t kChunkSamples40Ms  = (kCaptionSampleRate * 40) / 1000;  // 640 samples = 40 ms (Bailian low-latency framing)
    static constexpr size_t kChunkSamples100Ms = (kCaptionSampleRate * 100) / 1000; // 1600 samples = 100 ms
    static constexpr size_t kPreRollChunks = 5;                                     // 500 ms pre-roll protects soft onsets
    static constexpr size_t kMaxQueuedChunks = 80;                                  // 8.0 s buffer covers rollover & cold-start replay

    RealtimeSessionConfig cfg_;
    RealtimeCaptionCallbacks cbs_;

    std::atomic<bool> running_{ false };
    std::atomic<bool> stopRequested_{ false };
    std::atomic<bool> paused_{ false };
    std::atomic<bool> connectCancel_{ false }; // Set on BOTH stop & pause so standby handshakes abort immediately
    std::atomic<bool> connected_{ false };
    std::atomic<bool> hearingSpeech_{ false };
    std::atomic<bool> hasLiveTransAccum_{ false };
    std::atomic<bool> hasOpenAiPendingFlush_{ false };
    std::atomic<uint32_t> silentAudioChunks_{ 99 };
    std::atomic<bool> useManualCommit_{ false };
    std::atomic<bool> manualVadActive_{ false };
    std::atomic<bool> oaiServerInSpeech_{ false };
    std::atomic<uint64_t> serverFinalSeq_{ 0 };
    std::atomic<uint64_t> serverTrueFinalSeq_{ 0 };
    std::atomic<uint64_t> serverVadEndSeq_{ 0 };
    std::atomic<uint64_t> serverTranscriptRxSeq_{ 0 };
    std::atomic<uint64_t> serverRxSeq_{ 0 };
    std::atomic<uint32_t> manualEmptyTurnStreak_{ 0 };
    std::atomic<uint32_t> spokenAeWithoutFinalStreak_{ 0 };
    std::atomic<bool> everGotTrueFinalOnSocket_{ false };
    std::atomic<uint64_t> lastServerRxMs_{ 0 };
    std::atomic<uint64_t> openTurnLastTextChangeMs_{ 0 };
    std::atomic<uint64_t> promptHintSeq_{ 0 };
    std::atomic<uint64_t> turnDiscardedSeq_{ 0 };
    std::atomic<bool> sawServerVadEvent_{ false };
    std::atomic<bool> serverInActivity_{ false };
    std::atomic<bool> hasVadEndAudioOffset_{ false };
    std::atomic<bool> hasVadEndSnapshot_{ false };
    std::atomic<bool> awaitingCommitVadEndOffset_{ false };
    std::atomic<uint64_t> lastVadEndAudioOffsetMs_{ 0 };
    std::atomic<uint64_t> lastVadEndSnapshotMs_{ 0 };
    std::atomic<uint64_t> sessionCumTokens_{ 0 }; // Cumulative per-turn tokens from server `usageMetadata`
    std::atomic<uint64_t> totalAudioSentMs_{ 0 };
    std::atomic<uint64_t> audioSentAtLastUsageMs_{ 0 };
    std::atomic<uint64_t> preUsageAudioAnchorMs_{ 0 };
    std::atomic<uint64_t> openInterimEstTokens_{ 0 };

    mutable std::mutex metaMu_;
    std::string activeModelName_;
    std::string promptHint_;
    std::string glossaryHint_;
    std::vector<std::string> languageCodes_;

    // Audio ingress gate & voice-band speech leveler state (protected by audioMu_)
    std::mutex audioMu_;
    std::vector<int16_t> chunkAccum_;
    std::vector<int16_t> sparePreRollChunk_;
    std::deque<std::vector<int16_t>> preRoll_;
    bool streamAwake_ = false;
    uint32_t silentChunksSinceVoice_ = 0;
    uint32_t activeChunksSinceCommit_ = 0;
    uint32_t bgmDipChunks_ = 0;
    float noiseFloorRms_ = 0.0015f;
    float bgmFloorRms_ = 0.0015f;
    float prevAudibleRms_ = 0.0f;
    float smoothAudibleRms_ = 0.0f;
    AdaptiveSpeechLeveler16k speechLeveler_;

    // Outbound send queue (protected by queueMu_)
    std::mutex queueMu_;
    std::condition_variable queueCv_;
    std::deque<OutboundItem> sendQueue_;
    bool wakeRequested_ = false;
    bool innerWake_ = false;

    // Active / standby socket state & session resumption token (protected by connMu_)
    std::mutex connMu_;
    std::shared_ptr<WsConnState> activeConn_;
    std::shared_ptr<WsConnState> standbyConn_;
    std::string savedResumptionHandle_;

    // Serialized turn emission & parser state (strict lock order: emitMu_ -> parseMu_)
    std::mutex emitMu_;
    std::mutex parseMu_;
    uint64_t nextTurnId_ = 0; // Strictly monotonic across reconnects & rollovers
    uint64_t geminiTurnId_ = 0;
    std::vector<std::string> uncommittedVadSpans_;
    bool vadSpanClosed_ = false;
    std::string lastEmittedInterim_;
    std::string lastInterimLangCode_;
    std::string lastRawGeminiInterim_;
    bool geminiPendingAeWithoutFinal_ = false;
    RealtimeInterimStabilizer geminiStabilizer_;
    RealtimeTailBleedFilter geminiBleedFilter_;
    bool manualTurnAccounted_ = false;
    bool oaiHadOpenInterim_ = false;

    std::unordered_map<std::string, std::string> openaiItemDeltas_;
    std::unordered_map<std::string, RealtimeInterimStabilizer> itemStabilizers_;
    std::unordered_map<std::string, uint64_t> openaiItemTurnIds_;
    std::unordered_map<std::string, std::string> openaiCompleted_;
    std::deque<std::string> openaiItemOrder_;
    std::string activeOpenAiItemId_;
    uint64_t activeOpenAiItemRxMs_ = 0;

    // Append-only simultaneous translate accumulators for `gemini-4-live-translate`
    std::string liveTransInAccum_;
    std::string liveTransOutAccum_;
    std::string liveTransLastInLang_;
    uint64_t liveTransTurnId_ = 0;
    uint64_t liveTransLastUpdateMs_ = 0;
    uint64_t liveTransLastInMs_ = 0;
    bool liveTransInputFinished_ = false;
    bool liveTransOutputFinished_ = false;

    // Multi-turn FIFO slot tracker for Bailian `qwen3.8-livetranslate-flash-realtime`
    struct LiveTransTurnSlot {
        uint64_t turnId = 0;
        std::string userItemId;
        std::string responseId;
        std::string inConfirmed;
        std::string inStash;
        std::string outAccum;
        std::string detectedLang;
        bool inputFinished = false;
        bool outputFinished = false;
        bool hadEmitted = false;
        uint64_t lastUpdateMs = 0;
    };
    std::deque<LiveTransTurnSlot> bailianLtSlots_;
    std::deque<std::string> retiredLtItemIds_;
    std::deque<std::string> retiredLtRespIds_;

    std::thread worker_;
};

} // namespace hoverdict
