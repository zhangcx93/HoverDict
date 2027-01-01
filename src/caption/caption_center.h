#pragma once

#include "caption/caption_types.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace hoverdict {

// ===========================================================================
// 1. Core Enums & BCP-47 Metadata Subtag Matching (Zero Text Inspection)
// ===========================================================================

enum class CaptionTrackStatus : uint8_t {
    Reserved = 0,  // Pre-reserved timeline slot awaiting first audio chunk output
    Idle = 1,      // Track has not produced output yet
    Streaming = 2, // Actively receiving incremental updates
    Final = 3,     // Sealed with authoritative output for current revision / turn
    Skipped = 4    // Intentionally not translated (historical piece outside backfill window)
};

enum class CaptionPolarity : uint8_t {
    Unknown = 0,      // Unclassified; awaiting structured ASR metadata or LLM response
    SameLanguage = 1, // Proven same as target language by ASR metadata or LLM response
    Foreign = 2       // Carries or requires foreign-language translation
};

enum class CaptionPolarityOrigin : uint8_t {
    None = 0,
    AsrMetadata = 1,
    LlmResponse = 2
};

std::string canonicalizeCaptionLanguageTag(const std::string& tagOrName);
bool captionLanguageTagsMatch(const std::string& langA, const std::string& langB);

// ===========================================================================
// 2. Pure Sequence Primitives (Exact Whitespace-Normalized Slice & LCS Map)
// ===========================================================================

struct CaptionTranslatedSegment {
    std::string source;
    std::string translation;
    bool sameLanguage = false;
};

size_t skipCaptionWhitespace(const std::string& text, size_t bytePos);
std::string trimCaptionWhitespace(const std::string& text);

// Monotonic UTF-8 byte-offset map `f: [0, oldText.size()] -> [0, newText.size()]`
// using Myers/LCS codepoint matching blocks (zero character/punctuation heuristics).
std::vector<size_t> projectCaptionOffsets(const std::string& oldText,
                                          const std::string& newText,
                                          const std::vector<size_t>& byteOffsets);

// Maps ordered verbatim LLM `segments` onto sequential UTF-8 byte cut offsets in `sourceText`.
// Rejects any non-verbatim, duplicate, or ungrounded segment without fuzzy guessing.
bool locateCaptionSegmentCuts(const std::string& sourceText,
                              const std::vector<CaptionTranslatedSegment>& segments,
                              std::vector<size_t>& outByteCuts);

// ===========================================================================
// 3. Domain Events (Pure Structured Inputs from ASR & LLM)
// ===========================================================================

struct CaptionTurnReservation {
    uint64_t turnId = 0;
    uint64_t pieceId = 0;
    bool extendedExisting = false;
    std::string existingSource;
    std::string existingTranslation;
};

struct CaptionAsrTurnUpdated {
    uint64_t turnId = 0;
    std::string text;
    bool isFinal = false;
    int64_t confirmedBytes = -1; // < 0 means unspecified
    std::string stablePrefix;
    std::string language;
    bool speakerPaused = false;
    uint64_t nowMs = 0;
};

struct CaptionAsrTurnRetracted {
    uint64_t turnId = 0;
    bool retractCommitted = true;
    uint64_t nowMs = 0;
};

struct CaptionNativeTurnUpdated {
    uint64_t turnId = 0;
    std::string sourceText;
    std::string translationText;
    std::vector<CaptionTranslatedSegment> segments;
    int64_t confirmedBytes = -1;
    std::string stablePrefix;
    std::string language;
    bool sameLanguage = false;
    bool sourceFinal = false;
    bool translationFinal = false;
    bool isContinuation = false;
    bool preserveOnEmpty = false;
    uint64_t nowMs = 0;
};

struct CaptionLlmStreamDelta {
    uint64_t epoch = 0;
    uint64_t jobId = 0;
    uint64_t pieceId = 0;
    std::string deltaPreview;
    bool isFinalJob = false;
    uint64_t nowMs = 0;
};

