#include "ui/caption_animator.h"

#include <algorithm>
#include <cmath>

namespace hoverdict {
namespace ui {

namespace {

bool syncAnimatorWithSnapshot(CaptionPresentationState& st,
                              const CaptionViewSnapshot& nextSnap) {
    return st.textAnim.syncFromSegments(nextSnap.segments, /*snapImmediate=*/false, nextSnap.displayMode);
}

} // namespace

void CaptionPresentationState::resetForShow(const CaptionViewSnapshot& initialSnap,
                                            bool initialTransparent,
                                            uint64_t nowMs,
                                            uint64_t holdDurationMs,
                                            bool initialAlwaysOnTop) {
    liveSnapshot = displayedSnapshot = initialSnap;
    hoverFrozen = hasPendingFrozenSnapshot = false;
    transparentMode = initialTransparent;
    alwaysOnTop = initialAlwaysOnTop;
    if (!transparentMode) locked = false;
    backdropMix = transparentMode ? 0.0f : 1.0f;
    pinnedToLive = true;
    scrollY = targetScrollY = minScrollY = maxScrollY = totalFeedHeightDip = 0.0f;
    unlockZoneHovered = unlockPillHovered = false;
    unlockReveal = fadeAlpha = 0.0f;
    toolbarHoldUntilMs = locked ? 0 : (nowMs + holdDurationMs);
    toolbarReveal = locked ? 0.0f : 1.0f;
    glassMix = (transparentMode && !locked) ? 1.0f : 0.0f;
    lastRenderedMeter = -1.0f;
    textAnim.syncFromSegments(displayedSnapshot.segments, /*snapImmediate=*/true, displayedSnapshot.displayMode);
}

void CaptionPresentationState::resetForHide() {
    locked = false;
    hoverFrozen = hasPendingFrozenSnapshot = mouseInside = false;
    unlockZoneHovered = unlockPillHovered = false;
    toolbarHoldUntilMs = 0;
    toolbarReveal = unlockReveal = glassMix = 0.0f;
    lastRenderedMeter = -1.0f;
}

bool CaptionPresentationState::receiveSnapshot(const CaptionViewSnapshot& snap,
                                               bool* outImmediateVisualChange) {
    if (outImmediateVisualChange) *outImmediateVisualChange = false;
    liveSnapshot = snap;
    if (hoverFrozen) { hasPendingFrozenSnapshot = true; return false; }

    // Ignore non-visual metadata-only snapshot notifications (e.g. hearingSpeech / meterLevel ticks)
    // so the UI never rebuilds text layouts or wakes the VSync loop when nothing visible changed.
    bool chromeOrStructDiff = false;
    bool segContentOrFlagDiff = false;
    if (displayedSnapshot.active != snap.active ||
        displayedSnapshot.paused != snap.paused ||
        displayedSnapshot.source != snap.source ||
        displayedSnapshot.displayMode != snap.displayMode ||
        displayedSnapshot.isErrorStatus != snap.isErrorStatus ||
        displayedSnapshot.statusText != snap.statusText ||
        displayedSnapshot.errorMessage != snap.errorMessage ||
        displayedSnapshot.errorKind != snap.errorKind ||
        displayedSnapshot.errorIsTranslation != snap.errorIsTranslation ||
        displayedSnapshot.segments.size() != snap.segments.size()) {
        chromeOrStructDiff = true;
    } else {
        for (size_t i = 0; i < displayedSnapshot.segments.size(); ++i) {
            const auto& x = displayedSnapshot.segments[i];
            const auto& y = snap.segments[i];
            if (x.id != y.id || x.sameLanguage != y.sameLanguage) {
                chromeOrStructDiff = true;
                break;
            }
            if (x.streaming != y.streaming || x.original != y.original || x.translation != y.translation) {
                segContentOrFlagDiff = true;
            }
        }
    }
    displayedSnapshot = snap;
    if (!chromeOrStructDiff && !segContentOrFlagDiff) {
        return false;
    }
    const bool animImmediate = syncAnimatorWithSnapshot(*this, displayedSnapshot);
    if (outImmediateVisualChange) *outImmediateVisualChange = chromeOrStructDiff || animImmediate;
    return true;
}

bool CaptionPresentationState::setHoverFreeze(bool frozen, bool& outThawedSnapshot) {
    outThawedSnapshot = false;
    if (hoverFrozen == frozen) return false;
    hoverFrozen = frozen;
    if (!frozen && hasPendingFrozenSnapshot) {
        hasPendingFrozenSnapshot = false;
        displayedSnapshot = liveSnapshot;
        syncAnimatorWithSnapshot(*this, displayedSnapshot);
        outThawedSnapshot = true;
    }
    return true;
}

bool CaptionPresentationState::setTransparent(bool transparent) {
    if (transparentMode == transparent) return false;
    transparentMode = transparent;
    if (!transparentMode) {
        locked = false;
        unlockZoneHovered = unlockPillHovered = false;
        unlockReveal = 0.0f;
    }
    if (transparentMode && !locked && mouseInside) glassMix = 1.0f;
    return true;
}

bool CaptionPresentationState::setAlwaysOnTop(bool onTop) {
    if (alwaysOnTop == onTop) return false;
    alwaysOnTop = onTop;
    return true;
}

bool CaptionPresentationState::stepChromeAndMeter(
    float dtSec, uint64_t nowMs, bool sampleMeter, float rawMeter,
    bool& outChromeMoving, bool& outVisualDirty) {
    bool keepRunning = false;
    outChromeMoving = false;
    auto approach = [&](float& val, float target, float rate, float eps, bool markChrome) {
        if (std::fabs(target - val) > eps) {
            val += (target - val) * (1.0f - std::exp(-rate * dtSec));
            outVisualDirty = true;
            if (markChrome) outChromeMoving = true;
            if (std::fabs(target - val) > eps) keepRunning = true;
            else val = target;
        } else {
            val = target;
        }
    };

    const bool holdToolbar = (toolbarHoldUntilMs != 0 && nowMs < toolbarHoldUntilMs);
    const bool keepGlassUnderCard = (!transparentMode && backdropMix < 0.99f && glassMix > 0.01f);
    const bool wantGlass = !locked && ((transparentMode && (mouseInside || holdToolbar)) || keepGlassUnderCard);
    const float targetToolbar = locked ? 0.0f : ((!transparentMode || mouseInside || holdToolbar) ? 1.0f : 0.0f);

    approach(toolbarReveal, targetToolbar, 18.0f, 0.006f, true);
    approach(unlockReveal, (locked && (unlockZoneHovered || unlockPillHovered)) ? 1.0f : 0.0f, 18.0f, 0.006f, true);
    approach(backdropMix, transparentMode ? 0.0f : 1.0f, 16.0f, 0.006f, true);
    if (!transparentMode && backdropMix >= 0.99f) glassMix = 0.0f;
    else approach(glassMix, wantGlass ? 1.0f : 0.0f, wantGlass ? 22.0f : 16.0f, 0.006f, true);

    if (sampleMeter && isMeterVisible()) {
        const float targetMeter = isSessionLiveUnpaused() ? std::clamp(rawMeter, 0.0f, 1.0f) : 0.0f;
        if (std::fabs(targetMeter - liveMeterSmoothed) > 0.004f) {
            const float rate = (targetMeter > liveMeterSmoothed) ? 22.0f : 10.0f;
            liveMeterSmoothed += (targetMeter - liveMeterSmoothed) * (1.0f - std::exp(-rate * dtSec));
            if (std::fabs(targetMeter - liveMeterSmoothed) <= 0.004f) liveMeterSmoothed = targetMeter;
        } else {
            liveMeterSmoothed = targetMeter;
        }
        const bool meterSettledZero = (lastRenderedMeter > 0.004f && liveMeterSmoothed <= 0.004f);
        if (lastRenderedMeter < 0.0f) {
            lastRenderedMeter = liveMeterSmoothed;
            if (liveMeterSmoothed > 0.004f) outVisualDirty = true;
        } else if (std::fabs(liveMeterSmoothed - lastRenderedMeter) >= 0.020f || meterSettledZero) {
            lastRenderedMeter = liveMeterSmoothed;
            outVisualDirty = true;
        }
    } else if (!isSessionLiveUnpaused() && liveMeterSmoothed > 0.004f) {
        liveMeterSmoothed = 0.0f;
        lastRenderedMeter = 0.0f;
        outVisualDirty = true;
    }
    return keepRunning;
}

bool CaptionPresentationState::stepIdleMeter(float dtSec, float rawMeter) {
    if (!isMeterVisible()) return false;
    const float targetMeter = isSessionLiveUnpaused() ? std::clamp(rawMeter, 0.0f, 1.0f) : 0.0f;
    if (std::fabs(targetMeter - liveMeterSmoothed) > 0.006f) {
        const float rate = (targetMeter > liveMeterSmoothed) ? 18.0f : 9.0f;
        liveMeterSmoothed += (targetMeter - liveMeterSmoothed) * (1.0f - std::exp(-rate * dtSec));
        if (std::fabs(targetMeter - liveMeterSmoothed) <= 0.006f) liveMeterSmoothed = targetMeter;
    } else {
        liveMeterSmoothed = targetMeter;
    }
    const bool settledZero = (lastRenderedMeter > 0.006f && liveMeterSmoothed <= 0.006f);
    if (lastRenderedMeter < 0.0f || std::fabs(liveMeterSmoothed - lastRenderedMeter) >= 0.025f || settledZero) {
        lastRenderedMeter = liveMeterSmoothed;
        return true;
    }
    return false;
}

CaptionScrollAnchor CaptionPresentationState::captureScrollAnchor(
    const std::vector<CaptionFeedBlockMetric>& prevBlocks) const {
    CaptionScrollAnchor anchor;
    if (prevBlocks.empty()) return anchor;
    anchor.hadBlocks = true;
    size_t idx = prevBlocks.size();
    for (size_t i = 0; i < prevBlocks.size(); ++i) {
        if (prevBlocks[i].feedTopDip + prevBlocks[i].heightDip >= scrollY) { idx = i; break; }
    }
    if (idx == prevBlocks.size()) idx = prevBlocks.size() - 1;
    anchor.primarySegId = prevBlocks[idx].segmentId;
    anchor.primaryRelY = scrollY - prevBlocks[idx].feedTopDip;
    if (idx + 1 < prevBlocks.size()) {
        anchor.fallbackSegId = prevBlocks[idx + 1].segmentId;
        anchor.fallbackRelY = scrollY - prevBlocks[idx + 1].feedTopDip;
    } else if (idx > 0) {
        anchor.fallbackSegId = prevBlocks[idx - 1].segmentId;
        anchor.fallbackRelY = scrollY - prevBlocks[idx - 1].feedTopDip;
    }
    return anchor;
}

void CaptionPresentationState::reconcileFeedScroll(
    const std::vector<CaptionFeedBlockMetric>& newBlocks,
    float newTotalFeedHeightDip, float bodyHeightDip,
    const CaptionScrollAnchor& anchor, bool snapImmediate) {
    totalFeedHeightDip = newTotalFeedHeightDip;
    if (newBlocks.empty()) {
        totalFeedHeightDip = minScrollY = maxScrollY = scrollY = targetScrollY = 0.0f;
        pinnedToLive = true;
        return;
    }

    const float bodyH = std::max(32.0f, bodyHeightDip);
    const float bottomScrollY = totalFeedHeightDip - bodyH;
    minScrollY = std::min(0.0f, bottomScrollY);
    maxScrollY = bottomScrollY;
    const float liveMinClamp = std::min(minScrollY, -bodyH);
    const float hi = maxScrollY + (snapImmediate ? 0.0f : kLiveShrinkOverscrollDip);

    if ((snapImmediate || !anchor.hadBlocks) && pinnedToLive) {
        scrollY = targetScrollY = maxScrollY;
        return;
    }

    auto findBlockTop = [&](uint64_t segId, float& outTop) -> bool {
        if (segId == 0) return false;
        for (const auto& blk : newBlocks) {
            if (blk.segmentId == segId) { outTop = blk.feedTopDip; return true; }
        }
        return false;
    };

    float matchedTop = 0.0f, matchedRelY = 0.0f;
    bool hasMatch = false;
    if (findBlockTop(anchor.primarySegId, matchedTop)) { matchedRelY = anchor.primaryRelY; hasMatch = true; }
    else if (findBlockTop(anchor.fallbackSegId, matchedTop)) { matchedRelY = anchor.fallbackRelY; hasMatch = true; }

    const float lo = pinnedToLive ? liveMinClamp : minScrollY;
    if (hasMatch) {
        const float rawAnchored = matchedTop + matchedRelY;
        scrollY = std::clamp(rawAnchored, lo, hi);
        if (!pinnedToLive) {
            targetScrollY = std::clamp(rawAnchored, minScrollY, maxScrollY);
            if (snapImmediate) scrollY = targetScrollY;
        }
    }

    if (pinnedToLive) {
        // Preserve zero-jump Frame-0 continuity for normal line wraps (~24 DIP) and single-row
        // splits/insertions (~56-68 DIP) so existing rows and cursors glide upward smoothly,
        // while bounding extreme multi-row bursts so the live tail never lags off-screen.
        const float maxLiveLagDip = std::max(84.0f, bodyH * 0.72f);
        scrollY = std::clamp(scrollY, lo, hi);
        if (!snapImmediate && scrollY < maxScrollY - maxLiveLagDip) {
            scrollY = maxScrollY - maxLiveLagDip;
        }
        targetScrollY = maxScrollY;
    } else {
        targetScrollY = std::clamp(targetScrollY, minScrollY, maxScrollY);
        scrollY = snapImmediate ? targetScrollY : std::clamp(scrollY, minScrollY, hi);
    }
}

bool CaptionPresentationState::stepScroll(float dtSec) {
    if (std::fabs(targetScrollY - scrollY) > kScrollSettleEpsDip) {
        scrollY += (targetScrollY - scrollY) * (1.0f - std::exp(-15.5f * dtSec));
        if (std::fabs(targetScrollY - scrollY) <= kScrollSettleEpsDip) scrollY = targetScrollY;
        return true;
    }
    if (scrollY != targetScrollY) { scrollY = targetScrollY; return true; }
    return false;
}

float CaptionPresentationState::effectiveScrollY(float dpiScale) const {
    if (isScrollMoving()) return scrollY;
    const float sc = std::max(1.0f, dpiScale);
    return std::round(scrollY * sc) / sc;
}

bool CaptionPresentationState::applyWheelDeltaDip(float deltaDip) {
    if (scrollRangeDip() <= 1.0f) return false;
    targetScrollY = std::clamp(targetScrollY - deltaDip, minScrollY, maxScrollY);
    const bool wasPinned = pinnedToLive;
    pinnedToLive = (targetScrollY >= maxScrollY - 8.0f);
    if (pinnedToLive) targetScrollY = maxScrollY;
    return wasPinned != pinnedToLive;
}

void CaptionPresentationState::snapAllAnimations() {
    fadeAlpha = 1.0f;
    toolbarHoldUntilMs = 0;
    toolbarReveal = locked ? 0.0f : ((!transparentMode || mouseInside) ? 1.0f : 0.0f);
    unlockReveal = (locked && (unlockZoneHovered || unlockPillHovered)) ? 1.0f : 0.0f;
    backdropMix = transparentMode ? 0.0f : 1.0f;
    glassMix = (transparentMode && !locked && mouseInside) ? 1.0f : 0.0f;
    textAnim.syncFromSegments(displayedSnapshot.segments, /*snapImmediate=*/true, displayedSnapshot.displayMode);
    if (pinnedToLive) targetScrollY = maxScrollY;
    scrollY = targetScrollY;
}

} // namespace ui
} // namespace hoverdict
