#pragma once

#include "ai/ai_chat_transport.h"
#include "caption/caption_translator.h"
#include "caption/caption_types.h"

#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict {

// Exhaustive Stage-2 translation & segmentation wire adapter variants.
// Each adapter owns ONLY its backend-specific prompt/history construction, streaming partial
// token extraction, and raw wire parsing into `CaptionStage2WireParsed`. All post-parse
// semantic hygiene (`merge_prev` repair, unmarked same-language vs foreign-echo handling,
// live-vs-final split promotion, and 1:1 multi-sentence fallback splitting) runs in one
// shared backend-agnostic pipeline (`resolveCaptionStage2Decision`).
enum class CaptionStage2AdapterKind : uint8_t {
    HeliumTaggedDelta = 0, // Gemini Helium: flat tagged lines (`P` / `O:` / `T:` / `A:` / `R:` / `K` / `S`)
    CloudJsonDelta,        // Gemini Native (non-Helium): `CaptionLiveDelta` structured JSON
    LocalStructuredLines,  // BuiltinLocal & ExternalLocal (llama-server, Ollama, LM Studio, vLLM): `CaptionLocalLines` JSON
    DedicatedMtPlain,      // Dedicated MT (`Hy-MT3`, `TranslateGemma`, `Qwen-MT`): plain-text MT prompt
    GenericCloudPlain      // Generic OpenAI-compatible / DeepSeek plain-text `<text>` / `<draft>` / `[SAME]`
};

CaptionStage2AdapterKind selectCaptionStage2Adapter(const CaptionTranslateTarget& target,
                                                    const std::string& activeModel,
                                                    bool isFinal = true,
                                                    uint64_t prevMergeSegId = 0);

inline bool isStructuredStage2Adapter(CaptionStage2AdapterKind kind) {
    return kind == CaptionStage2AdapterKind::HeliumTaggedDelta ||
           kind == CaptionStage2AdapterKind::CloudJsonDelta ||
           kind == CaptionStage2AdapterKind::LocalStructuredLines;
}

std::string joinCaptionPrevAndCurSource(const std::string& prev, const std::string& cur);

bool applyCaptionMergePrevAutoPrepend(bool mergePrev,
                                      std::vector<CaptionCommittedLine>& ioLines,
                                      const std::string& fallbackOrig,
                                      const std::string& fallbackPrevOrig,
                                      const std::string& liveReplaceText,
                                      std::string* ioLiveOpStr = nullptr,
                                      std::string* ioLiveText = nullptr);

struct CaptionStage2RequestInput {
    std::string originalText;
    std::string priorContextSentence;
    std::vector<CaptionCommittedLine> priorDialoguePairs;
    std::string sceneContextBlock;
    uint64_t prevMergeSegId = 0;
    std::string prevMergeOriginal;
    std::string prevOrigForDelta;
    std::string prevTransForDelta;
    std::string existingTranslationDraft;
    std::string destLang;
    std::string activeModel;
    bool needFinalSplit = false;
};

// Builds the backend-specific `ChatCallRequest` body (`systemPrompt`, `userText`, `historyTurns`, `schema`).
void buildCaptionStage2AdapterRequest(CaptionStage2AdapterKind adapter,
                                      const CaptionStage2RequestInput& in,
                                      bool includeDraft,
                                      bool permitSame,
                                      ai_detail::ChatCallRequest& ioReq,
                                      bool& outSentDraft);

// Extracts a streaming partial translation preview appropriate for the active wire adapter,
// suppressing verbatim source echoes and protocol/XML/sentinel framing prefixes.
bool tryExtractCaptionStage2StreamingPartial(CaptionStage2AdapterKind adapter,
                                             const std::string& rawAcc,
                                             const CaptionStage2RequestInput& in,
                                             bool sentDraft,
                                             std::string& outPartialText);

enum class CaptionLiveTailOp : uint8_t {
    None = 0,
    Keep,
    Append,
    Replace,
    AlreadyTargetLanguage
};

// Canonical wire-parsed representation emitted by all Stage-2 backend adapters.
struct CaptionStage2WireParsed {
    bool parsedStructured = false;      // True when structured JSON or tagged-line wire format parsed cleanly
    bool hasExplicitLiveTail = false;   // True for delta protocols (`completed[]` + separate `liveOp`/`liveText`)
    bool explicitSameLanguage = false;  // Whole-turn `[SAME]` / `same_lang: true` / `S`
    bool mergePrev = false;
    std::vector<CaptionCommittedLine> lines; // `completed[]` on delta protocols; partition `lines[]` on local lines
    CaptionLiveTailOp liveOp = CaptionLiveTailOp::None;
    std::string liveText;
    std::string plainFallbackText;      // Populated when output is plain text (non-structured or unparsed non-leak)
};

void parseCaptionStage2WireOutput(CaptionStage2AdapterKind adapter,
                                  const std::string& rawResult,
                                  const CaptionStage2RequestInput& in,
                                  bool isFinalJob,
                                  CaptionStage2WireParsed& outParsed);

struct CaptionStage2Decision {
    enum class Action : uint8_t {
        EmitFinished = 0,
        EmitCommittedSplit,
        HoldNoop,
        RetryWithoutDraft,
        RetryStrictTargetLanguage
    };

    Action action = Action::EmitFinished;
    bool didMergePrev = false;
    bool isSameLang = false;
    bool suppressedEcho = false;
    bool liveTailSameLang = false;
    std::string finalTrans;
    std::vector<CaptionCommittedLine> committedSplit;
};

// Backend-agnostic post-parse semantic reconciliation shared across all cloud and local models.
CaptionStage2Decision resolveCaptionStage2Decision(const CaptionStage2WireParsed& parsed,
                                                   const CaptionStage2RequestInput& in,
                                                   bool sentDraftInReq,
                                                   bool allowSameSentinel,
                                                   bool isFinalJob,
                                                   bool canRetryDraftSame,
                                                   bool canRetryForeignEcho,
                                                   bool allowVerbatimEchoRetry);

} // namespace hoverdict
