#pragma once

#include "caption/caption_types.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict {

struct ParsedCaptionTurn {
    std::string original;
    std::string translation;
    bool sawStructuredTag = false;
    bool explicitSameLanguage = false; // True only when T: explicitly marked [SAME]/empty in translating mode
    bool explicitlyEmpty = false;      // e.g. "[SILENCE]" / empty O: on non-speech noise
};

struct PreparedCaptionTurn {
    uint64_t targetSegmentId = 0;
    bool extendingExistingSegment = false;
    std::string activeOriginalPrefix;
    std::string activeTranslationPrefix;
    std::string rollingContextBlock;
    std::string asrContinuationPrompt;
};

// Strips non-speech wire/model protocol artifacts from raw Stage-1 ASR transcripts:
// empty brace tokens `{}`, speaker-diarization tags (`spk:0`, `spk:0spk:1`), and un-fenced
// Markdown reasoning-outline lines (`^\s*[*+-]\s+\*\*`).
std::string stripWireProtocolArtifacts(const std::string& rawLine);

// Strips lightweight inline Markdown formatting (**bold**, __bold__, `code`, ~~strike~~, [label](url))
// into plain subtitle text while preserving normal currency ($100), shell/code variables ($foo),
// file paths (\to\file), headings/numbers (# 1, > 50%), and math symbols (C* algebra).
std::string normalizeCaptionRichText(const std::string& raw, bool streamingPartial = false);

// Returns true when `nextText` arriving after `ACTIVITY_END` is genuinely a brand-new utterance
// rather than a refinement/leading-word repair of `prevInterim` (checks substring, prefix, and 3-gram overlap).
bool isDisjointPostActivityUtterance(const std::string& prevInterim, const std::string& nextText);

// Returns true when `s` ends with sentence-terminal punctuation (`.`, `?`, `!`, `。`, `？`, `！`, etc.,
// ignoring trailing closing quotes/brackets and excluding ellipses `..`).
bool endsWithSentenceTerminalPunct(const std::string& s);

// Cleans raw ASR / Audio-LLM transcript or translation output: strips <think>...</think>,
// basic Markdown formatting, spurious CJK BPE spaces, and explicit non-speech acoustic tags.
std::string sanitizeCaptionTranscript(std::string raw,
                                      bool streamingPartial = false,
                                      bool isTranslation = false,
                                      bool preserveNewlines = false);

// Returns true if translator output equals an explicit `[SAME]` no-translation-needed sentinel.
bool isSameLanguageCaptionSentinel(const std::string& raw);

// Cleans plain-text Dedicated-MT output (`<think>`, `[SAME]`, optional `<text>` wrapper).
std::string cleanTranslatedCaptionOutput(std::string raw, bool streamingPartial = false);

// Returns true when `raw` matches an explicit bracketed/parenthesized non-speech acoustic tag (e.g. `[music]`, `(laughter)`).
bool isExplicitAcousticNoiseTag(const std::string& raw);

// Joins `existingPrefix` and `newSlice` while deduplicating 1-5 overlapping boundary words/characters.
std::string joinOverlapDedupedTranscript(const std::string& existingPrefix, const std::string& newSlice);

// Reconciles an active-sentence extension response (handles both full-sentence auto-correction and delta-only replies).
ParsedCaptionTurn reconcileExtendedSentenceTurn(const std::string& prevOrig,
                                                const std::string& prevTrans,
                                                const ParsedCaptionTurn& incoming,
                                                bool isFinal);

// Rejects physically impossible speech rates and degenerate repetition loops on short noise clips.
bool isPlausibleSpeechForAudioDuration(const std::string& candidateOrig,
                                       const std::string& priorPrefixOrig,
                                       double clipDurationSec);

// Parses incremental or complete `O: / T:` line-protocol output from streaming SSE deltas.
ParsedCaptionTurn parseCaptionProtocolText(const std::string& rawAcc,
                                           CaptionDisplayMode mode,
                                           bool streamingPartial = false);

// Splits a finalized segment ONLY on explicit model-emitted `\n` line breaks (pairing `O:` and `T:`
// lines 1-to-1 when counts match). Never chops text heuristically on commas or character counts.
std::vector<CaptionSegment> splitModelNewlineSegments(const CaptionSegment& seg);

} // namespace hoverdict
