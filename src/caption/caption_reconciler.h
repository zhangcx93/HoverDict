#pragma once

#include "caption/caption_types.h"
#include "common/utf8.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace hoverdict {

struct ParsedCaptionTurn {
    std::string revisePrevOrig;
    std::string original;
    std::string translation;
    bool sawStructuredTag = false;
    bool explicitlyEmpty = false; // e.g. "[SILENCE]" / empty O: on non-speech noise
};

struct PreparedCaptionTurn {
    uint64_t targetSegmentId = 0;
    bool extendingExistingSegment = false;
    std::string activeOriginalPrefix;
    std::string activeTranslationPrefix;
    std::string rollingContextBlock;
    std::string asrContinuationPrompt;
};

struct RealtimeSegmentAction {
    uint64_t segId = 0;
    std::string original;
    std::string priorContext;
    std::string existingTranslation;
    bool isFinal = false;
};

// Splits a multi-sentence spoken transcript cleanly at sentence-ending punctuation
// while preserving decimal numbers, ellipses, smart quotes, and common abbreviations (Dr., U.S., e.g.).
std::vector<std::string> splitCaptionSentences(const std::string& text);

// Cleans raw ASR / Audio-LLM transcript or translation output: strips <think>...</think>,
// Qwen3-ASR "language <Name>" preamble, rich-text LaTeX/Markdown, and non-speech hallucination markers.
std::string sanitizeCaptionTranscript(std::string raw,
                                      bool streamingPartial = false,
                                      bool isTranslation = false);

// Joins `existingPrefix` and `newSlice` while deduplicating 1-5 overlapping boundary words/characters.
std::string joinOverlapDedupedTranscript(const std::string& existingPrefix, const std::string& newSlice);

// Reconciles an active-sentence extension response (handles both full-sentence auto-correction and delta-only replies,
// holding `prevOrig`/`prevTrans` steady while early streaming tokens are still traversing the existing prefix).
ParsedCaptionTurn reconcileExtendedSentenceTurn(const std::string& prevOrig,
                                                const std::string& prevTrans,
                                                const ParsedCaptionTurn& incoming,
                                                bool isFinal);

// Rejects physically impossible speech rates and degenerate Latin/CJK repetition loops on short noise clips.
bool isPlausibleSpeechForAudioDuration(const std::string& candidateOrig,
                                       const std::string& priorPrefixOrig,
                                       double clipDurationSec);

// Parses incremental or complete `R: / O: / T:` line-protocol output from streaming SSE deltas.
ParsedCaptionTurn parseCaptionProtocolText(const std::string& rawAcc,
                                           CaptionDisplayMode mode,
                                           bool streamingPartial = false);

// Splits an overly long run-on spoken clause into <= 2 balanced display-sized clause couplets.
std::vector<CaptionSegment> splitLongCaptionClauseIfNeeded(const CaptionSegment& seg,
                                                           size_t maxLatinChars = 118,
                                                           size_t maxCjkCodepoints = 48);

// Thread-compatible stateful transcript ring buffer & progressive sentence-flow builder.
class CaptionReconciler {
public:
    static constexpr size_t kMaxSegments = 200;

    void clear();

    uint64_t beginSegment(bool isContinuation, uint64_t nowMs);
    uint64_t allocatePendingSegmentId() { return nextId_++; }

    // Decides whether the next audio slice should extend & auto-correct the current incomplete tail sentence
    // in place (only when no newer segment ID was allocated and `allowExtendTail` is true) or start a new row.
    // When `allowExtendStreamingTail` is true, permits extending a tail whose `streaming` flag is set only
    // because asynchronous Stage-2 translation is still in flight (with no peer ASR worker owning it).
    PreparedCaptionTurn prepareTurnContext(bool chunkIsContinuation,
                                           uint64_t nowMs,
                                           bool allowExtendTail = true,
                                           bool allowExtendStreamingTail = false);

    bool upsertStreamingSegment(uint64_t segId,
                                bool isContinuation,
                                const ParsedCaptionTurn& parsed,
                                uint64_t nowMs);

    void updateStreamingSegment(uint64_t segId,
                                const ParsedCaptionTurn& parsed,
                                uint64_t nowMs);

    bool upsertSegmentOriginalDraft(uint64_t segId,
                                    bool isContinuation,
                                    const std::string& origDraft,
                                    bool stillStreaming,
                                    uint64_t nowMs);

    void setSegmentOriginalDraft(uint64_t segId,
                                 const std::string& origDraft,
                                 bool stillStreaming,
                                 uint64_t nowMs);

