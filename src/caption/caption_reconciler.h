#pragma once

#include "caption/caption_stream_align.h"
#include "caption/caption_types.h"
#include "common/utf8.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace hoverdict {

struct ParsedCaptionTurn {
    std::string original;
    std::string translation;
    bool sawStructuredTag = false;
    bool explicitSameLanguage = false; // True only when T: explicitly marked [SAME]/empty in translating mode
    bool explicitlyEmpty = false;      // e.g. "[SILENCE]" / empty O: on non-speech noise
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
    bool cancelOnly = false;
    bool forceSpeculative = false;
    bool suppressMergePrev = false;
};

// Cleans raw ASR / Audio-LLM transcript or translation output: strips <think>...</think>,
// basic Markdown formatting, spurious CJK BPE spaces, and explicit non-speech acoustic tags.
// When `preserveNewlines` is true, explicit model-emitted `\n` line breaks are preserved cleanly.
std::string sanitizeCaptionTranscript(std::string raw,
                                      bool streamingPartial = false,
                                      bool isTranslation = false,
                                      bool preserveNewlines = false);

// Returns true when `raw` matches an explicit bracketed/parenthesized non-speech acoustic tag (e.g. `[music]`, `(laughter)`).
bool isExplicitAcousticNoiseTag(const std::string& raw);

// Joins `existingPrefix` and `newSlice` while deduplicating 1-5 overlapping boundary words/characters.
std::string joinOverlapDedupedTranscript(const std::string& existingPrefix, const std::string& newSlice);

// Reconciles an active-sentence extension response (handles both full-sentence auto-correction and delta-only replies,
// holding `prevOrig`/`prevTrans` steady while early streaming tokens are still traversing the existing prefix).
ParsedCaptionTurn reconcileExtendedSentenceTurn(const std::string& prevOrig,
                                                const std::string& prevTrans,
                                                const ParsedCaptionTurn& incoming,
                                                bool isFinal);

// Rejects physically impossible speech rates and degenerate repetition loops on short noise clips.
bool isPlausibleSpeechForAudioDuration(const std::string& candidateOrig,
                                       const std::string& priorPrefixOrig,
                                       double clipDurationSec);

// Parses incremental or complete `O: / T:` line-protocol output from streaming SSE deltas.
ParsedCaptionTurn parseCaptionProtocolText(const std::string& rawAcc,
                                           CaptionDisplayMode mode,
                                           bool streamingPartial = false);

// Splits a finalized segment ONLY on explicit model-emitted `\n` line breaks (pairing `O:` and `T:`
// lines 1-to-1 when counts match). Never chops text heuristically on commas or character counts.
std::vector<CaptionSegment> splitModelNewlineSegments(const CaptionSegment& seg);

// Thread-compatible stateful transcript ring buffer & turn-based least-focus-reset reconciler.
class CaptionReconciler {
public:
    static constexpr size_t kMaxSegments = 200;

    void clear();

    uint64_t beginSegment(bool isContinuation, uint64_t nowMs);
    uint64_t allocatePendingSegmentId() { return nextId_++; }

    // Decides whether the next audio slice (REST / local Omni fallback) should extend the tail
    // in place or start a new row.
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

    void finalizeSegment(uint64_t segId,
                         const ParsedCaptionTurn& finalParsed,
                         uint64_t nowMs,
                         bool isContinuation = false,
                         bool allowPostHocSplit = true,
                         bool preserveExistingOnSilence = false);

    void discardSegment(uint64_t segId);

    // Unified turn-based streaming ingestion API used by ALL speech model adapters
    // (Local Qwen3-ASR, Gemini Live, OpenAI Realtime). Reconciles the open turn's segment
    // slots in-place with least focus reset — never freezes drafts to duplicate-replay the turn.
    bool applyTurnUpdate(const CaptionTurnUpdate& update,
                         uint64_t nowMs,
                         bool expectTranslation,
                         std::vector<RealtimeSegmentAction>& outActions,
                         const std::string& glossary = {},
                         bool confirmedSameLanguage = false);

    // Convenience wrappers for single-turn callers & tests (delegate directly to `applyTurnUpdate`).
    bool applyRealtimeInterim(const std::string& rawInterim,
                              uint64_t nowMs,
                              bool expectTranslation,
                              std::vector<RealtimeSegmentAction>& outActions);

    std::vector<RealtimeSegmentAction> commitRealtimeFinal(const std::string& rawFinal,
                                                           uint64_t nowMs,
                                                           bool expectTranslation);

    // Updates translation for any segment ID asynchronously (works even while newer sentences stream below it).
    bool updateSegmentTranslation(uint64_t segId,
                                  const std::string& translationText,
                                  bool isFinalTranslation,
                                  uint64_t nowMs,
                                  bool allowShorterReplacement = false,
                                  bool isStreamingPartial = false,
                                  uint64_t revision = 0);

    // Queries the immediately preceding finalized ASR segment eligible for LLM-driven mid-sentence merge
    // auto-correction (`<prev>`). Allows merging even while `prev`'s translation HTTP call is still in-flight.
    bool queryMergePrevCandidate(uint64_t segId,
                                 uint64_t nowMs,
                                 uint64_t maxAgeMs,
                                 uint64_t& outPrevSegId,
                                 std::string& outPrevOriginal) const;