struct CaptionLlmProposalCompleted {
    uint64_t epoch = 0;
    uint64_t jobId = 0;
    uint64_t pieceId = 0;
    uint64_t basedOnSourceRev = 0;
    std::string sentSource;
    bool ok = true;
    bool isFinalJob = false;
    std::string translation;
    bool sameLanguage = false;
    bool noOp = false;
    bool mergePrev = false;
    std::string mergeSep = " ";
    uint64_t prevPieceId = 0;
    uint64_t prevSourceRev = 0;
    std::string sentPrevSource;
    std::vector<CaptionTranslatedSegment> segments;
    std::string tailTranslation;
    bool tailSameLanguage = false;
    std::string targetLanguage;
    std::string model;
    uint64_t nowMs = 0;
};

// ===========================================================================
// 4. Value Tracks, Snapshots & Official CToon (`ctoon.h`) Piece Window View
// ===========================================================================

struct CaptionLlmPieceView {
    uint64_t id = 0;
    bool isFinal = false;
    std::string source;
    bool hasTranslation = false;
    std::string translation;
};

struct CaptionLlmWindowRequest {
    std::string targetLanguage;
    uint64_t focusId = 0;
    uint64_t focusSourceRev = 0;
    bool focusIsFinal = false;
    uint64_t mergeableId = 0; // 0 = null
    uint64_t mergeableSourceRev = 0;
    std::vector<CaptionLlmPieceView> pieces;

    bool valid() const { return focusId != 0 && !pieces.empty(); }
    std::string focusSource() const;
    std::string mergeableSource() const;

    // Serializes via `ctoon_mut_write_opts` with `CTOON_DELIMITER_TAB` (`pieces[N\t]{id\tst\ts\tt}:`).
    std::string toToon() const;
};

struct CaptionSourceState {
    std::string text;
    uint64_t rev = 0;
    CaptionTrackStatus status = CaptionTrackStatus::Streaming;
    size_t confirmedBytes = 0;
    std::string language;
    bool speakerPaused = false;
    bool hasNativeTranslation = false;
    uint64_t createdAtMs = 0;
    uint64_t updatedAtMs = 0;

    bool isFinal() const { return status == CaptionTrackStatus::Final; }
    bool isReserved() const { return status == CaptionTrackStatus::Reserved; }
};

struct CaptionTranslationState {
    std::string text;
    CaptionTrackStatus status = CaptionTrackStatus::Idle;
    CaptionPolarity polarity = CaptionPolarity::Unknown;
    CaptionPolarityOrigin polarityOrigin = CaptionPolarityOrigin::None;
    uint64_t basedOnSourceRev = 0;
    uint64_t appliedJobId = 0;
    uint64_t streamingJobId = 0;
    std::string targetLanguage;
    std::string model;
    bool mergeDisallowed = false;
    uint64_t updatedAtMs = 0;

    bool isFinal() const { return status == CaptionTrackStatus::Final; }
    bool isSettledOrSkipped() const {
        return status == CaptionTrackStatus::Final || status == CaptionTrackStatus::Skipped;
    }
    bool sameLanguage() const { return polarity == CaptionPolarity::SameLanguage; }
};

struct CaptionPieceSnapshot {
    uint64_t id = 0;
    uint64_t turnId = 0;
    CaptionSourceState source;
    CaptionTranslationState translation;
    bool isContinuation = false;
    uint64_t splitFromId = 0; // 0 = None
    std::vector<uint64_t> mergedFromIds;

    uint64_t updatedAtMs() const {
        return (source.updatedAtMs >= translation.updatedAtMs) ? source.updatedAtMs : translation.updatedAtMs;
    }
    bool mergeDisallowed() const { return translation.mergeDisallowed || splitFromId != 0; }
    bool sameLanguage() const { return translation.sameLanguage(); }
    bool isVisible() const {
        return !source.isReserved() && (!source.text.empty() || !translation.text.empty());
    }
    std::string effectiveTranslation(CaptionDisplayMode mode) const;
    bool isStreaming(CaptionDisplayMode mode, bool canTranslate) const;
    bool needsLlmTranslation(CaptionDisplayMode mode, const std::string& targetLang, bool canTranslate) const;
    CaptionSegment toSegment(CaptionDisplayMode mode, bool canTranslate) const;
};