    void finalizeSegment(uint64_t segId,
                         const ParsedCaptionTurn& finalParsed,
                         uint64_t nowMs,
                         bool isContinuation = false,
                         bool allowPostHocSplit = true,
                         bool preserveExistingOnSilence = false);

    void discardSegment(uint64_t segId);

    // Real-time streaming WebSocket ingestion API (millisecond interim updates + sentence-peeling + final commit).
    bool applyRealtimeInterim(const std::string& rawInterim,
                              uint64_t nowMs,
                              bool expectTranslation,
                              std::vector<RealtimeSegmentAction>& outActions);

    // Commits finalized streaming ASR text, reusing the active interim segment ID for zero visual jump
    // and splitting multi-sentence or overly long run-on commits into individual display segments.
    std::vector<RealtimeSegmentAction> commitRealtimeFinal(const std::string& rawFinal,
                                                           uint64_t nowMs,
                                                           bool expectTranslation);

    // Updates translation for any segment ID asynchronously (works even while newer sentences stream below it).
    bool updateSegmentTranslation(uint64_t segId,
                                  const std::string& translationText,
                                  bool isFinalTranslation,
                                  uint64_t nowMs);

    void markSegmentTranslationDone(uint64_t segId);
    void clearSegmentTranslationAndFinish(uint64_t segId);
    std::string segmentOriginal(uint64_t segId) const;

    // Seals any open streaming turn (e.g. on WebSocket rollover/reconnect/source switch/fallback) so future turns
    // never overwrite earlier rows; returns any unfinalized non-empty tail needing final translation.
    std::vector<RealtimeSegmentAction> sealOpenRealtimeTurn(uint64_t nowMs, bool expectTranslation);

    // Seals open turn state AND clears all dangling `streaming` flags across segments when Live Caption stops.
    void sealSessionForStop(uint64_t nowMs);

    // Clears `streaming` on all finalized non-activeTail segments (e.g. when switching Bilingual -> OriginalOnly).
    void finishNonActiveStreamingSegments();

    // Returns recent segments lacking translation (skipping confirmed `sameLanguage` segments).
    std::vector<RealtimeSegmentAction> collectUntranslatedRecent(size_t maxCount = 4) const;

    // Estimates the fraction [0.0, 0.9] of `rawInterim` that has already been committed as immutable
    // leading rows in the current streaming turn (used by local rolling ASR for commit-aware trimming).
    double computeTurnCommittedRatio(const std::string& rawInterim) const;

    std::string buildRollingContextBlock(size_t maxTurns = 2,
                                         size_t maxBytes = 220,
                                         uint64_t excludeSegId = 0) const;

    // Builds a bounded, freshness-gated rolling dialogue context (`orig => trans` or `orig`-only)
    // preceding `excludeSegId`. When `nowMs > 0 && maxAgeMs > 0`, expires stale turns older than
    // `maxAgeMs` and stops walking across pause/topic gaps > `maxAgeMs`.
    std::string buildPriorDialogueContext(uint64_t excludeSegId = 0,
                                          size_t maxTurns = 4,
                                          size_t maxBytes = 420,
                                          uint64_t nowMs = 0,
                                          uint64_t maxAgeMs = 0,
                                          bool includeTranslations = true) const;

    // Builds a chronological recent raw-ASR transcript block for the background context/glossary accumulator.
    std::string buildContextReasonerTranscript(size_t maxTurns = 10,
                                               size_t maxBytes = 1000) const;

    std::string buildAsrContinuationPrompt(size_t maxBytes = 180) const;

    const std::deque<CaptionSegment>& segments() const { return segments_; }
    bool empty() const { return segments_.empty(); }
    uint64_t lastActivityMs() const { return lastActivityMs_; }

private:
    struct CommittedTurnAnchor {
        uint64_t segId = 0;
        std::vector<std::string> tokens;
    };

    struct PendingInterimLead {
        std::string normKey;
        uint32_t seenCount = 0;
    };

    CaptionSegment* findById(uint64_t segId);
    CaptionSegment* insertSegmentOrdered(CaptionSegment&& seg);
    std::string findPriorSentenceContext(uint64_t excludeSegId) const;
    void trimToLimit();

    std::deque<CaptionSegment> segments_;
    uint64_t nextId_ = 1;
    uint64_t lastActivityMs_ = 0;
    std::vector<CommittedTurnAnchor> committedTurnAnchors_;
    std::vector<PendingInterimLead> pendingInterimLeads_;
    uint64_t activeTailSegId_ = 0;
    uint64_t activeTailCreatedMs_ = 0;
    uint32_t activeTailStableHits_ = 0;
    std::string turnPrevFinal_;
    std::string lastRawInterim_;
};

} // namespace hoverdict
