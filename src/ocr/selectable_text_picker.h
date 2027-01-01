#pragma once

#include "common/types.h"
#include "ocr/sentence_extractor.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace hoverdict {

// Queries the physical screen bounding rectangle of the character span `[cpStart, cpEnd)`
// inside `cps`. Returns true when `outRect` is valid and non-empty.
using QueryCpSpanBoundsFn = std::function<bool(size_t cpStart, size_t cpEnd, RectI& outRect)>;

// Optional multi-row variant returning one unioned bounding rectangle per visual Y-row
// (sorted top-to-bottom) when `[cpStart, cpEnd)` wraps across visual lines.
using QueryCpSpanRowRectsFn = std::function<bool(size_t cpStart, size_t cpEnd, std::vector<RectI>& outRowRects)>;

// Shared OS-neutral selectable-text word, line-box, and multi-line context resolver used by
// Windows UI Automation / Win32 Edit (`uia_word_picker.cpp`) and macOS Accessibility (`ax_word_picker.mm`).
OcrHit resolveSelectableTextHit(const std::vector<uint32_t>& cps,
                                size_t targetCpIdx,
                                int cursorX,
                                int cursorY,
                                uint32_t dpi,
                                const WordExistsFn& isKnownWord,
                                const OcrPickupOptions& opts,
                                const QueryCpSpanBoundsFn& queryBounds,
                                const QueryCpSpanRowRectsFn& queryRowRects = {});

// Resolves the exact OS bounding rectangle of an LLM-refined word/compound (e.g. "医" -> "お医者",
// "한국말을" -> "한국말", "thành" -> "thành phố") by unioning the contiguous OS character/word boxes
// from `lineWords` nearest `cursorX`.
RectI resolveDirectTextWordRect(const std::vector<OcrWordBox>& lineWords,
                                const std::string& targetWord,
                                int cursorX);

} // namespace hoverdict
