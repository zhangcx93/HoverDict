#pragma once

#include "common/types.h"
#include "ui/word_highlight_core.h"

namespace hoverdict {
namespace platform {

struct CursorDisplayInfo {
    PointI cursor{};
    uint32_t dpi = 96;
    RectI monitorRect{};
    RectI workRect{};
};

// Queries current cursor coordinates and the monitor bounds/DPI containing the cursor.
CursorDisplayInfo getCursorDisplayInfo();

// Queries effective DPI at a given screen coordinate.
uint32_t getDpiAtPoint(PointI pt);

// Captures platform structural window anchor metadata alongside a highlighted word.
WordHighlightAnchor captureWordHighlightAnchor(const CapturedImage& capInfo, const RectI& wordRect);

} // namespace platform
} // namespace hoverdict
