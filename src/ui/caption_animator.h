#pragma once

#include "caption/caption_types.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace hoverdict {
namespace ui {

// Pure OS-neutral VSync text reveal, continuous line-break carry-over, smooth context-focus
// dimming, and grapheme-safe backspace-and-retype auto-correction animator for Live Caption.
class CaptionTextAnimator {
public:
    struct LineState {
        std::string shown;
        std::string target;
        double budget = 0.0;
        float pauseTimerSec = 0.0f;
        size_t caretUtf8Byte = std::string::npos; // `npos` = end of line; byte offset in `shown` during mid-line edit
        bool erasing = false;
        bool retyping = false;
        bool targetDone = false;

        bool isAnimating() const { return shown != target; }
        bool isCorrecting() const { return erasing || (retyping && shown != target); }
    };

    struct SegmentAnim {
        LineState orig;
        LineState trans;
        float focus = 1.0f; // 1.0 = active primary tail brightness, 0.0 = dimmed historical slot
        bool isTail = true;
    };

    // Continuous visual transfer when a streaming line splits/peels its trailing words onto a new
    // segment below: moves the already-displayed words smoothly from their old glyph position
    // into the new line's start in feed-space with zero focus jump, scroll lag, or X-jitter.
    struct SplitCarryTransfer {
        uint64_t fromSegId = 0;
        uint64_t toSegId = 0;
        size_t fromSplitUtf8Byte = 0;
        size_t carriedUtf8Bytes = 0;
        float progress = 0.0f;        // 0.0 -> 1.0
        float durationSec = 0.24f;
        bool originCaptured = false;  // Filled once by renderer from previous frame's text layout
        bool hasFeedAnchor = false;   // True when `fromFeedY` tracks scrolling feed coordinates
        float fromX = 0.0f;
        float fromViewportY = 0.0f;
        float fromFeedY = 0.0f;       // `fromViewportY + captureScrollY`
        float carriedWidthDip = 0.0f; // Fixed width of carried prefix at split time

        void resolveGlideOrigin(float targetLeftX,
                                float targetViewportY,
                                float viewportRightX,
                                float currentScrollY,
                                float fallbackContentWidthDip,
                                float& outDrawX,
                                float& outDrawY) const;
    };

    // Independent per-track focus cursor state (Source ASR cursor & Translation cursor have
    // separate segment anchors, fade lifecycles, breathing phases, and auto-correction flags).
    struct FocusCursorState {
        uint64_t segId = 0;
        float alpha = 0.0f;
        float pulse = 0.0f;
        float holdTimerSec = 0.0f;
        float lastDirtyAlpha = -1.0f;
        size_t caretUtf8Byte = std::string::npos;
        bool activelyStreaming = false;
        bool correcting = false;
    };

    void clear();

    // Synchronizes animation targets from the latest snapshot.
    // When `snapImmediate` is true (initial show / QA finishAnimationsNow), snaps all shown text to target.
    // Returns true if displayed `shown` text, transfers, or visible cursor position changed immediately.
    bool syncFromSegments(const std::vector<CaptionSegment>& segments, bool snapImmediate);

    // Advances all active segment animations, focus transitions & carry transfers by `dtSec`.
    // Pass `focusDimEnabled = false` when focus dimming is inactive (e.g. tallFeedMode or transparent mode)
    // so invisible focus decay never triggers redundant VSync frames.
    // Returns true if any displayed string changed (requiring a text-layout rebuild), and sets
    // `*outVisualDirty = true` whenever any glyph, focus fade, carry glide, or visible cursor changed.
    bool tick(float dtSec, bool sessionLiveUnpaused, bool* outVisualDirty = nullptr, bool focusDimEnabled = true);

    // Returns true if animation loop should keep running (text typing/erasing, carry glide, focus fade, or cursor).
    bool hasActiveMotion(bool sessionLiveUnpaused, bool focusDimEnabled = true) const;

    // Returns true only when continuous VSync frames are actively needed right now (typing/erasing,
    // carry glide, focus fade, or caret alpha fade). Returns false while a live caret is resting
    // steadily at alpha=1.0 so the VSync pacer sleeps at 0 Hz between events.
    bool needsContinuousVSync(bool sessionLiveUnpaused, bool focusDimEnabled = true) const;

    // Returns true when speech has finished and a visible caret is waiting out its hold timer
    // before fading out (allows the host window to arm a single one-shot timer instead of polling).
    bool hasPendingCursorHold(bool sessionLiveUnpaused) const;

    // Immediately expires idle cursor hold timers (called by the host window's one-shot timer).
    void expireCursorHolds();

    // Returns true if high-framerate visual motion (carry transfer or visible focus dimming fade) is in flight.
    bool hasActiveVisualTransition(bool focusDimEnabled = true) const;

    // Returns true if any segment is actively typing or erasing characters right now.
    bool hasActiveTyping() const;

    // Resolves currently displayed UTF-8 text for `seg.id` (falling back to `seg.original`/`seg.translation`).
    const std::string& displayedOriginal(const CaptionSegment& seg) const;
    const std::string& displayedTranslation(const CaptionSegment& seg) const;

    // Returns smooth `[0.0, 1.0]` focus weight (`1.0` = active primary row, `0.0` = dimmed context row).
    float segmentFocusFactor(uint64_t segId, bool isTail, bool tallFeedMode) const;

    // Returns true if `segId` is currently running a backspace-and-retype auto-correction animation.
    bool isSegmentCorrecting(uint64_t segId, bool isTranslation) const;

    // Returns true if `segId`'s original or translation text is actively typing/erasing right now.
    bool isLineAnimating(uint64_t segId, bool isTranslation) const;

