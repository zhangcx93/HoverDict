#pragma once

#include "common/types.h"
#include <functional>
#include <string>
#include <vector>

namespace hoverdict {

using WordExistsFn = std::function<bool(const std::string&)>;

// Returns true if a raw OCR token looks like garbled mojibake (e.g. en-US OCR misreading CJK
// glyphs as mixed accented Latin, digits, and random symbols like "fN3AÅ-}äYyf+Z").
bool looksLikeMojibakeToken(const std::string& rawToken);

// Returns true if an OCR text snippet / sentence shows mojibake or shattered single-letter noise.
bool looksLikeGarbledOcrText(const std::string& text);

// Returns true if an OCR line looks garbled or shattered by a mismatched OCR language model.
bool isGarbledOcrLine(const OcrLineBox& line);

// Merges adjacent ASCII word fragments falsely split by a CJK OCR engine across tiny kerning gaps
// (e.g. "G" + "PT" -> "GPT", "transl" + "ation" -> "translation").
void mergeTightSplitAsciiWords(std::vector<OcrLineBox>& lines,
                               const WordExistsFn& isKnownWord = nullptr);

// Chooses the better hit between primary English OCR and secondary CJK OCR passes.
OcrHit chooseBetterOcrHit(const OcrHit& primaryHit,
                          const OcrHit& secondaryHit,
                          const WordExistsFn& isKnownWord = nullptr);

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
