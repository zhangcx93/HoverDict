#include "ui/popup_layout.h"

#include <algorithm>
#include <cmath>

namespace hoverdict {

PopupPlacement computePopupPlacement(const RectI& wordRect,
                                     const RectI& monitorRect,
                                     const RectI& workRect,
                                     bool isFullscreenApp,
                                     uint32_t dpi,
                                     float cardWidthDip,
                                     float minHeightDip,
                                     float maxHeightDip,
                                     float offlineContentHeightDip) {
    PopupPlacement p;
    const float scale = std::max(1.0f, static_cast<float>(dpi) / 96.0f);
    p.dpiScale = scale;
    p.cardWidthDip = cardWidthDip;
    p.shadowPadDip = 20.0f;

    const RectI& bounds = isFullscreenApp ? monitorRect : workRect;
    const int marginPx = static_cast<int>(std::round(14.0f * scale));
    const int wordGapPx = static_cast<int>(std::round(8.0f * scale));
    const int cardWidthPx = static_cast<int>(std::round(cardWidthDip * scale));

    float availMonHDip = std::max(minHeightDip, static_cast<float>(bounds.height() - marginPx * 2) / scale);
    // Dynamic comfortable reading height cap computed from monitor size (not a rigid small constant!)
    float dynamicExpandCapDip = std::min(availMonHDip, std::max(maxHeightDip, std::min(740.0f, availMonHDip * 0.72f)));
    float initialCapDip = std::min(maxHeightDip, availMonHDip);
    p.initialHeightDip = std::max(minHeightDip, std::min(initialCapDip, offlineContentHeightDip));

    // Horizontal position: gently offset left of word start so eye reads naturally left-to-right
    int desiredLeft = wordRect.left - static_cast<int>(std::round(14.0f * scale));
    int minLeft = bounds.left + marginPx;
    int maxLeft = std::max(minLeft, bounds.right - marginPx - cardWidthPx);
    p.cardLeftPx = std::max(minLeft, std::min(maxLeft, desiredLeft));

    // Available vertical room below and above the hovered word
    int belowTop = wordRect.bottom + wordGapPx;
    int spaceBelowPx = bounds.bottom - marginPx - belowTop;
    float spaceBelowDip = static_cast<float>(spaceBelowPx) / scale;

    int aboveBottom = wordRect.top - wordGapPx;
    int spaceAbovePx = aboveBottom - (bounds.top + marginPx);
    float spaceAboveDip = static_cast<float>(spaceAbovePx) / scale;

    // Prefer BELOW if there is comfortable room to display & expand downward (or below >= above)
    float minPreferredBelowDip = std::max(p.initialHeightDip, std::min(300.0f, availMonHDip * 0.34f));

    if (spaceBelowDip >= minPreferredBelowDip || spaceBelowDip >= spaceAboveDip) {
        p.placedBelow = true;
        if (spaceBelowDip < p.initialHeightDip && spaceBelowDip >= minHeightDip) {
            p.initialHeightDip = spaceBelowDip;
        }
        int initHPx = static_cast<int>(std::round(p.initialHeightDip * scale));
        int maxTop = bounds.bottom - marginPx - initHPx;
        p.cardTopPx = std::max(bounds.top + marginPx, std::min(maxTop, belowTop));
        p.anchorBottomPx = p.cardTopPx + initHPx;

        // Position-computed max expand height = available clean room downward, capped at comfortable reading height
        float realBelowDip = static_cast<float>((bounds.bottom - marginPx) - p.cardTopPx) / scale;
        p.maxExpandHeightDip = std::max(p.initialHeightDip, std::min(dynamicExpandCapDip, realBelowDip));

        int padPx = static_cast<int>(std::ceil(p.shadowPadDip * scale));
        p.surfaceLeftPx = p.cardLeftPx - padPx;
        p.surfaceTopPx = p.cardTopPx - padPx;
        p.surfaceWidthPx = cardWidthPx + padPx * 2;
        p.surfaceHeightPx = static_cast<int>(std::ceil(p.maxExpandHeightDip * scale)) + padPx * 2;
    } else {
        // Near bottom of screen (e.g. game subtitles!): place ABOVE the word and anchor the bottom edge
        // so expanding upward keeps the hovered word/subtitle 100% uncovered right underneath!
        p.placedBelow = false;
        if (spaceAboveDip < p.initialHeightDip && spaceAboveDip >= minHeightDip) {
            p.initialHeightDip = spaceAboveDip;
        }
        int initHPx = static_cast<int>(std::round(p.initialHeightDip * scale));
        int clampedBottom = std::max(bounds.top + marginPx + initHPx,
                                     std::min(bounds.bottom - marginPx, aboveBottom));
        p.anchorBottomPx = clampedBottom;
        p.cardTopPx = clampedBottom - initHPx;

        float realAboveDip = static_cast<float>(p.anchorBottomPx - (bounds.top + marginPx)) / scale;
        p.maxExpandHeightDip = std::max(p.initialHeightDip, std::min(dynamicExpandCapDip, realAboveDip));

        int padPx = static_cast<int>(std::ceil(p.shadowPadDip * scale));
        int maxExpPx = static_cast<int>(std::ceil(p.maxExpandHeightDip * scale));
        p.surfaceLeftPx = p.cardLeftPx - padPx;
        p.surfaceTopPx = p.anchorBottomPx - maxExpPx - padPx;
        p.surfaceWidthPx = cardWidthPx + padPx * 2;
        p.surfaceHeightPx = maxExpPx + padPx * 2;
    }

    return p;
}

PopupPlacement computeSidePopupPlacement(const RectI& regionRect,
                                         const RectI& monitorRect,
                                         const RectI& workRect,
                                         bool isFullscreenApp,
                                         uint32_t dpi,
                                         float cardWidthDip,
                                         float minHeightDip,
                                         float maxHeightDip,
                                         float initialContentHeightDip) {
    const float scale = std::max(1.0f, static_cast<float>(dpi) / 96.0f);
    const RectI& bounds = isFullscreenApp ? monitorRect : workRect;
    const int marginPx = static_cast<int>(std::round(14.0f * scale));
    const int sideGapPx = static_cast<int>(std::round(12.0f * scale));
    const int minSideWidthPx = static_cast<int>(std::round(300.0f * scale));
    const int desiredCardWidthPx = static_cast<int>(std::round(cardWidthDip * scale));

    const int spaceRightPx = (bounds.right - marginPx) - (regionRect.right + sideGapPx);
    const int spaceLeftPx  = (regionRect.left - sideGapPx) - (bounds.left + marginPx);

    const bool canPlaceRight = spaceRightPx >= minSideWidthPx;
    const bool canPlaceLeft  = spaceLeftPx  >= minSideWidthPx;
    if (!canPlaceRight && !canPlaceLeft) {
        return computePopupPlacement(regionRect, monitorRect, workRect, isFullscreenApp, dpi,
                                     cardWidthDip, minHeightDip, maxHeightDip, initialContentHeightDip);
    }

    const bool chooseRight = (spaceRightPx >= desiredCardWidthPx) ||
                             (canPlaceRight && (!canPlaceLeft || spaceRightPx >= spaceLeftPx));
    const int availSidePx = chooseRight ? spaceRightPx : spaceLeftPx;
    const int actualWidthPx = std::min(desiredCardWidthPx, availSidePx);
    const float actualWidthDip = static_cast<float>(actualWidthPx) / scale;

    PopupPlacement p;
    p.dpiScale = scale;
    p.cardWidthDip = actualWidthDip;
    p.shadowPadDip = 20.0f;

    float availMonHDip = std::max(minHeightDip, static_cast<float>(bounds.height() - marginPx * 2) / scale);
    // Paragraph translations benefit from generous vertical reading height alongside the original block.
    float dynamicExpandCapDip = std::min(availMonHDip, std::max(maxHeightDip, std::min(800.0f, availMonHDip * 0.78f)));
    float initialCapDip = std::min(dynamicExpandCapDip, availMonHDip);
    p.initialHeightDip = std::max(minHeightDip, std::min(initialCapDip, initialContentHeightDip));

    p.cardLeftPx = chooseRight
        ? (regionRect.right + sideGapPx)
        : (regionRect.left - sideGapPx - actualWidthPx);
    p.cardLeftPx = std::clamp(p.cardLeftPx, bounds.left + marginPx,
                              std::max(bounds.left + marginPx, bounds.right - marginPx - actualWidthPx));

    const int initHPx = static_cast<int>(std::round(p.initialHeightDip * scale));
    const int alignedTop = std::clamp(regionRect.top, bounds.top + marginPx,
                                      std::max(bounds.top + marginPx, bounds.bottom - marginPx - initHPx));
    const float roomDownDip = static_cast<float>((bounds.bottom - marginPx) - alignedTop) / scale;

    const int alignedBot = std::clamp(regionRect.bottom, bounds.top + marginPx + initHPx, bounds.bottom - marginPx);
    const float roomUpDip = static_cast<float>(alignedBot - (bounds.top + marginPx)) / scale;

    const int padPx = static_cast<int>(std::ceil(p.shadowPadDip * scale));
    const float minComfortableDownDip = std::max(p.initialHeightDip, std::min(320.0f, availMonHDip * 0.42f));

    if (roomDownDip >= minComfortableDownDip || roomDownDip >= roomUpDip) {
        p.placedBelow = true;
        p.cardTopPx = alignedTop;
        p.anchorBottomPx = p.cardTopPx + initHPx;
        p.maxExpandHeightDip = std::max(p.initialHeightDip, std::min(dynamicExpandCapDip, roomDownDip));
        p.surfaceLeftPx = p.cardLeftPx - padPx;
        p.surfaceTopPx = p.cardTopPx - padPx;
        p.surfaceWidthPx = actualWidthPx + padPx * 2;
        p.surfaceHeightPx = static_cast<int>(std::ceil(p.maxExpandHeightDip * scale)) + padPx * 2;
    } else {
        p.placedBelow = false;
        p.anchorBottomPx = alignedBot;
        p.cardTopPx = p.anchorBottomPx - initHPx;
        p.maxExpandHeightDip = std::max(p.initialHeightDip, std::min(dynamicExpandCapDip, roomUpDip));
        const int maxExpPx = static_cast<int>(std::ceil(p.maxExpandHeightDip * scale));
        p.surfaceLeftPx = p.cardLeftPx - padPx;
        p.surfaceTopPx = p.anchorBottomPx - maxExpPx - padPx;
        p.surfaceWidthPx = actualWidthPx + padPx * 2;
        p.surfaceHeightPx = maxExpPx + padPx * 2;
    }

    return p;
}

OnlineTransitionDecision decideOnlineTransition(const PopupPlacement& placement,
                                                float currentCardHeightDip,
                                                float totalContentHeightDip) {
    OnlineTransitionDecision d;
    if (totalContentHeightDip <= currentCardHeightDip + 0.5f) {
        d.shouldAnimateExpand = false;
        d.targetHeightDip = currentCardHeightDip;
        d.maxScrollDip = 0.0f;
        return d;
    }

    // Always expand directly up to the position-computed reasonable maxExpandHeightDip
    // so the model response is immediately readable, and scroll cleanly if content exceeds it.
    float desiredH = std::min(totalContentHeightDip, placement.maxExpandHeightDip);
    if (desiredH > currentCardHeightDip + 0.5f) {
        d.shouldAnimateExpand = true;
        d.targetHeightDip = desiredH;
    } else {
        d.shouldAnimateExpand = false;
        d.targetHeightDip = currentCardHeightDip;
    }
    d.maxScrollDip = std::max(0.0f, totalContentHeightDip - d.targetHeightDip);
    return d;
}

} // namespace hoverdict
