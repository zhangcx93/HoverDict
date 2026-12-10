#pragma once

#include "ocr/sentence_extractor.h"

namespace hoverdict {

// Tier-0 native macOS Accessibility fast-path (<5ms):
// Queries AXUIElementCopyElementAtPosition + kAXRangeForPositionParameterizedAttribute +
// kAXBoundsForRangeParameterizedAttribute to retrieve the exact word, containing sentence,
// and crisp glyph-run screen bounds directly from AppKit, WebKit/Safari, Chromium, Notes,
// Mail, Xcode, Preview, and HoverDict's own windows.
// Returns an empty OcrHit (found == false) whenever Accessibility is not granted or the
// target element does not expose verified word bounds, seamlessly falling back to Vision OCR.
OcrHit tryAxWordPickupAtPoint(int cursorX,
                              int cursorY,
                              const WordExistsFn& isKnownWord,
                              const OcrPickupOptions& opts);

} // namespace hoverdict
