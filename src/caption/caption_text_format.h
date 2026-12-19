#pragma once

#include <string>

namespace hoverdict {

// Converts inline/display LaTeX math (e.g. $\pi r^2$, \frac{\pi}{\sqrt{12}}, x_i, 10^{-3})
// and Markdown formatting (**bold**, *italic*, `code`, ~~strike~~, [label](url), # headings)
// into clean plain Unicode subtitle text while safely preserving normal currency ($100, $5 to $10),
// snake_case identifiers, Windows file paths, and spaced arithmetic (2 * 3).
// When `streamingPartial` is true, incomplete trailing LaTeX/Markdown delimiters (e.g. trailing `$`,
// `$\p`, `**`, or `` ` ``) are cleanly suppressed so raw markup never flickers mid-stream.
std::string normalizeCaptionRichText(const std::string& raw, bool streamingPartial = false);

// Deterministically applies high-confidence phonetic ASR-trap repairs recorded by the background
// context reasoner in structured glossary format (`canonical(ASR:misheard)=translation`).
// Respects strict ASCII word boundaries for Latin terms and leading-word boundaries for Hangul/CJK
// so unrelated words are never corrupted. Returns `text` unchanged in O(1) when no `(ASR:...)` traps exist.
std::string applyGlossaryAsrTrapRepairs(const std::string& text, const std::string& glossary);

} // namespace hoverdict
