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
    bool cancelOnly = false;
    bool forceSpeculative = false;
};

// Cleans raw ASR / Audio-LLM transcript or translation output: strips <think>...</think>,
// Qwen3-ASR "language <Name>" preamble, rich-text LaTeX/Markdown, and non-speech hallucination markers.
// When `preserveNewlines` is true, explicit model-emitted `\n` line breaks are preserved cleanly.
std::string sanitizeCaptionTranscript(std::string raw,
                                      bool streamingPartial = false,
                                      bool isTranslation = false,
                                      bool preserveNewlines = false);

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

    // Unified turn-based streaming ingestion API used by ALL speech model adapters
    // (Local Qwen3-ASR, Gemini Live, OpenAI Realtime). Reconciles the open turn's segment
    // slots in-place with least focus reset — never freezes drafts to duplicate-replay the turn.
    bool applyTurnUpdate(const CaptionTurnUpdate& update,
                         uint64_t nowMs,
                         bool expectTranslation,
                         std::vector<RealtimeSegmentAction>& outActions,
                         const std::string& glossary = {});

    // Convenience wrappers for single-turn callers & tests (delegate directly to `applyTurnUpdate`).
    bool applyRealtimeInterim(const std::string& rawInterim,
                              uint64_t nowMs,
                              bool expectTranslation,
                              std::vector<RealtimeSegmentAction>& outActions,
                              const std::string& glossary = {});

    std::vector<RealtimeSegmentAction> commitRealtimeFinal(const std::string& rawFinal,
                                                           uint64_t nowMs,
                                                           bool expectTranslation,
                                                           const std::string& glossary = {});

    // Updates translation for any segment ID asynchronously (works even while newer sentences stream below it).
    bool updateSegmentTranslation(uint64_t segId,
                                  const std::string& translationText,
                                  bool isFinalTranslation,
                                  uint64_t nowMs,
                                  bool allowShorterReplacement = false,
                                  bool isStreamingPartial = false);

    void markSegmentTranslationDone(uint64_t segId);
    void clearSegmentTranslationAndFinish(uint64_t segId);
    std::string segmentOriginal(uint64_t segId) const;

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
    CaptionSegment* findById(uint64_t segId);
    CaptionSegment* insertSegmentOrdered(CaptionSegment&& seg);
    bool isOpenTurnUnfinalizedSegment(uint64_t segId) const;
    bool isOpenTurnSegment(uint64_t segId) const;
    void trimToLimit();

    std::deque<CaptionSegment> segments_;
    uint64_t nextId_ = 1;
    uint64_t lastActivityMs_ = 0;

    // Minimal open-turn state (owned explicitly by adapter `turnId`)
    uint64_t openTurnId_ = 0;
    uint64_t syntheticTurnSeq_ = 0;
    bool openTurnHasNativeTranslation_ = false;
    std::vector<uint64_t> openTurnSegIds_;
    std::vector<bool> openTurnSegFinalized_;
};

} // namespace hoverdict
