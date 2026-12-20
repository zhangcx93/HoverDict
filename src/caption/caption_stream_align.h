#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict {

struct CaptionMatchToken {
    std::string norm;
    size_t startByte = 0;
    size_t endByte = 0;
};

// Unicode-case-folded, punctuation-free comparison key across all writing systems
// (folds accented Latin, Turkish, Cyrillic, and Greek via toLowerCodepoint; preserves CJK/Hangul/Kana/digits).
std::string normalizeCaptionCompareKey(const std::string& s);

bool hasCaptionSpokenToken(const std::string& s);

// Codepoint-aware fuzzy word equality (requires >= 4 Unicode codepoints, matching initial codepoint,
// and <= 1 codepoint edit distance — immune to 2-letter 4-byte UTF-8 Cyrillic/Greek/Arabic false collisions).
bool areCaptionWordsFuzzyEchoEqual(const std::string& a, const std::string& b);

// Unified normalized token stream: one token per word for spaced scripts and one token per grapheme
// for unspaced scripts, using full Unicode case-folding.
std::vector<CaptionMatchToken> extractCaptionMatchTokens(const std::string& s);

// Splits a model transcript strictly on explicit model signals:
// - model-emitted `\n` line breaks (e.g. Omni/LLM subtitle breaks), and
// - universal sentence-ending punctuation (. ? ! 。 ？ ！ ؟ ۔ ।)
// while preserving decimal numbers, ellipses, closing quotes/brackets, and common abbreviations (Dr., U.S., p.m.).
// Never applies word-count or comma-chopping heuristics.
std::vector<std::string> splitCaptionSentences(const std::string& text);

} // namespace hoverdict
