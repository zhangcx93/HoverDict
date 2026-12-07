#pragma once

#include "common/types.h"
#include <functional>
#include <string>
#include <vector>

namespace hoverdict {

using WordExistsFn = std::function<bool(const std::string&)>;

// Cleans surrounding punctuation from a raw OCR word token, returning the core lookup word.
std::string cleanLookupToken(const std::string& rawToken);

// Given OCR lines in physical screen coordinates and cursor location (cursorX, cursorY),
// pinpoints the hovered word (including reassembling line-break hyphenated words like
// "repre-\nsentations" -> "representations"), its exact bounding box, paragraph rect,
// and the surrounding sentence.
OcrHit extractHoveredWordAndSentence(const std::vector<OcrLineBox>& lines,
                                     int cursorX,
                                     int cursorY,
                                     uint32_t dpi = 96,
                                     const WordExistsFn& isKnownWord = nullptr);

} // namespace hoverdict