    std::vector<SplitCarryTransfer>& activeTransfers() { return transfers_; }
    const std::vector<SplitCarryTransfer>& activeTransfers() const { return transfers_; }
    const SplitCarryTransfer* findTransferForTarget(uint64_t toSegId) const;

    const FocusCursorState& sourceCursor() const { return origCursor_; }
    const FocusCursorState& translationCursor() const { return transCursor_; }

    // Pure single-line step helper exposed for deterministic unit testing.
    static bool advanceLine(LineState& st, float dtSec, bool isTranslation);

private:
    static constexpr size_t kMaxTrackedSegments = 10;

    void refreshCursorAnchors();

    std::unordered_map<uint64_t, SegmentAnim> anims_;
    std::vector<SplitCarryTransfer> transfers_;
    uint64_t latestTailSegId_ = 0;
    uint64_t latestOrigSegId_ = 0;
    uint64_t latestTransSegId_ = 0;
    bool latestTailStreaming_ = false;
    FocusCursorState origCursor_{};
    FocusCursorState transCursor_{};
};

struct CaptionFeedBlockMetric {
    uint64_t segmentId = 0;
    float feedTopDip = 0.0f;
    float heightDip = 0.0f;
};

struct CaptionScrollAnchor {
    bool hadBlocks = false;
    uint64_t primarySegId = 0;
    float primaryRelY = 0.0f;
    uint64_t fallbackSegId = 0;
    float fallbackRelY = 0.0f;
};

// Unified OS-neutral presentation state machine (hover-lookup freeze queue, solid-card <-> frosted-glass
// <-> transparent cross-fades, and bidirectional damped feed scrolling with 2-anchor eviction continuity)
// shared by Win32 CaptionWindow and macOS MacCaptionPanel.
struct CaptionPresentationState {
    static constexpr float kLiveShrinkOverscrollDip = 120.0f;
    static constexpr float kScrollSettleEpsDip      = 0.08f;

    CaptionViewSnapshot liveSnapshot;
    CaptionViewSnapshot displayedSnapshot;
    bool hoverFrozen = false;
    bool hasPendingFrozenSnapshot = false;

    CaptionTextAnimator textAnim;

    bool transparentMode = false;
    bool locked = false;
    bool mouseInside = false;
    bool unlockZoneHovered = false;
    bool unlockPillHovered = false;

    float backdropMix = 1.0f;   // 1.0 = solid card, 0.0 = transparent mode
    float glassMix = 0.0f;      // 1.0 = frosted glass hover overlay, 0.0 = none
    float toolbarReveal = 0.0f;
    float unlockReveal = 0.0f;
    float fadeAlpha = 1.0f;
    uint64_t toolbarHoldUntilMs = 0;
    float liveMeterSmoothed = 0.0f;
    float lastRenderedMeter = -1.0f;

    bool pinnedToLive = true;
    float scrollY = 0.0f;
    float targetScrollY = 0.0f;
    float minScrollY = 0.0f;
    float maxScrollY = 0.0f;
    float totalFeedHeightDip = 0.0f;

    void resetForShow(const CaptionViewSnapshot& initialSnap,
                      bool initialTransparent,
                      uint64_t nowMs,
                      uint64_t holdDurationMs);
    void resetForHide();

    // Applies incoming snapshot unless held by `hoverFrozen` (returns true when `displayedSnapshot` updated).
    // When `outImmediateVisualChange` is non-null, sets it true only if pixels need an immediate layout/frame
    // right now (false when only future typewriter targets or streaming hold flags were queued).
    bool receiveSnapshot(const CaptionViewSnapshot& snap, bool* outImmediateVisualChange = nullptr);

    // Toggles hover-lookup freeze; sets `outThawedSnapshot = true` when a deferred snapshot is flushed on thaw.
    bool setHoverFreeze(bool frozen, bool& outThawedSnapshot);

    // Toggles transparent mode while pre-arming frosted glass beneath a hovered card (zero transparent dip).
    bool setTransparent(bool transparent);

    bool isMeterVisible() const {
        return !locked && !displayedSnapshot.paused &&
               (toolbarReveal > 0.02f || backdropMix > 0.02f);
    }
    bool isSessionLiveUnpaused() const {
        return displayedSnapshot.active && !displayedSnapshot.paused;
    }

    // Returns true if the live meter or chrome animations need another frame.
    bool stepChromeAndMeter(float dtSec,
                            uint64_t nowMs,
                            bool sampleMeter,
                            float rawMeter,
                            bool& outChromeMoving,
                            bool& outVisualDirty);

    // Steps only the audio level meter (used by event-driven idle timer when VSync is asleep).
    // Returns true if the meter visibly changed and warrants a single repaint.
    bool stepIdleMeter(float dtSec, float rawMeter);

    CaptionScrollAnchor captureScrollAnchor(const std::vector<CaptionFeedBlockMetric>& prevBlocks) const;

    void reconcileFeedScroll(const std::vector<CaptionFeedBlockMetric>& newBlocks,
                             float newTotalFeedHeightDip,
                             float bodyHeightDip,
                             const CaptionScrollAnchor& anchor,
                             bool snapImmediate);

    bool isScrollMoving() const { return std::fabs(targetScrollY - scrollY) > kScrollSettleEpsDip; }
    bool stepScroll(float dtSec);
    float effectiveScrollY(float dpiScale = 1.0f) const;
    float scrollRangeDip() const { return (maxScrollY > minScrollY) ? (maxScrollY - minScrollY) : 0.0f; }

    // Positive `deltaDip` scrolls up into earlier history. Returns true if `pinnedToLive` changed.
    bool applyWheelDeltaDip(float deltaDip);

    void snapAllAnimations();
};

} // namespace ui
} // namespace hoverdict