struct CaptionCenterState {
    uint64_t epoch = 1;
    uint64_t version = 0;
    std::string targetLanguage;
    CaptionDisplayMode displayMode = CaptionDisplayMode::Bilingual;
    bool canTranslate = true;
    uint64_t lastActivityMs = 0;
    std::vector<CaptionPieceSnapshot> pieces;

    std::vector<CaptionPieceSnapshot> visiblePieces() const;
};

struct CaptionMergeCheckpoint {
    bool active = false;
    uint64_t pieceId = 0;
    uint64_t turnId = 0;
    std::vector<uint64_t> mergedFromIds;
    CaptionSourceState source;
    CaptionTranslationState translation;
};

// ===========================================================================
// 5. Domain Objects: `CaptionPieceObj`, `CaptionAsrTurn`, `CaptionCenter`
// ===========================================================================

class CaptionPieceObj {
public:
    CaptionPieceObj() = default;
    CaptionPieceObj(uint64_t pieceId,
                    uint64_t turnId,
                    uint64_t createdAtMs,
                    const std::string& targetLanguage,
                    CaptionTrackStatus status = CaptionTrackStatus::Streaming,
                    bool isContinuation = false,
                    uint64_t splitFromId = 0,
                    const std::string& language = {});

    uint64_t id = 0;
    uint64_t turnId = 0;
    bool isContinuation = false;
    uint64_t splitFromId = 0;
    std::vector<uint64_t> mergedFromIds;
    CaptionSourceState source;
    CaptionTranslationState translation;

    uint64_t updatedAtMs() const {
        return (source.updatedAtMs >= translation.updatedAtMs) ? source.updatedAtMs : translation.updatedAtMs;
    }
    bool mergeDisallowed() const { return translation.mergeDisallowed || splitFromId != 0; }
    bool acceptsJob(uint64_t jobId) const {
        return !(jobId != 0 && translation.appliedJobId != 0 && jobId < translation.appliedJobId);
    }

    CaptionPieceSnapshot snapshot() const;
    CaptionMergeCheckpoint captureCheckpoint() const;
    void restoreCheckpoint(const CaptionMergeCheckpoint& cp, uint64_t nowMs);

    bool onSourceFrame(const std::string& text,
                       size_t confirmedBytes,
                       bool isFinal,
                       const std::string& language,
                       bool speakerPaused,
                       const std::string& targetLanguage,
                       uint64_t nowMs,
                       bool hasNativeTranslation = false);

    bool onNativeTranslation(const std::string& translationText,
                             bool translationFinal,
                             bool sameLanguage,
                             const std::string& targetLanguage,
                             uint64_t nowMs);

    bool onLlmStream(uint64_t jobId,
                     const std::string& deltaPreview,
                     bool isFinalJob,
                     bool isOpenInTurn,
                     uint64_t nowMs);

    bool onLlmSettled(uint64_t jobId,
                      uint64_t basedOnSourceRev,
                      const std::string& sentSource,
                      const std::string& translationText,
                      bool sameLanguage,
                      bool noOp,
                      bool isFinalJob,
                      bool isOpenInTurn,
                      const std::string& targetLanguage,
                      const std::string& model,
                      uint64_t nowMs);

    bool onLlmFailed(uint64_t jobId, uint64_t basedOnSourceRev, bool isFinalJob, uint64_t nowMs);
    void rejectMergeAttempt(uint64_t jobId, bool isFinalJob, uint64_t nowMs);
    void absorbMergedNeighbor(uint64_t absorbedPieceId,
                              uint64_t newOwnerTurnId,
                              const std::string& mergedSourceText,
                              bool isStreaming,
                              size_t confirmedBytes,
                              uint64_t nowMs);

    void commitSegment(const std::string& sourceSlice,
                       const CaptionTranslatedSegment& seg,
                       uint64_t jobId,
                       const std::string& targetLanguage,
                       const std::string& model,
                       uint64_t nowMs);

