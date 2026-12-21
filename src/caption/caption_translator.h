#pragma once

#include "caption/caption_types.h"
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

// Returns true when `text` is ALREADY purely in the user's `targetLanguage` (with no foreign clauses
// to translate, allowing short uppercase acronyms / numbers / occasional single loanword).
// Returns false on mixed-language speech (e.g. Spanish + Chinese when target is Chinese) so foreign
// parts are translated into `targetLanguage` while preserving the user's language intention.
bool captionTextAlreadyPureTargetLang(const std::string& text, const std::string& targetLang);

// Returns true only when `text` could plausibly already be completely in `targetLang`
// (e.g., false for pure Latin text when target is Chinese, preventing false `[SAME]` wipes).
bool captionTextCanPlausiblyBeTargetLang(const std::string& text, const std::string& targetLang);

// Detects when a translator mistakenly echoes foreign `originalText` in its source script
// (e.g., Korean Hangul echoed when target is Chinese) instead of translating it.
bool isUntranslatedCaptionEcho(const std::string& originalText,
                               const std::string& candidateTrans,
                               const std::string& targetLang);

// Returns true if translator output equals the `[SAME]` no-translation-needed sentinel.
bool isSameLanguageCaptionSentinel(const std::string& raw);

struct CaptionLiveDeltaParsed {
    bool mergePrev = false;
    std::vector<CaptionCommittedLine> completed;
    std::string liveOp;
    std::string liveText;
};

// Parses Gemini `CaptionLiveDelta` structured output (standard or compact Helium keys).
bool parseCaptionLiveDeltaJson(const std::string& raw,
                               CaptionLiveDeltaParsed& out,
                               const std::string& fallbackOrig = {},
                               const std::string& fallbackPrevOrig = {});

// Incremental partial extractor for streaming SSE chunks of `CaptionLiveDelta` JSON (when `completed` is empty).
bool tryExtractCaptionLiveDeltaPartial(const std::string& raw, std::string& outOp, std::string& outText);

struct CaptionLocalLinesParsed {
    bool sameLang = false;
    bool mergePrev = false;
    std::vector<CaptionCommittedLine> lines;
};

// Parses local GBNF `CaptionLocalLines` structured output (`{"same_lang":bool,"lines":[{"o","t"}]}`).
bool parseCaptionLocalLinesJson(const std::string& raw, CaptionLocalLinesParsed& out);

// Streams `lines[0].t` token-by-token when `same_lang` is false and `lines[0].o` covers `fullInputOrig`
// (single-line update); holds partials cleanly when the model is splitting into >= 2 subtitle lines.
bool tryExtractCaptionLocalLinesPartial(const std::string& raw,
                                        const std::string& fullInputOrig,
                                        std::string& outPartialTrans);

// Compact system prompts for Gemini `CaptionLiveDelta`, Helium compact delta, local `CaptionLocalLines`, and plain-text live translation.
std::string buildGeminiLiveDeltaSystemPrompt(const std::string& destLang, const std::string& sceneContextBlock);
std::string buildGeminiHeliumDeltaSystemPrompt(const std::string& destLang, const std::string& sceneContextBlock);
std::string buildLocalCaptionLinesSystemPrompt(const std::string& destLang, const std::string& sceneContextBlock);
std::string buildFastCaptionTranslateSystemPrompt(const std::string& destLang,
                                                  bool allowSameSentinel,
                                                  const std::string& sceneContextBlock,
                                                  bool hasDraft);
std::string cleanTranslatedCaptionOutput(std::string raw, bool streamingPartial = false);

struct CaptionTranslateTarget {
    std::string endpoint;
    std::string model;
    std::string interimModel;  // Optional fast model for speculative (!isFinal) live drafts
    std::string fallbackModel;
    std::string apiKey;
    bool isDedicatedMt = false;
    bool isBuiltinLocal = false;
    std::string targetLanguage;
    std::vector<std::string> sourceLanguages;
    bool useLocalLinesSchema = false; // True on BuiltinLocal / ExternalLocal non-MT llama-server endpoints
};

struct CaptionTranslateJob {
    uint64_t segId = 0;
    uint64_t sessionGen = 0;
    std::string originalText;
    std::string priorContextSentence;     // Compact multi-turn bilingual read-only context for cloud continuity
    std::string existingTranslationDraft; // Existing visible draft so extensions preserve opening words smoothly
    bool isFinal = true;                  // Finalized sentences always have priority over speculative interim drafts
    CaptionTranslateTarget target;
    std::string sceneContextBlock;        // Accumulated `<scene>` topic & glossary card (prefix-cached in system prompt)
    std::vector<CaptionCommittedLine> priorDialoguePairs; // Native multi-turn `{orig, trans}` pairs for local chat history
    uint64_t prevMergeSegId = 0;          // Immediately preceding finalized row eligible for LLM-driven merge auto-correction
    std::string prevMergeOriginal;        // Exact text of `prevMergeSegId` at dispatch time
};

