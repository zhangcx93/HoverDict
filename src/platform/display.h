#pragma once

#include "common/types.h"
#include "ui/word_highlight_core.h"

namespace hoverdict {
namespace platform {

struct CursorDisplayInfo {
    PointI cursor{};
    uint32_t dpi = 96;
    float backingScale = 1.0f;
    uint32_t displayId = 0; // Platform display identifier (CGDirectDisplayID on macOS)
    RectI monitorRect{};
    RectI workRect{};
};

// Refreshes cached display geometry/visible-work-area on the UI thread (called at startup & on display changes).
void refreshDisplayCache();

// Queries current cursor coordinates and the monitor bounds/DPI containing the cursor.
CursorDisplayInfo getCursorDisplayInfo();

// Queries monitor bounds/DPI/backing scale containing the given screen point.
CursorDisplayInfo getDisplayInfoAtPoint(PointI pt);

// Queries effective DPI at a given screen coordinate.
uint32_t getDpiAtPoint(PointI pt);

// Captures platform structural window anchor metadata alongside a highlighted word.
WordHighlightAnchor captureWordHighlightAnchor(const CapturedImage& capInfo, const RectI& wordRect);

} // namespace platform
} // namespace hoverdict