    CaptionPieceObj spawnCommittedChild(uint64_t childId,
                                        const std::string& sourceSlice,
                                        const CaptionTranslatedSegment& seg,
                                        uint64_t jobId,
                                        const std::string& targetLanguage,
                                        const std::string& model,
                                        uint64_t nowMs) const;

    CaptionPieceObj spawnTailChild(uint64_t childId,
                                   const std::string& remainderText,
                                   size_t confirmedBytes,
                                   bool isFinal,
                                   bool exactRemainder,
                                   const std::string& tailTranslation,
                                   bool tailSameLanguage,
                                   uint64_t jobId,
                                   const std::string& targetLanguage,
                                   const std::string& model,
                                   uint64_t nowMs) const;

    void markTranslationSkipped(uint64_t nowMs = 0);
    void retargetLanguage(const std::string& newTargetLanguage, uint64_t nowMs);
    bool seal(uint64_t nowMs, bool forceTranslationFinal = false);

private:
    void applyAsrLanguageMetadata(const std::string& targetLanguage);
};

class CaptionAsrTurn {
public:
    CaptionAsrTurn() = default;
    CaptionAsrTurn(uint64_t turnId, uint64_t startMs = 0, const std::vector<uint64_t>& initialPieceIds = {});

    uint64_t turnId = 0;
    uint64_t startMs = 0;
    uint64_t lastUpdateMs = 0;

    const std::vector<uint64_t>& pieceIds() const { return pieceIds_; }
    bool hasSplits() const { return !internalCuts_.empty(); }
    uint64_t tailPieceId() const { return pieceIds_.empty() ? 0 : pieceIds_.back(); }
    bool isComplete() const {
        return sourceFinal_ && (translationFinal_ || !hasNativeTranslation_);
    }
    bool isOpenTail(uint64_t pieceId) const {
        return !sourceFinal_ && !pieceIds_.empty() && pieceIds_.back() == pieceId;
    }

    void detachEvictedPiece(uint64_t pieceId);
    size_t baseDocOffsetFor(uint64_t pieceId) const;
    void recordPieceSplit(uint64_t parentPieceId,
                          const std::vector<uint64_t>& replacementPieceIds,
                          const std::vector<size_t>& localCutOffsets);
    void adoptMergedPredecessor(const CaptionPieceObj& prevPiece,
                                const std::string& joiner,
                                const std::string& combinedDocText,
                                bool captureRollback);

    bool applyAsrFrame(const CaptionAsrTurnUpdated& ev,
                       std::unordered_map<uint64_t, CaptionPieceObj*>& piecesById,
                       const std::function<CaptionPieceObj*()>& allocTailPiece,
                       const std::string& targetLanguage,
                       std::vector<uint64_t>& outDroppedIds);

    bool applyNativeFrame(const CaptionNativeTurnUpdated& ev,
                          std::unordered_map<uint64_t, CaptionPieceObj*>& piecesById,
                          const std::function<CaptionPieceObj*(uint64_t splitParentId, uint64_t insertAfterId)>& allocPiece,
                          const std::string& targetLanguage,
                          std::vector<uint64_t>& outDroppedIds);

    bool retract(bool retractCommitted,
                 std::unordered_map<uint64_t, CaptionPieceObj*>& piecesById,
                 uint64_t nowMs,
                 std::vector<uint64_t>& outRemoveIds,
                 bool& outTurnDone);

private:
    std::string mergedPrefix_;
    std::string mergedJoiner_ = " ";
    std::string documentText_;
    std::string language_;
    std::vector<uint64_t> pieceIds_;
    std::vector<size_t> internalCuts_;
    bool sourceFinal_ = false;
    bool translationFinal_ = false;
    bool hasNativeTranslation_ = false;
    CaptionMergeCheckpoint mergeCheckpoint_;
};

class CaptionCenter {
public:
    static constexpr size_t kMaxPieces = 200;
    static constexpr size_t kMaxActiveTurns = 8;
    using StateSubscriber = std::function<void(const CaptionCenterState&)>;

