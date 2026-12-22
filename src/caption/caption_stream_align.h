#pragma once

#include <string>
#include <vector>

namespace hoverdict {

// Unicode-case-folded, punctuation-free comparison key across all writing systems
// (folds accented Latin, Turkish, Cyrillic, and Greek via toLowerCodepoint; preserves CJK/Hangul/Kana/digits).
std::string normalizeCaptionCompareKey(const std::string& s);

bool hasCaptionSpokenToken(const std::string& s);

// Returns true when `s` is dominated by unspaced CJK scripts (Han ideographs + Japanese Kana).
// Explicitly EXCLUDES Korean Hangul, which IS a space-separated script!
bool isUnspacedCjkUtf8(const std::string& s);

// Splits a model transcript strictly on explicit newline breaks (`\n`) and universal sentence-ending
// punctuation (. ? ! 。 ？ ！ ؟ ۔ ।), preserving decimals (e.g. 3.14), ellipses (...), and closing quotes.
std::vector<std::string> splitCaptionSentences(const std::string& text);

// Verifies an ASR-reported BCP-47 language code against `targetLanguage` AND actual transcript script purity
// so code-switched sentences ("这个 feature in Python is awesome") or mis-tagged speech are never skipped!
bool captionVerifiedApiSameLanguage(const std::string& inLang,
                                    const std::string& targetLanguage,
                                    const std::string& text);

} // namespace hoverdict
