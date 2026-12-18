#pragma once

#include "audio/audio_codec.h"
#include "caption/caption_reconciler.h"
#include "caption/speech_runtime.h"
#include "caption/vad_chunker.h"
#include "common/types.h"

#include <atomic>
#include <functional>
#include <string>

namespace hoverdict {

enum class CaptionRouteKind : uint8_t {
    Unconfigured = 0,
    RealtimeGeminiLive,     // WebSocket BidiGenerateContent (gemini-transcribe-live-1) + Concurrent Async SSE Translate
    RealtimeOpenAi,         // WebSocket /v1/realtime?intent=transcription (gpt-live-transcribe) + Concurrent Async SSE Translate
    SinglePassCloudAudio,   // OpenRouter / OpenAI *-audio* / WS-fallback REST (concurrent pipelined Audio -> O:/T:)
    SinglePassLocalOmni,    // Built-in or External Gemma 4 E2B/E4B / Voxtral / Qwen-Omni (1 RTT Audio -> O:/T:)
    TwoStageOpenAiCloud,    // OpenAI /v1/audio/transcriptions fallback + Async Concurrent Translate Pool
    TwoStageLocalSpeech     // On-demand local Qwen3-ASR (port 18082) + Async Concurrent Translate Pool
};

struct ResolvedCaptionRoute {
    CaptionRouteKind kind = CaptionRouteKind::Unconfigured;
    InstalledModel localSpeechModel;
    std::string primaryEndpoint;
    std::string primaryModel;
    std::string primaryApiKey;
    std::string translateEndpoint;
    std::string translateModel;
    std::string translateInterimModel; // Optional ultra-fast model for speculative live interim drafts
    std::string translateFallbackModel;
    std::string translateApiKey;
    bool translateIsDedicatedMt = false;
    std::string providerBadge;
};

// Pure route resolver (exposed for deterministic unit testing).
ResolvedCaptionRoute resolveCaptionRoute(const AppConfig& cfg,
                                         const ModelManager& modelMgr);

struct CaptionTurnCallbacks {
    // Invoked immediately when Stage-1 ASR produces raw transcript before Stage-2 translation finishes.
    std::function<void(const std::string& draftOriginal)> onOriginalDraft;
    // Invoked incrementally as `R: / O: / T:` tokens stream in.
    std::function<void(const ParsedCaptionTurn& partialTurn)> onStreamingUpdate;
    // Invoked if lazy model loading / downloading emits progress status.
    std::function<void(const std::string& statusText)> onStatus;
};

struct CaptionTurnOutcome {
    bool ok = false;
    ParsedCaptionTurn finalTurn;
    std::string errorMessage;
};

// Executes one speech chunk through the resolved REST or local caption pipeline.
// When `activeSentenceDraft` is non-empty, extends & auto-corrects that incomplete sentence in place.
// When `skipStage2Translation` is true, two-stage routes return immediately after Stage-1 ASR so
// CaptionTranslationPool can translate concurrently without stalling subsequent speech.
CaptionTurnOutcome executeCaptionChunk(const AppConfig& cfg,
                                       const ResolvedCaptionRoute& route,
                                       const SpeechAudioChunk& audioChunk,
                                       CaptionDisplayMode displayMode,
                                       const std::string& rollingContextBlock,
                                       const std::string& asrContinuationPrompt,
                                       SpeechRuntimeRunner* speechRuntime,
                                       const std::function<bool(const AppConfig&, const std::atomic<bool>*,
                                                                std::shared_ptr<void>&, std::string&)>& prepareLocalLlm,
                                       const CaptionTurnCallbacks& cbs,
                                       const std::atomic<bool>* cancelFlag,
                                       const std::string& activeSentenceDraft = {},
                                       const std::string& activeTranslationDraft = {},
                                       bool skipStage2Translation = false,
                                       const std::string& sceneContextBlock = {},
                                       const std::string& asrContextHint = {});

} // namespace hoverdict
