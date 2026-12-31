#pragma once

#include "audio/audio_codec.h"
#include "caption/caption_text_format.h"
#include "caption/speech_runtime.h"
#include "caption/vad_chunker.h"
#include "common/types.h"

#include <atomic>
#include <functional>
#include <string>

namespace hoverdict {

struct CaptionSessionContext;
struct RealtimeSessionConfig;

enum class CaptionRouteKind : uint8_t {
    Unconfigured = 0,
    RealtimeGeminiLive,     // WebSocket BidiGenerateContent (gemini-transcribe-live-1) + Concurrent Async SSE Translate
    RealtimeOpenAi,         // WebSocket /v1/realtime?intent=transcription (gpt-live-transcribe) + Concurrent Async SSE Translate
    RealtimeBailian,        // WebSocket /api-ws/v1/inference (qwen-audio-3.1-asr-flash-streaming) or /api-ws/v1/realtime (qwen3.8-livetranslate-flash-realtime)
    SinglePassCloudAudio,   // OpenRouter / OpenAI *-audio* / WS-fallback REST (concurrent pipelined Audio -> O:/T:)
    SinglePassLocalOmni,    // Built-in or External Gemma 4 E2B/E4B / Voxtral / Qwen-Omni (1 RTT Audio -> O:/T:)
    TwoStageOpenAiCloud,    // OpenAI /v1/audio/transcriptions (or Bailian qwen-audio-3.1-asr-flash) fallback + Async Translate Pool
    TwoStageLocalSpeech     // On-demand local Qwen3-ASR (port 18082) + Async Concurrent Translate Pool
};

struct ResolvedCaptionRoute {
    CaptionRouteKind kind = CaptionRouteKind::Unconfigured;
    InstalledModel localSpeechModel;
    std::string externalSpeechEndpoint; // Non-empty when TwoStageLocalSpeech targets an external ASR API
    std::string externalSpeechModel;
    std::string externalSpeechApiKey;
    std::string primaryEndpoint;
    std::string primaryModel;
    std::string primaryApiKey;
    std::string translateEndpoint;
    std::string translateModel;
    std::string translateFallbackModel;
    std::string translateApiKey;
    bool translateIsDedicatedMt = false;
    std::string providerBadge;
};

bool isRealtimeCaptionRouteKind(CaptionRouteKind k);
bool routeSupportsRealtimeLiveTranslate(CaptionRouteKind k);
std::string buildRealtimeRouteSessionConfig(const AppConfig& cfg,
                                            const ResolvedCaptionRoute& route,
                                            CaptionDisplayMode dispMode,
                                            const CaptionSessionContext& initCtx,
                                            RealtimeSessionConfig& outCfg);
std::string formatLiveTranslateGlossaryContext(const CaptionSessionContext& ctx);

// Pure route resolver (exposed for deterministic unit testing).
ResolvedCaptionRoute resolveCaptionRoute(const AppConfig& cfg,
                                         const ModelManager& modelMgr);

// Resolves an OpenAI-compatible `/v1/audio/transcriptions` (or whisper.cpp `/inference`) URL
// while preserving explicit `/audio/transcriptions` and `/inference` paths verbatim.
std::string buildAudioTranscriptionsUrl(const std::string& chatOrBaseEndpoint);

// Shared OpenAI-compatible `/v1/audio/transcriptions` multipart uploader used by both
// OpenAI REST fallback and local/external speech multipart transcription.
bool executeAudioTranscriptionsMultipart(const std::string& chatOrBaseEndpoint,
                                         const std::string& transcribeModel,
                                         const std::string& apiKey,
                                         const EncodedAudioChunk& enc,
                                         const std::string& promptHint,
                                         int timeoutMs,
                                         const std::atomic<bool>* cancelFlag,
                                         std::string& outTranscript,
                                         std::string& outError,
                                         bool sendTemperatureZero = false);

// Lightweight live probe of an External ASR endpoint/model using a short silent 16kHz WAV clip.
bool testExternalAsrConnection(const AppConfig& cfg,
                               std::string& outError,
                               const std::atomic<bool>* cancelFlag = nullptr,
                               int timeoutMs = 15000);

struct CaptionTurnCallbacks {
    std::function<void(const std::string& draftOriginal)> onOriginalDraft;
    std::function<void(const ParsedCaptionTurn& partialTurn)> onStreamingUpdate;
    std::function<void(const std::string& statusText)> onStatus;
};

struct CaptionTurnOutcome {
    bool ok = false;
    ParsedCaptionTurn finalTurn;
    std::string errorMessage;
};

// Executes one speech chunk through the resolved REST or local-omni fallback pipeline.
// Two-stage routes return immediately after Stage-1 ASR so CaptionTranslationPool translates concurrently.
CaptionTurnOutcome executeCaptionChunk(const AppConfig& cfg,
                                       const ResolvedCaptionRoute& route,
                                       const SpeechAudioChunk& audioChunk,
                                       CaptionDisplayMode displayMode,
                                       const std::string& rollingContextBlock,
                                       const std::string& asrContinuationPrompt,
                                       const std::function<bool(const AppConfig&, const std::atomic<bool>*,
                                                                std::shared_ptr<void>&, std::string&)>& prepareLocalLlm,
                                       const CaptionTurnCallbacks& cbs,
                                       const std::atomic<bool>* cancelFlag,
                                       const std::string& activeSentenceDraft = {},
                                       const std::string& activeTranslationDraft = {},
                                       const std::string& sceneContextBlock = {},
                                       const std::string& asrContextHint = {});

} // namespace hoverdict
