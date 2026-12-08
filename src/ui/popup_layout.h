#pragma once

#include "common/types.h"

namespace hoverdict {

struct PopupPlacement {
    // Initial visible card position in physical screen coordinates
    int cardLeftPx = 0;
    int cardTopPx = 0;
    int anchorBottomPx = 0; // Fixed bottom edge when placed above cursor (e.g. game subtitles!)

    // Logical DIP sizing
    float cardWidthDip = 396.0f;
    float initialHeightDip = 120.0f;
    float maxExpandHeightDip = 520.0f; // Dynamically computed from window position & monitor bounds
    float shadowPadDip = 20.0f;
    float dpiScale = 1.0f;
    bool placedBelow = true;

    // Fixed HWND surface rect in physical pixels (never resized during smooth expansion!)
    int surfaceLeftPx = 0;
    int surfaceTopPx = 0;
    int surfaceWidthPx = 0;
    int surfaceHeightPx = 0;
};

struct OnlineTransitionDecision {
    bool shouldAnimateExpand = false;
    float targetHeightDip = 0.0f;
    float maxScrollDip = 0.0f;
};

// Computes optimal popup placement near `wordRect` (keeping the hovered word uncovered)
// and computes a dynamic, position-aware `maxExpandHeightDip` based on available screen room
// (downward when placed below, upward when placed above near bottom of screen), plus fixed
// pre-allocated layered surface bounds so smooth expansion never triggers an HWND resize.
PopupPlacement computePopupPlacement(const RectI& wordRect,
                                     const RectI& monitorRect,
                                     const RectI& workRect,
                                     bool isFullscreenApp,
                                     uint32_t dpi,
                                     float cardWidthDip,
                                     float minHeightDip,
                                     float maxHeightDip,
                                     float offlineContentHeightDip);

// Computes side-by-side popup placement beside a drawn paragraph box (`regionRect`):
// prefers RIGHT of the box (aligned to its top), then LEFT if right is cramped, and falls back
// to below/above (`computePopupPlacement`) only when the box spans almost the entire screen width.
PopupPlacement computeSidePopupPlacement(const RectI& regionRect,
                                         const RectI& monitorRect,
                                         const RectI& workRect,
                                         bool isFullscreenApp,
                                         uint32_t dpi,
                                         float cardWidthDip,
                                         float minHeightDip,
                                         float maxHeightDip,
                                         float initialContentHeightDip);

// Directly expands the card smoothly up to the position-computed reasonable maxExpandHeightDip
// so model output is best readable, and enables smooth scrolling for any content beyond that.
OnlineTransitionDecision decideOnlineTransition(const PopupPlacement& placement,
                                                float currentCardHeightDip,
                                                float totalContentHeightDip);

// Smooth cubic ease-out curve for height expansion animation.
inline float easeOutCubic(float t) {
    if (t <= 0.0f) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    float inv = 1.0f - t;
    return 1.0f - inv * inv * inv;
}

} // namespace hoverdict
