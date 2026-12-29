#pragma once

#include "common/types.h"

namespace hoverdict {

// Isolates bright/colored outlined game subtitle & HUD glyphs (e.g. white, gold, cyan, or green text
// bordered by a 1-4 px dark outline or drop-shadow over noisy/bright 3D scenes) into a clean 1x
// dark-ink-on-white `CapturedImage` strip centered on `(img.cursorX, img.cursorY)`.
// Returns true ONLY when a genuine outlined-glyph signal is detected near the cursor, keeping
// normal non-outlined scenes fast (<0.3 ms) without extra OCR passes.
bool tryBuildOutlinedSubtitleStrip(const CapturedImage& img, CapturedImage& outStrip);

} // namespace hoverdict
