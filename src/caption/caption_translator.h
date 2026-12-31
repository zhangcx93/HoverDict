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

// Joins retired worker threads outside `mu` while guarding against self-join if invoked from a retiring thread.
inline void reapRetiredCaptionThreads(std::mutex& mu, std::vector<std::thread>& retired) {
    std::vector<std::thread> toJoin;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (retired.empty()) return;
        toJoin.swap(retired);
    }
    const auto selfId = std::this_thread::get_id();
    for (auto& t : toJoin) {
        if (!t.joinable()) continue;
        if (t.get_id() == selfId) {
            std::lock_guard<std::mutex> lk(mu);
            retired.push_back(std::move(t));
        } else {
            t.join();
        }
    }
}

// Returns true when `text` is ALREADY purely in the user's `targetLanguage` (plain-text/MT fallback routes only).
bool captionTextAlreadyPureTargetLang(const std::string& text, const std::string& targetLang);

// Returns true only when `text` could plausibly already be completely in `targetLang`.
bool captionTextCanPlausiblyBeTargetLang(const std::string& text, const std::string& targetLang);

// Detects when a plain-text translator mistakenly echoes foreign `originalText` instead of translating it.
bool isUntranslatedCaptionEcho(const std::string& originalText,
                               const std::string& candidateTrans,
                               const std::string& targetLang);

// Returns true if translator output equals an explicit `[SAME]` no-translation-needed sentinel.
bool isSameLanguageCaptionSentinel(const std::string& raw);

struct CaptionLiveDeltaParsed {
    bool mergePrev = false;
    std::vector<CaptionCommittedLine> completed;
    std::string liveOp;
    std::string liveText;
};

// Parses Gemini `CaptionLiveDelta` output: supports BOTH the ultra-compact Helium flat line-tagged protocol
// (`P` / `O:` / `T:` / `A:` / `R:` / `K` / `S`) AND schema-enforced Gemini JSON.
bool parseCaptionLiveDeltaJson(const std::string& raw,
                               CaptionLiveDeltaParsed& out,
                               const std::string& fallbackOrig = {},
                               const std::string& fallbackPrevOrig = {},
                               bool isFinal = true);

// Incremental partial extractor for streaming SSE chunks of `CaptionLiveDelta` (Helium tagged lines
// stream from token #2 on BOTH live `A:`/`R:` AND single-line finals `T:`; JSON uses proper top-level lexing).
bool tryExtractCaptionLiveDeltaPartial(const std::string& raw, std::string& outOp, std::string& outText);

struct CaptionLocalLinesParsed {
    bool sameLang = false;
    bool mergePrev = false;
    std::vector<CaptionCommittedLine> lines;
};

// Parses local GBNF `CaptionLocalLines` structured output (`{"same_lang":bool,"lines":[{"o","t"}]}`).
bool parseCaptionLocalLinesJson(const std::string& raw, CaptionLocalLinesParsed& out);

// Streams `lines[0].t` token-by-token when `same_lang` is false and `lines[0].o` covers `fullInputOrig`.
bool tryExtractCaptionLocalLinesPartial(const std::string& raw,
                                        const std::string& fullInputOrig,
                                        std::string& outPartialTrans);

// Compact system prompts for Gemini `CaptionLiveDelta`, Helium flat line-tagged delta, local `CaptionLocalLines`, and plain-text live translation.
std::string buildGeminiLiveDeltaSystemPrompt(const std::string& destLang, const std::string& sceneContextBlock);
std::string buildGeminiHeliumDeltaSystemPrompt(const std::string& destLang, const std::string& sceneContextBlock);
std::string buildLocalCaptionLinesSystemPrompt(const std::string& destLang, const std::string& sceneContextBlock);
std::string buildFastCaptionTranslateSystemPrompt(const std::string& destLang,
                                                  bool allowSameSentinel,
                                                  const std::string& sceneContextBlock);
std::string cleanTranslatedCaptionOutput(std::string raw, bool streamingPartial = false);

struct CaptionTranslateTarget {
    std::string endpoint;
    std::string model;
    std::string fallbackModel;
    std::string apiKey;
    bool isDedicatedMt = false;
    bool isBuiltinLocal = false;
    bool isLocalServer = false; // True on BuiltinLocal, ExternalLocal (including LAN Ollama), or loopback URLs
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
    std::string sceneContextBlock;        // Accumulated `<scene>` topic & glossary card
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
// prioritizes finalized sentences over speculative interim updates, and serializes monotonic callback delivery.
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