    explicit CaptionCenter(const std::string& targetLanguage = "Simplified Chinese",
                           CaptionDisplayMode displayMode = CaptionDisplayMode::Bilingual,
                           bool canTranslate = true);

    CaptionCenter(const CaptionCenter&) = delete;
    CaptionCenter& operator=(const CaptionCenter&) = delete;

    uint64_t epoch() const { return epoch_; }
    uint64_t version() const { return version_; }
    const std::string& targetLanguage() const { return targetLanguage_; }
    CaptionDisplayMode displayMode() const { return displayMode_; }
    bool canTranslate() const {
        return displayMode_ != CaptionDisplayMode::OriginalOnly && canTranslate_;
    }
    uint64_t lastActivityMs() const { return lastActivityMs_; }
    bool empty() const;

    const CaptionCenterState& state() const;
    uint64_t subscribe(StateSubscriber subscriber, bool includePreviewDeltas = true);
    void unsubscribe(uint64_t subId);

    bool findPiece(uint64_t pieceId, CaptionPieceSnapshot& outSnap) const;
    bool mergeCandidateFor(uint64_t pieceId,
                           CaptionPieceSnapshot& outPrev,
                           uint64_t nowMs = 0,
                           uint64_t maxPauseGapMs = 6000ULL) const;

    CaptionLlmWindowRequest buildLlmWindow(uint64_t pieceId,
                                           uint64_t nowMs = 0,
                                           size_t maxContextPieces = 3,
                                           uint64_t maxPauseGapMs = 6000ULL,
                                           uint64_t maxAgeMs = 45000ULL) const;

    // ---- Configuration & Lifecycle Actions ----
    void configure(const std::string& targetLanguage,
                   CaptionDisplayMode displayMode,
                   bool canTranslate,
                   uint64_t nowMs = 0);
    const CaptionCenterState& clear();
    const CaptionCenterState& setDisplayMode(CaptionDisplayMode mode, uint64_t nowMs = 0, size_t maxBackfill = 6);
    const CaptionCenterState& setTargetLanguage(const std::string& newTargetLanguage,
                                                uint64_t nowMs = 0,
                                                size_t maxRetranslate = 6);
    const CaptionCenterState& setRouteCapability(bool canTranslate, uint64_t nowMs = 0);
    const CaptionCenterState& sealOpenTurns(uint64_t nowMs = 0);
    const CaptionCenterState& sealForStop(uint64_t nowMs = 0);
    const CaptionCenterState& reopenFailedTranslations(size_t maxRecent = 6, uint64_t nowMs = 0);

    CaptionTurnReservation reserveTurn(bool isContinuation = false,
                                       uint64_t nowMs = 0,
                                       bool allowExtendTail = true,
                                       bool allowExtendStreamingTail = false);
    const CaptionCenterState& discardReservedPiece(uint64_t pieceId, uint64_t nowMs = 0);

    // ---- Domain Event Handlers ----
    const CaptionCenterState& onAsrUpdated(const CaptionAsrTurnUpdated& ev);
    const CaptionCenterState& onAsrRetracted(const CaptionAsrTurnRetracted& ev);
    const CaptionCenterState& onNativeTurnUpdated(const CaptionNativeTurnUpdated& ev);
    const CaptionCenterState& onLlmStreamDelta(const CaptionLlmStreamDelta& ev);
    const CaptionCenterState& onLlmProposalCompleted(const CaptionLlmProposalCompleted& ev);

    // Translates a Stage-1 transport `CaptionTurnUpdate` directly into the corresponding domain event.
    const CaptionCenterState& applyTurnUpdate(const CaptionTurnUpdate& upd, uint64_t nowMs = 0);

