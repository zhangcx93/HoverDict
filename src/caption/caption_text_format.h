#pragma once

#include <cstdint>
#include <string>

namespace hoverdict {

// Strips non-speech wire/model protocol artifacts from raw Stage-1 ASR transcripts:
// empty brace tokens `{}`, speaker-diarization tags (`spk:0`, `spk:0spk:1`), and un-fenced
// Markdown reasoning-outline lines (`^\s*[*+-]\s+\*\*`).
std::string stripWireProtocolArtifacts(const std::string& rawLine);

// Strips lightweight inline Markdown formatting (**bold**, __bold__, `code`, ~~strike~~, [label](url))
// into plain subtitle text while preserving normal currency ($100), shell/code variables ($foo),
// file paths (\to\file), headings/numbers (# 1, > 50%), and math symbols (C* algebra).
// When `streamingPartial` is true, unclosed trailing Markdown delimiters (`**`, `` ` ``, `~~`) are
// cleanly suppressed so raw markup never flickers mid-stream.
std::string normalizeCaptionRichText(const std::string& raw, bool streamingPartial = false);

// Applies boundary-safe glossary `(ASR:wrong)` homophone repairs (`canonical(ASR:wrong1/wrong2)=trans`)
// to source transcripts so OriginalOnly, native-same-lang, and single-line translations show clean terms.
std::string applyGlossaryAsrTrapRepairs(const std::string& text, const std::string& glossary);

// Protects multi-frame-converged streaming ASR text against two known `gemini-transcribe-live-1` FINAL regressions:
// 1) Cross-script unsolicited translation on FINAL (e.g. 12 frames of pure CJK overwritten by broken Spanish);
// 2) Anchored interior CJK syllable collapse on FINAL (e.g. "我来西班牙 26 年了" -> "我来西卖26年了"),
//    while preserving all equal-length or expanding FINAL refinements ("而如蓦然间" -> "耳濡目染间", "+儿").
std::string stabilizeFinalAgainstConvergedInterim(const std::string& settledInterim,
                                                  const std::string& finalText,
                                                  uint32_t interimFrames);

// Returns true when `nextText` arriving after `ACTIVITY_END` is genuinely a brand-new utterance
// rather than a refinement/leading-word repair of `prevInterim` (checks substring, prefix, and 3-gram overlap).
bool isDisjointPostActivityUtterance(const std::string& prevInterim, const std::string& nextText);

// Returns true when `candidateText` is genuinely an unrelated/disjoint rewrite of `priorText`
// (script-adaptive n-gram survival across the full turn, rather than a brittle leading-prefix check,
// so opening-word repairs and boundary spelling edits on long multi-split turns never trigger false rollbacks).
bool isUnrelatedTurnRewrite(const std::string& priorText, const std::string& candidateText);

// Returns true when `s` ends with sentence-terminal punctuation (`.`, `?`, `!`, `。`, `？`, `！`, etc.,
// ignoring trailing closing quotes/brackets and excluding ellipses `..`).
bool endsWithSentenceTerminalPunct(const std::string& s);

} // namespace hoverdict