    // Cancels all queued and in-flight jobs for a single segment (optionally bounded by `maxRev`).
    void cancelSegment(uint64_t sessionGen, uint64_t segId, bool markFinal, uint64_t maxRev = 0);

    // Cancels all in-flight and pending jobs immediately (non-blocking) for an active session reset.
    void resetSession(uint64_t newSessionGen);

    // Stops the session (`sessionActive_ = false`), cancels queue/inFlight_, and retires idle workers immediately (0ms).
    void stopSession(uint64_t newSessionGen);

    void shutdownBlocking();
    void reapRetiredThreads();
    size_t liveWorkerCount() const;
    bool hasUnreapedWorkers() const;
    void setIdleTimeoutMsForTests(uint32_t ms);
    void setForceCloudConcurrencyForTests(bool force);
    void setOnWorkerRetired(std::function<void()> fn);

    // Seeds a freshly opened live tail segment's cache after `onCommittedSplit` advances the turn cursor.
    // Pass `fromHeldMultiLine = true` when seeding a held single-row preview so a subsequent `FINAL`
    // is NOT short-circuited into skipping multi-line semantic segmentation!
    void seedSegmentCache(uint64_t sessionGen, uint64_t segId, const std::string& origText,
                          const std::string& targetLang, const std::string& model,
                          const std::string& translation, bool fromHeldMultiLine = false,
                          uint64_t maxRev = 0);

    // Returns the process-monotonic job revision currently firing a callback on this thread (0 outside callbacks).
    uint64_t currentCallbackRevision() const;

    bool isSegmentInFlight(uint64_t segId) const;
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
        bool isStructuredSegmenter = false;
        uint64_t prevMergeSegId = 0;
        std::string origRawText;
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
        uint64_t prevMergeSegId = 0;
        bool fromHeldMultiLine = false;
        bool fromPlainAdapter = false;
    };

    struct StreamedSegDraft {
        std::string origText;
        std::string transText;
        std::string targetLang;
        std::string model;
        uint64_t revision = 0;
    };

    struct WorkerNode {
        std::thread thread;
        std::condition_variable cv;
    };

    void wakeIdleWorkersLocked(size_t count = 1);
    void wakeAllIdleWorkersLocked();
    void resetQueueAndCachesLocked();
    int findBestRunnablePendingLocked() const;
    size_t countRunnablePendingLocked() const;
    void scaleWorkersLocked();
    void workerMain(WorkerNode* selfNode);
    bool popNextJob(WorkerNode* selfNode,
                    bool& inOutWasBusy,
                    QueuedEntry& outEntry,
                    std::shared_ptr<std::atomic<bool>>& outCancel,
                    std::shared_ptr<std::atomic<bool>>& outPromotedFinal);
    std::string resolveEffectiveModelLocked(const std::string& endpoint,
                                            const std::string& requestedModel) const;

    mutable std::mutex mu_;
    std::mutex cbEmitMu_; // Lock order: cbEmitMu_ -> stateMu_ -> mu_ (serializes monotonic callbacks)
    std::condition_variable retiredCv_;
    std::vector<WorkerNode*> idleWorkers_; // LIFO (MRU) idle stack so single-job traffic reuses 1 hot worker and lets excess burst threads retire

    AppConfig cfgSnap_;
    CaptionTranslateCallbacks cbs_;
    uint64_t activeSessionGen_ = 0;
    uint64_t poolEpoch_ = 1;
    uint64_t nextJobRev_ = 0; // Strictly process-monotonic across all segments, sessions, and map prunings
    bool sessionActive_ = false;
    bool exit_ = false;
    uint32_t idleTimeoutMs_ = 12000;
    bool forceCloudConcurrencyForTests_ = false;

    std::deque<QueuedEntry> pending_;
    std::unordered_map<uint64_t, uint64_t> latestRevBySeg_;
    std::unordered_map<uint64_t, uint64_t> latestFinalRevBySeg_;
    std::unordered_map<uint64_t, uint64_t> latestAppliedRevBySeg_;
    std::unordered_map<uint64_t, CompletedSegCache> completedBySeg_;
    std::unordered_map<uint64_t, StreamedSegDraft> streamedBySeg_;
    std::unordered_map<std::string, std::string> activeModelFallback_;
    std::vector<InFlightSlot> inFlight_;
    size_t activeLocalCount_ = 0;
    size_t liveWorkers_ = 0;
    size_t busyWorkers_ = 0;

    std::vector<std::unique_ptr<WorkerNode>> workers_;
    std::vector<std::thread> retiredWorkers_;
    std::function<void()> onWorkerRetired_;
};

} // namespace hoverdict
