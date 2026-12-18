#pragma once

#include "common/types.h"
#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace hoverdict {

using WordExistsFn = std::function<bool(const std::string&)>;

struct OcrPickupOptions {
    // Prioritized reading/lookup languages (e.g. {"en"}, {"en", "zh", "tr"}).
    // Used as a soft tip for fast OCR pickup; unselected scripts do not steal neighboring
    // words and cleanly fall back to Vision LLM identification.
    std::vector<std::string> sourceLanguages = { "en" };
    // Optional cooperative cancellation flag checked between multi-language / upscale / contrast OCR passes.
    const std::atomic<bool>* cancelFlag = nullptr;
};

// Returns true if a raw OCR token looks like garbled mojibake (e.g. en-US OCR misreading CJK
// glyphs as mixed accented Latin, digits, and random symbols like "fN3AÅ-}äYyf+Z"),
// while cleanly allowing valid Turkish/European words, math equations, and code identifiers.
bool looksLikeMojibakeToken(const std::string& rawToken);

// Returns true if an OCR text snippet / sentence shows mojibake or shattered single-letter noise.
bool looksLikeGarbledOcrText(const std::string& text);

// Returns true if a kana-free CJK OCR snippet exhibits Japanese Shinjitai / mixed Simplified+Traditional
// kanji signatures indicating Japanese text misread by a Chinese-only OCR pack (needs Vision).
bool looksLikeKanaStrippedJapaneseCjk(const std::string& text);

// Returns true if an OCR line looks garbled or shattered by a mismatched OCR language model.
bool isGarbledOcrLine(const OcrLineBox& line);

// Merges adjacent Latin/Turkish word fragments falsely split by a CJK OCR engine across tiny kerning gaps
// (e.g. "G" + "PT" -> "GPT", "transl" + "ation" -> "translation").
void mergeTightSplitAsciiWords(std::vector<OcrLineBox>& lines,
                               const WordExistsFn& isKnownWord = nullptr);

// Chooses the better hit between primary and secondary OCR language passes.
OcrHit chooseBetterOcrHit(const OcrHit& primaryHit,
                          const OcrHit& secondaryHit,
                          const WordExistsFn& isKnownWord = nullptr);

// Cleans surrounding punctuation from a raw OCR word token, returning the core lookup word
// (supports English, Turkish/European accented Latin, CJK, Cyrillic, Arabic, Hangul, Kana).
std::string cleanLookupToken(const std::string& rawToken);

// Returns true when `sentence` represents a genuine sentence, clause, or code/math statement
// containing `word` — and false for isolated words, short UI buttons/labels, icon names,
// or concatenated menu/toolbar items (e.g. "Play", "Load Game", "Adobe Acrobat", "File Edit View").
// Set `checkOcrGarbled = false` when validating an LLM-generated sentence so exotic technical
// identifiers never trigger OCR-garble false positives.
bool textLooksLikeSentenceContext(const std::string& sentence,
                                  const std::string& word,
                                  bool checkOcrGarbled = true);

// Returns true when local OCR's extracted sentence shows structural signs of a broken boundary
// (unbalanced parentheses/brackets, mid-sentence front/tail chop, dangling OCR fragment like "( o.",
// or max-length clamp) so Vision / full paragraph cleanup should recover the true complete sentence.
bool hasSuspiciousOcrSentenceBoundary(const OcrHit& hit);

// Given OCR lines in physical screen coordinates and cursor location (cursorX, cursorY),
// pinpoints the hovered word (supporting prioritized multi-language scripts, CJK compound grouping,
// code/math/mixed-language sub-token splitting, and line-break hyphenated word reassembly),
// its exact bounding box, paragraph rect, and the surrounding sentence.
OcrHit extractHoveredWordAndSentence(const std::vector<OcrLineBox>& lines,
                                     int cursorX,
                                     int cursorY,
                                     uint32_t dpi = 96,
                                     const WordExistsFn& isKnownWord = nullptr,
                                     const OcrPickupOptions& opts = {});

} // namespace hoverdict
