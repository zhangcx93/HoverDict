#pragma once

#include "common/utf8.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace hoverdict {

enum class CaptionDisplayMode : uint8_t {
    OriginalOnly = 0,
    TranslationOnly = 1,
    Bilingual = 2
};

inline CaptionDisplayMode parseCaptionDisplayMode(const std::string& raw) {
    const std::string s = toLowerAscii(trimAscii(raw));
    if (s == "orig" || s == "original" || s == "subtitle") return CaptionDisplayMode::OriginalOnly;
    if (s == "trans" || s == "translation") return CaptionDisplayMode::TranslationOnly;
    return CaptionDisplayMode::Bilingual;
}

inline const char* captionDisplayModeToString(CaptionDisplayMode m) {
    switch (m) {
        case CaptionDisplayMode::OriginalOnly:    return "orig";
        case CaptionDisplayMode::TranslationOnly: return "trans";
        case CaptionDisplayMode::Bilingual:
        default:                                  return "bilingual";
    }
}

struct CaptionSegment {
    uint64_t id = 0;
    std::string original;
    std::string translation;
    bool streaming = false;
    bool isContinuation = false;
    uint64_t updatedAtMs = 0;
    bool sameLanguage = false; // True only when confirmed already in target language (no translation needed)

    bool empty() const { return original.empty() && translation.empty(); }
};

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
// while preserving decimal numbers, ellipses, and common abbreviations (Dr., U.S., e.g.).
std::vector<std::string> splitCaptionSentences(const std::string& text);

// Cleans raw ASR / Audio-LLM transcript output: strips <think>...</think>, Qwen3-ASR "language <Name>"
// preamble, and isolated non-speech hallucination markers ("[Music]", "Subtitles by...", etc.).
std::string sanitizeCaptionTranscript(std::string raw);

// Joins `existingPrefix` and `newSlice` while deduplicating 1-4 overlapping boundary words/characters.
std::string joinOverlapDedupedTranscript(const std::string& existingPrefix, const std::string& newSlice);

// Reconciles an active-sentence extension response (handles both full-sentence auto-correction and delta-only replies,
// holding `prevOrig`/`prevTrans` steady while early streaming tokens are still traversing the existing prefix).
ParsedCaptionTurn reconcileExtendedSentenceTurn(const std::string& prevOrig,
                                                const std::string& prevTrans,
                                                const ParsedCaptionTurn& incoming,
                                                bool isFinal);

// Rejects physically impossible speech rates on short noise clips (e.g. 25 hallucinated words from 0.9s of noise).
bool isPlausibleSpeechForAudioDuration(const std::string& candidateOrig,
                                       const std::string& priorPrefixOrig,
                                       double clipDurationSec);

// Parses incremental or complete `R: / O: / T:` line-protocol output from streaming SSE deltas.
ParsedCaptionTurn parseCaptionProtocolText(const std::string& rawAcc,
                                           CaptionDisplayMode mode);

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
    // in place (keeping the user's eye anchor rock-solid) or start a new sentence block below it.
    PreparedCaptionTurn prepareTurnContext(bool chunkIsContinuation, uint64_t nowMs);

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
    // Returns true if the visible transcript changed; `outActions` lists any peeled finalized sentences plus the active interim.
    bool applyRealtimeInterim(const std::string& rawInterim,
                              uint64_t nowMs,
                              bool expectTranslation,
                              std::vector<RealtimeSegmentAction>& outActions);

    // Commits finalized streaming ASR text, reusing the active interim segment ID for zero visual jump
    // and splitting multi-sentence commits into individual display segments.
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

    // Seals any open streaming turn (e.g. on WebSocket rollover/reconnect/source switch) so future turns
    // never overwrite earlier rows; returns any unfinalized non-empty tail needing final translation.
    std::vector<RealtimeSegmentAction> sealOpenRealtimeTurn(uint64_t nowMs, bool expectTranslation);

    // Returns recent finalized segments that lack a translation (used when switching OriginalOnly -> Bilingual).
    std::vector<RealtimeSegmentAction> collectUntranslatedRecent(size_t maxCount = 2) const;

    std::string buildRollingContextBlock(size_t maxTurns = 2,
                                         size_t maxBytes = 220,
                                         uint64_t excludeSegId = 0) const;

    std::string buildAsrContinuationPrompt(size_t maxBytes = 180) const;

    const std::deque<CaptionSegment>& segments() const { return segments_; }
    bool empty() const { return segments_.empty(); }
    uint64_t lastActivityMs() const { return lastActivityMs_; }

private:
    struct CommittedTurnAnchor {
        uint64_t segId = 0;
        std::vector<std::string> tokens;
    };

    CaptionSegment* findById(uint64_t segId);
    std::string findPriorSentenceContext(uint64_t excludeSegId) const;
    void trimToLimit();

    std::deque<CaptionSegment> segments_;
    uint64_t nextId_ = 1;
    uint64_t lastActivityMs_ = 0;
    std::vector<CommittedTurnAnchor> committedTurnAnchors_;
    uint64_t activeTailSegId_ = 0;
    std::string turnPrevFinal_;
    std::string lastRawInterim_;
};

} // namespace hoverdict