    // Applies LLM-decided merge of `segId`'s opening onto `prevSegId` (`merge_prev: true`) as an in-place
    // auto-correction, folding `segId` into `prevSegId` on single-line merges or reflowing the boundary
    // cleanly when additional lines follow.
    bool applyModelMergePrevAndLive(uint64_t segId,
                                    uint64_t prevSegId,
                                    const std::string& expectedPrevOrig,
                                    const std::string& sentSpeechOrig,
                                    const std::vector<CaptionCommittedLine>& mergedAndCommitted,
                                    const std::string& liveTrans,
                                    bool liveSameLang,
                                    bool isFinalJob,
                                    uint64_t nowMs,
                                    uint64_t& outNewLiveSegId,
                                    std::string& outNewLiveOrig,
                                    bool& outFoldedIntoPrev,
                                    std::string* outRejectReason = nullptr,
                                    uint64_t splitRevision = 0);

    // Applies model-decided semantic line breaks (`completed` pairs) + remaining live tail translation
    // for an atomic turn segment (`segId`), freezing completed rows in-place and advancing the turn cursor.
    bool applyModelCommittedSplitAndLive(uint64_t segId,
                                         const std::vector<CaptionCommittedLine>& completed,
                                         const std::string& liveTrans,
                                         bool liveSameLang,
                                         bool isFinalJob,
                                         uint64_t nowMs,
                                         uint64_t& outNewLiveSegId,
                                         std::string& outNewLiveOrig,
                                         std::string* outRejectReason = nullptr,
                                         uint64_t splitRevision = 0);

    void markSegmentTranslationDone(uint64_t segId);
    void markSegmentStreaming(uint64_t segId);
    void clearSegmentTranslationAndFinish(uint64_t segId);
    bool isOpenTurnUnfinalizedSegment(uint64_t segId) const;
    std::string segmentOriginal(uint64_t segId) const;
    std::string withActiveMergedTurnPrefix(uint64_t turnId, const std::string& probe) const;

    // Seals any open streaming turn (e.g. on WebSocket rollover/reconnect/source switch/fallback)
    // and returns final translation actions for any unfinalized rows in that turn.
    std::vector<RealtimeSegmentAction> sealOpenRealtimeTurn(uint64_t nowMs, bool expectTranslation);

    // Seals open turn state AND clears all dangling `streaming` flags across segments when Live Caption stops.
    void sealSessionForStop(uint64_t nowMs);

    // Clears `streaming` on all finalized non-open-turn segments (e.g. when switching Bilingual -> OriginalOnly).
    void finishNonActiveStreamingSegments();

    // Returns recent segments lacking translation (skipping confirmed `sameLanguage` segments).
    std::vector<RealtimeSegmentAction> collectUntranslatedRecent(size_t maxCount = 4) const;

    // Clears stale old-language translations & `sameLanguage` flags across segments when `targetLanguage`
    // changes mid-session and returns up to `maxCount` recent segments to re-translate.
    std::vector<RealtimeSegmentAction> prepareTargetLanguageRetranslate(size_t maxCount = 6,
                                                                        bool markStreaming = true);

    std::string buildRollingContextBlock(size_t maxTurns = 2,
                                         size_t maxBytes = 220,
                                         uint64_t excludeSegId = 0) const;

    std::string buildPriorDialogueContext(uint64_t excludeSegId = 0,
                                          size_t maxTurns = 4,
                                          size_t maxBytes = 420,
                                          uint64_t nowMs = 0,
                                          uint64_t maxAgeMs = 0,
                                          bool includeTranslations = true) const;

    // Collects up to `maxTurns` recent finalized bilingual `{orig, trans}` pairs chronologically prior to
    // `excludeSegId` for native multi-turn chat history (`user`/`assistant` turns, zero `<ctx>` tag bleed).
    std::vector<CaptionCommittedLine> collectRecentFinalizedPairs(uint64_t excludeSegId = 0,
                                                                  size_t maxTurns = 3,
                                                                  uint64_t nowMs = 0,
                                                                  uint64_t maxAgeMs = 45000ULL) const;

    std::string buildContextReasonerTranscript(size_t maxTurns = 10,
                                               size_t maxBytes = 1000) const;

    std::string buildAsrContinuationPrompt(size_t maxBytes = 180,
                                           uint64_t excludeSegId = 0,
                                           uint64_t nowMs = 0,
                                           uint64_t maxAgeMs = 12000ULL) const;

    const std::deque<CaptionSegment>& segments() const { return segments_; }
    bool empty() const { return segments_.empty(); }
    uint64_t lastActivityMs() const { return lastActivityMs_; }

private:
    struct CommittedRowSpan {
        uint64_t segId = 0;
        std::string asrSlice;
        std::string asrNormKey;
        size_t normCps = 0;
        std::string tailAnchor;
        std::string nextHeadHint;
    };

