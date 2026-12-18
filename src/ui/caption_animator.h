#pragma once

#include "caption/caption_reconciler.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace hoverdict {
namespace ui {

// Pure OS-neutral VSync text reveal, continuous line-break carry-over, and backspace-and-retype
// auto-correction animator for Live Caption.
// Tracks ALL recently active segments concurrently so finalized rows still receiving SSE translation
// tokens stream smoothly at full monitor refresh rate (60/120/144/240 Hz) right alongside the live tail.
class CaptionTextAnimator {
public:
    struct LineState {
        std::string shown;
        std::string target;
        double budget = 0.0;
        float pauseTimerSec = 0.0f;
        bool erasing = false;
        bool retyping = false;
        bool targetDone = false;

        bool isAnimating() const { return shown != target; }
        bool isCorrecting() const { return erasing || (retyping && shown != target); }
    };

    struct SegmentAnim {
        LineState orig;
        LineState trans;
    };

    // Continuous visual transfer when a streaming line splits/peels its trailing words onto a new
    // segment below: moves the already-displayed words smoothly from their old glyph position
    // `(fromX, fromViewportY)` into the new line's start with zero focus jump or re-typing.
    struct SplitCarryTransfer {
        uint64_t fromSegId = 0;
        uint64_t toSegId = 0;
        size_t fromSplitUtf8Byte = 0;
        size_t carriedUtf8Bytes = 0;
        float progress = 0.0f;       // 0.0 -> 1.0
        float durationSec = 0.24f;
        bool originCaptured = false; // Filled once by renderer from previous frame's text layout
        float fromX = 0.0f;
        float fromViewportY = 0.0f;
    };

    // Independent per-track focus cursor state (Source ASR cursor & Translation cursor have
    // separate segment anchors, fade lifecycles, breathing phases, and auto-correction flags).
    struct FocusCursorState {
        uint64_t segId = 0;
        float alpha = 0.0f;
        float pulse = 0.0f;
        float holdTimerSec = 0.0f;
        bool activelyStreaming = false;
        bool correcting = false;
    };

    void clear();

    // Synchronizes animation targets from the latest snapshot.
    // When `snapImmediate` is true (initial show / QA finishAnimationsNow), snaps all shown text to target.
    void syncFromSegments(const std::vector<CaptionSegment>& segments, bool snapImmediate);

    // Advances all active segment animations & line-break carry transfers by `dtSec` at full VSync framerate.
    // Returns true if any displayed string changed (requiring a text-layout rebuild).
    bool tick(float dtSec, bool sessionLiveUnpaused);

    // Returns true if VSync animation timer should keep running (text typing/erasing, carry glide, or cursor pulse).
    bool hasActiveMotion(bool sessionLiveUnpaused) const;

    // Resolves currently displayed UTF-8 text for `seg.id` (falling back to `seg.original`/`seg.translation`).
    const std::string& displayedOriginal(const CaptionSegment& seg) const;
    const std::string& displayedTranslation(const CaptionSegment& seg) const;

    // Returns true if `segId` is currently running a backspace-and-retype auto-correction animation.
    bool isSegmentCorrecting(uint64_t segId, bool isTranslation) const;

    // Returns true if `segId`'s original or translation text is actively typing/erasing right now.
    bool isLineAnimating(uint64_t segId, bool isTranslation) const;

    // Active continuous line-break carry transfers (renderer populates `originCaptured/fromX/fromViewportY`).
    std::vector<SplitCarryTransfer>& activeTransfers() { return transfers_; }
    const SplitCarryTransfer* findTransferForTarget(uint64_t toSegId) const;

    // Independent focus cursors for Source speech (ASR) and Translation tracks.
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

} // namespace ui
} // namespace hoverdict