    // ---- Read-Only Projections for UI & Scene/ASR Context ----
    std::vector<CaptionSegment> segments() const;
    void populateViewSnapshot(CaptionViewSnapshot& ioSnap) const;
    std::string buildContextReasonerTranscript(size_t maxTurns = 10, size_t maxBytes = 1000) const;
    std::string buildRecentFinalizedSourcePrompt(size_t maxTurns = 2,
                                                 size_t maxBytes = 180,
                                                 uint64_t excludePieceId = 0,
                                                 uint64_t nowMs = 0,
                                                 uint64_t maxAgeMs = 12000ULL) const;

private:
    const CaptionCenterState& notify(uint64_t nowMs = 0);
    const CaptionCenterState& notifyPreviewDelta(const CaptionPieceObj& updatedPiece, uint64_t nowMs = 0);
    CaptionPieceObj* findPiecePtr(uint64_t pieceId) const;
    int indexOf(uint64_t pieceId) const;
    bool isOpenTailOfTurn(uint64_t pieceId) const;
    uint64_t allocPieceId() { return nextPieceId_++; }
    uint64_t resolveTurnId(uint64_t turnId);
    CaptionPieceObj* insertPiece(size_t index, std::unique_ptr<CaptionPieceObj> piece);
    bool removePiece(uint64_t pieceId, bool* outWasVisible = nullptr);
    bool trimToLimit();
    CaptionAsrTurn& getOrCreateTurn(uint64_t turnId, uint64_t nowMs, bool& outEvictedChanged);
    bool sealTurn(uint64_t turnId, uint64_t nowMs, bool forceTranslationFinal);
    bool retractTurn(uint64_t turnId, bool retractCommitted, uint64_t nowMs);

    bool tryApplySegmentsOnPiece(CaptionPieceObj& p,
                                 uint64_t jobId,
                                 uint64_t basedOnSourceRev,
                                 const std::string& sentSource,
                                 const std::vector<CaptionTranslatedSegment>& segments,
                                 const std::string& tailTranslation,
                                 bool tailSameLanguage,
                                 bool isFinalJob,
                                 const std::string& targetLanguage,
                                 const std::string& model,
                                 uint64_t nowMs);

    bool tryApplyMergePrev(CaptionPieceObj& cur,
                           const CaptionLlmProposalCompleted& ev,
                           const std::string& targetLanguage);

    void foldNeighborIntoPrev(CaptionPieceObj& prev,
                              CaptionPieceObj& cur,
                              const std::string& sep,
                              const std::string& mergedCur,
                              bool isOpenTail,
                              uint64_t nowMs);

    std::string targetLanguage_ = "Simplified Chinese";
    CaptionDisplayMode displayMode_ = CaptionDisplayMode::Bilingual;
    bool canTranslate_ = true;
    uint64_t epoch_ = 1;
    uint64_t version_ = 0;
    uint64_t nextPieceId_ = 1;
    uint64_t syntheticTurnSeq_ = 1000000ULL;
    uint64_t activeSyntheticTurnId_ = 0;
    uint64_t lastActivityMs_ = 0;

    std::vector<std::unique_ptr<CaptionPieceObj>> pieces_;
    std::unordered_map<uint64_t, CaptionPieceObj*> pieceById_;
    std::unordered_map<uint64_t, CaptionAsrTurn> turns_;

    struct SubEntry {
        uint64_t id = 0;
        bool includePreviewDeltas = true;
        StateSubscriber fn;
    };
    uint64_t nextSubId_ = 1;
    std::vector<SubEntry> subscribers_;
    mutable bool cacheValid_ = false;
    mutable CaptionCenterState cachedState_;
};

// ===========================================================================
// 6. Reactive LLM Watcher & Official `ctoon` TOON Wire Serialization
// ===========================================================================

struct CaptionPacingPolicy {
    uint64_t firstDelayMs = 0;
    uint64_t cadenceMs = 900;
    uint64_t postCompleteDwellMs = 400;
    uint64_t mergeMaxPauseGapMs = 6000;
    size_t contextMaxPairs = 3;
    size_t maxConcurrency = 5;

    static CaptionPacingPolicy cloudDefault() { return CaptionPacingPolicy{ 0, 900, 400, 6000, 3, 5 }; }
    static CaptionPacingPolicy localDefault() { return CaptionPacingPolicy{ 450, 1600, 0, 6000, 3, 1 }; }
};