struct CaptionTranslateCallbacks {
    using PrepareLocalLlmFn = std::function<bool(const AppConfig& cfg,
                                                 const std::atomic<bool>* cancelFlag,
                                                 std::shared_ptr<void>& outGuard,
                                                 std::string& outError)>;

    PrepareLocalLlmFn prepareLocalLlm;
    // Called incrementally as streaming translation tokens arrive.
    std::function<void(uint64_t sessionGen, uint64_t segId, const std::string& partialTrans, bool isFinalJob)> onPartial;
    // Called when translation completes (or fails).
    std::function<void(uint64_t sessionGen, uint64_t segId, bool ok, const std::string& finalTrans,
                       bool isFinalJob, const std::string& error)> onFinished;
    // Called when Gemini `CaptionLiveDelta` or local `CaptionLocalLines` commits >= 1 subtitle lines
    // (or merges `<speech>` onto `prevMergeSegId` as LLM-driven auto-correction).
    std::function<void(uint64_t sessionGen, uint64_t segId,
                       uint64_t prevMergeSegId, const std::string& prevMergeOrig, bool mergePrev,
                       const std::vector<CaptionCommittedLine>& completed,
                       const std::string& sentFullOrig, const std::string& sentTailOrig,
                       const std::string& liveTrans, bool liveSameLang, bool isFinalJob,
                       const std::string& targetLang, const std::string& model)> onCommittedSplit;
};

// Non-blocking concurrent streaming translation worker pool for Live Caption.
// Completely decouples translation from Stage-1 ASR so slow sentences never stall incoming speech,
// runs up to 5 concurrent HTTP/2 SSE translations on cloud endpoints (1 serialized slot on local GPUs),
// prioritizes finalized sentences over speculative interim updates, and cancels stale in-flight jobs immediately.
class CaptionTranslationPool {
public:
    static constexpr size_t kPoolThreads = 5;

    CaptionTranslationPool();
    ~CaptionTranslationPool();

    CaptionTranslationPool(const CaptionTranslationPool&) = delete;
    CaptionTranslationPool& operator=(const CaptionTranslationPool&) = delete;

    void configure(const AppConfig& cfg, CaptionTranslateCallbacks cbs);

    // Non-blocking submit: coalesces pending updates & cancels stale in-flight speculative jobs for `job.segId`.
    void submit(CaptionTranslateJob job);

    // Cancels all queued and in-flight jobs for a single segment (e.g. when the segment's finalized text
    // resolves as pure target language so an earlier speculative translation cannot land late and overwrite it).
    void cancelSegment(uint64_t sessionGen, uint64_t segId, bool markFinal);

    // Cancels all in-flight and pending jobs immediately (non-blocking) for a new session or display-mode switch.
    void resetSession(uint64_t newSessionGen);

    // Seeds a freshly opened live tail segment's cache after `onCommittedSplit` advances the turn cursor.
    void seedSegmentCache(uint64_t sessionGen, uint64_t segId, const std::string& origText,
                          const std::string& targetLang, const std::string& model,
                          const std::string& translation);

    bool hasActiveWork() const;

private:
    struct QueuedEntry {
        CaptionTranslateJob job;
        uint64_t revision = 0;
        uint64_t epoch = 0;
    };

    struct InFlightSlot {
        uint64_t segId = 0;
        uint64_t revision = 0;
        bool isFinal = false;
        std::string origNormKey;
        std::string targetLang;
        std::string model;
        std::shared_ptr<std::atomic<bool>> cancel;
        std::shared_ptr<std::atomic<bool>> promotedFinal;
    };

    struct CompletedSegCache {
        std::string origText;
        std::string origNormKey;
        std::string targetLang;
        std::string model;
        std::string translation;
    };

    void ensureWorkersStartedLocked();
    void workerMain();
    bool popNextJob(QueuedEntry& outEntry,
                    std::shared_ptr<std::atomic<bool>>& outCancel,
                    std::shared_ptr<std::atomic<bool>>& outPromotedFinal);
    std::string resolveEffectiveModelLocked(const std::string& endpoint,
                                            const std::string& requestedModel) const;

    mutable std::mutex mu_;
    std::condition_variable cv_;

    AppConfig cfgSnap_;
    CaptionTranslateCallbacks cbs_;
    uint64_t activeSessionGen_ = 0;
    uint64_t poolEpoch_ = 1;
    bool exit_ = false;

    std::deque<QueuedEntry> pending_;
    std::unordered_map<uint64_t, uint64_t> latestRevBySeg_;
    std::unordered_map<uint64_t, uint64_t> latestFinalRevBySeg_;
    std::unordered_map<uint64_t, uint64_t> latestAppliedRevBySeg_;
    std::unordered_map<uint64_t, uint32_t> consecutiveSpecCancelsBySeg_;
    std::unordered_map<uint64_t, CompletedSegCache> completedBySeg_;
    std::unordered_map<std::string, std::string> activeModelFallback_;
    std::vector<InFlightSlot> inFlight_;
    size_t activeLocalCount_ = 0;

    std::vector<std::thread> workers_;
};

} // namespace hoverdict
