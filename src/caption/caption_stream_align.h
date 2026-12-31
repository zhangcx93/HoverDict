#pragma once

#include "caption/caption_types.h"

#include <string>
#include <vector>

namespace hoverdict {

// Unicode-case-folded, punctuation-free comparison key across all writing systems
// (folds accented Latin, Turkish, Cyrillic, and Greek via toLowerCodepoint; preserves CJK/Hangul/Kana/digits).
std::string normalizeCaptionCompareKey(const std::string& s);

bool hasCaptionSpokenToken(const std::string& s);

// Returns true when `s` is dominated by unspaced CJK scripts (Han ideographs + Japanese Kana).
// Explicitly EXCLUDES Korean Hangul, which IS a space-separated script.
bool isUnspacedCjkUtf8(const std::string& s);

// Splits a model transcript strictly on explicit newline breaks (`\n`) and universal sentence-ending
// punctuation (. ? ! 。 ？ ！ ؟ ۔ ।), preserving decimals (e.g. 3.14), ellipses (...), and closing quotes.
std::vector<std::string> splitCaptionSentences(const std::string& text);

} // namespace hoverdict
