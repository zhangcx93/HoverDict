#pragma once

#include <string>

namespace hoverdict {

// Strips lightweight inline Markdown formatting (**bold**, __bold__, `code`, ~~strike~~, [label](url))
// into plain subtitle text while preserving normal currency ($100), shell/code variables ($foo),
// file paths (\to\file), headings/numbers (# 1, > 50%), and math symbols (C* algebra).
// When `streamingPartial` is true, unclosed trailing Markdown delimiters (`**`, `` ` ``, `~~`) are
// cleanly suppressed so raw markup never flickers mid-stream.
std::string normalizeCaptionRichText(const std::string& raw, bool streamingPartial = false);

// Applies boundary-safe glossary `(ASR:wrong)` homophone repairs (`canonical(ASR:wrong1/wrong2)=trans`)
// to source transcripts so OriginalOnly, native-same-lang, and single-line translations show clean terms.
std::string applyGlossaryAsrTrapRepairs(const std::string& text, const std::string& glossary);

} // namespace hoverdict
