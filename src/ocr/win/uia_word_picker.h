#pragma once

#include "common/types.h"
#include "ocr/sentence_extractor.h"

#include <cstdint>

namespace hoverdict {

// Fast (<2-15ms) zero-mistake selectable text pickup on Windows using UI Automation TextPattern
// (Chrome, Edge, Firefox, Electron, VS Code, RichEdit, Word, WPF/WinUI) with classic Win32 Edit fallback.
// Returns an empty OcrHit (`found = false`) for non-selectable surfaces, images, canvas, games, or blank margins.
OcrHit tryUiaWordPickupAtPoint(int cursorX,
                               int cursorY,
                               uint32_t dpi,
                               const WordExistsFn& isKnownWord,
                               const OcrPickupOptions& opts = {},
                               uintptr_t expectedRootHwnd = 0);

} // namespace hoverdict
