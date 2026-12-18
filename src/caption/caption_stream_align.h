#pragma once

#include <cstddef>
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

// Unified normalized token stream: one token per word for spaced scripts and one token per codepoint
// for CJK/Kana/Hangul, using full Unicode case-folding.
std::vector<CaptionMatchToken> extractCaptionMatchTokens(const std::string& s);

std::vector<std::string> extractCaptionAnchorTokenNorms(const std::string& s);

// Strips high-confidence leaked acoustic overlap tail from `prevFinal` at the start of `interim`.
std::string stripPreviousTurnTailEcho(const std::string& interim, const std::string& prevFinal);

// Advances a byte cursor past all already-committed immutable sentences/clauses in the current turn.
// Preserves matched prefix anchors `0..k-1` and resyncs/advances past heavily rewritten trailing anchors
// so committed monologue rows are NEVER re-emitted as duplicates.
// Returns false only when `text` is a completely disjoint turn reset matching zero committed anchors.
bool stripCommittedTurnAnchors(const std::string& text,
                               const std::vector<const std::vector<std::string>*>& anchorList,
                               std::string& outRemaining);

// Peels a linguistically natural leading clause off an overly long unpunctuated run-on tail
// (respecting comma/clause punctuation, conjunctions, dangling articles/particles, and Korean word spaces).
bool tryPeelLongRunOnClause(const std::string& tail, std::string& outHead, std::string& outRest);

// Applies bounded run-on clause peeling to `sentences` (either on `sentences.back()` during live interim
// streaming, or across any `>= hardMax` unpunctuated sentences on final commit).
void peelRunOnCaptionClauses(std::vector<std::string>& sentences,
                             bool hardMaxOnly = false,
                             size_t maxPeels = 4);

} // namespace hoverdict