    CaptionSegment* findById(uint64_t segId);
    CaptionSegment* insertSegmentOrdered(CaptionSegment&& seg);
    uint64_t effectiveOrderId(uint64_t segId) const;
    void recordSplitChildOrigin(uint64_t childId, uint64_t parentId);
    bool hasAlreadySplitSegment(uint64_t segId) const;
    void markSegmentAsSplit(uint64_t segId);
    bool isOpenTurnSegment(uint64_t segId) const;
    std::string sliceOpenTurnUncommitted(const std::string& fullWithMerged) const;
    std::string reconcileCommittedTurnRows(const std::string& fullWithMerged,
                                           bool isFinal,
                                           uint64_t nowMs,
                                           bool& inoutChanged,
                                           std::vector<RealtimeSegmentAction>& outActions,
                                           std::string* outPrependedLead = nullptr,
                                           uint64_t* outPrependedAnchorSegId = nullptr,
                                           size_t* outMatchedSpanIdx = nullptr);
    size_t appendCommittedRowSpans(const std::string& fullWithMerged,
                                   size_t startByte,
                                   const std::vector<uint64_t>& rowIds,
                                   const std::vector<CaptionCommittedLine>& rows);
    void commitOpenTurnPrefixBytes(const std::string& fullWithMerged, size_t cutByte);
    bool releasePendingHeldSplit(uint64_t nowMs, std::vector<RealtimeSegmentAction>& outActions);
    bool rollbackOpenTurn(bool keepFirstSlot,
                          uint64_t nowMs,
                          bool emitCancelActions,
                          std::vector<RealtimeSegmentAction>& outActions);
    void resetOpenTurnState();
    void trimToLimit();

    std::deque<CaptionSegment> segments_;
    uint64_t nextId_ = 1; // Strictly monotonic across `clear()` to prevent cross-clear stale-ID overwrites
    uint64_t lastActivityMs_ = 0;
    std::vector<uint64_t> splitSegIds_;
    std::vector<std::pair<uint64_t, uint64_t>> splitOriginPairs_;

    // Minimal open-turn state (owned explicitly by adapter `turnId`)
    uint64_t openTurnId_ = 0;
    uint64_t lastObservedTurnId_ = 0;
    uint64_t lastObservedTurnStartMs_ = 0;
    uint64_t syntheticTurnSeq_ = 0;
    bool openTurnAtomic_ = false;
    bool openTurnHasNativeTranslation_ = false;
    bool openTurnHadConfirmedSame_ = false;
    bool openTurnHadNonExpectOrConfirmedSame_ = false;
    std::string openTurnRawText_;
    std::string openTurnPrevRawText_;
    uint64_t openTurnMergedPrevId_ = 0;
    std::string openTurnMergedOrig_;
    std::string openTurnMergedPrefix_;
    std::string openTurnMergedPrevTrans_;
    bool openTurnMergedFromPrev_ = false;
    std::string openTurnCommittedPrefix_;
    size_t openTurnCommittedNormCps_ = 0;
    std::string openTurnCommittedAnchor_;
    std::vector<uint64_t> openTurnCommittedSegIds_;
    std::vector<CommittedRowSpan> openTurnCommittedSpans_;
    std::vector<uint64_t> openTurnSegIds_;
    std::vector<bool> openTurnSegFinalized_;
    std::vector<CaptionCommittedLine> openTurnHeldSplit_;
    std::string openTurnHeldLiveTrans_;
    bool openTurnHeldLiveSameLang_ = false;
};

// Pure normalized alphanumeric cursor helpers for model-committed subtitle line advancement (zero punctuation heuristics).
std::string buildCommittedTurnAnchor(const std::vector<CaptionCommittedLine>& newlyCommitted);
size_t findUncommittedTurnTailByteOffset(const std::string& fullText,
                                         size_t committedNormCps,
                                         const std::string& committedAnchor = {},
                                         const std::string& uncommittedTailHint = {});
std::string sliceUncommittedTurnTail(const std::string& fullText,
                                     size_t committedNormCps,
                                     const std::string& committedAnchor = {},
                                     const std::string& uncommittedTailHint = {});
size_t advanceCommittedTurnCursor(const std::string& fullText,
                                  size_t prevCommittedNormCps,
                                  const std::vector<CaptionCommittedLine>& newlyCommitted);
bool areCommittedLinesGroundedInSource(const std::string& sourceText,
                                       const std::vector<CaptionCommittedLine>& lines);
size_t countConfirmedLeadingLines(const std::string& prevUncommitted,
                                  const std::vector<CaptionCommittedLine>& lines,
                                  const std::string& currentTailAfterAll = {});

// Checks whether `candidateLine` covers `prevOrig` at its opening (tolerant to minor contractions/stutter cleanup).
bool doesLineCoverPrevPrefix(const std::string& prevOrig, const std::string& candidateLine);

// Strips acoustic boundary tail echoes where a fresh turn begins with the trailing clause/words of `prevOrig`.
std::string stripAdjacentTurnBoundaryEcho(const std::string& prevOrig,
                                          bool prevClosed,
                                          const std::string& cleanFull);

} // namespace hoverdict