enum class CaptionLlmEffectKind : uint8_t {
    Submit = 0,
    PromoteToFinal = 1,
    Cancel = 2
};

struct CaptionLlmEffect {
    CaptionLlmEffectKind kind = CaptionLlmEffectKind::Submit;
    uint64_t epoch = 0;
    uint64_t jobId = 0;
    uint64_t pieceId = 0;
    uint64_t basedOnSourceRev = 0;
    bool isFinal = false;
    CaptionLlmWindowRequest window;

    std::string sourceText() const { return window.focusSource(); }
    const std::string& targetLanguage() const { return window.targetLanguage; }
    uint64_t mergeablePieceId() const { return window.mergeableId; }
    uint64_t mergeableSourceRev() const { return window.mergeableSourceRev; }
    std::string mergeableSourceText() const { return window.mergeableSource(); }
};

std::string buildCaptionToonSystemPrompt(const std::string& targetLanguage = "Simplified Chinese",
                                         const std::string& sceneContextBlock = {});

bool decodeCaptionToonStreamPreview(const std::string& rawToonPrefix, std::string& outPreview);

bool parseCaptionToonWindowResponse(const std::string& rawToon,
                                    const CaptionLlmEffect& effect,
                                    bool isFinalOverride,
                                    bool hasFinalOverride,
                                    const std::string& model,
                                    uint64_t nowMs,
                                    CaptionLlmProposalCompleted& outEvent);

class LlmTranslationWatcher {
public:
    explicit LlmTranslationWatcher(CaptionCenter& center,
                                   CaptionPacingPolicy policy = CaptionPacingPolicy::cloudDefault(),
                                   bool isStructuredBackend = true);
    ~LlmTranslationWatcher();

    LlmTranslationWatcher(const LlmTranslationWatcher&) = delete;
    LlmTranslationWatcher& operator=(const LlmTranslationWatcher&) = delete;

    void setPolicy(const CaptionPacingPolicy& policy) { policy_ = policy; }
    const CaptionPacingPolicy& policy() const { return policy_; }
    void setIsStructuredBackend(bool structured) { isStructuredBackend_ = structured; }
    bool isStructuredBackend() const { return isStructuredBackend_; }

    std::vector<CaptionLlmEffect> drainEffects();
    uint64_t nextDueMs() const; // 0 = None
    std::vector<CaptionLlmEffect> tick(uint64_t nowMs);
    void resetInFlight();
    void reconcileNow(uint64_t nowMs = 0);

private:
    struct PieceWatchSlot {
        uint64_t pieceId = 0;
        uint64_t dirtySinceMs = 0;
        uint64_t lastSubmitMs = 0;
        uint64_t lastCompleteMs = 0;
        uint64_t lastSubmittedRev = 0;
        uint64_t inFlightJobId = 0;
        bool inFlightIsFinal = false;
        uint64_t inFlightSourceRev = 0;
        std::string inFlightSourceText;
        bool hasPendingDirty = false;
    };

    uint64_t allocJobId() { return nextJobId_++; }
    void cancelSlot(uint64_t epoch, PieceWatchSlot& slot);
    uint64_t computeSlotDueMs(const PieceWatchSlot& slot, bool& outHasDue) const;
    void onStateChanged(const CaptionCenterState& state);
    void reconcile(const CaptionCenterState& state, uint64_t nowMs);
    void submitForPiece(const CaptionCenterState& state,
                        const CaptionPieceSnapshot& p,
                        PieceWatchSlot& slot,
                        bool isFinal,
                        uint64_t nowMs);

    CaptionCenter& center_;
    CaptionPacingPolicy policy_;
    bool isStructuredBackend_ = true;
    uint64_t subId_ = 0;
    uint64_t observedEpoch_ = 1;
    uint64_t nextJobId_ = 1;
    std::unordered_map<uint64_t, PieceWatchSlot> slots_;
    std::vector<CaptionLlmEffect> outbox_;
};

} // namespace hoverdict
