#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace hoverdict {

struct BailianWordSpan {
    std::string text;
    bool fixed = false;
};

struct InterimStabilizerResult {
    bool changed = false;
    std::string emittedText;
    std::string stablePrefix;
};

// Pure protocol-level streaming ASR hypothesis stabilizer (distinct-frame Local Agreement).
// Language-agnostic and content-blind: filters speculative 1-frame hallucinations, wrong-script
// onset guesses, BPE splices, and mid-sentence backtrack flicker using only cross-frame
// punctuation-insensitive token agreement, warmup dwell, and authoritative server-fixed prefixes.
class RealtimeInterimStabilizer {
public:
    void reset();

    // Gemini Live (`interimInputTranscription`) & generic full-hypothesis streams:
    // Punctuation-insensitive distinct-frame LocalAgreement-2 with tail-only revision guard
    // (`maxTailRev = 2`), optional warmup-only identical-heartbeat dwell confirmation
    // (`!hasEmitted && textHist_.size() == 1 && nowMs >= firstSameKeyMs_ + warmupDwellMs`),
    // and monotonic forward emission.
    InterimStabilizerResult feedText(const std::string& rawText,
                                     size_t nAgree = 2,
                                     size_t maxTailRev = 2,
                                     uint64_t nowMs = 0,
                                     uint64_t warmupDwellMs = 400);

    // Streams that also provide an authoritative server-stabilized prefix (e.g., Bailian
    // `qwen3-asr-flash-realtime` `text` + speculative `stash`): coalesces rapid micro-burst
    // frames (`< cycleCoalesceMs` apart) into one decode cycle, applies onset guard (`>= 2`
    // units or `>= 4` codepoints), and never lags behind or shrinks below `serverStablePrefix`.
    InterimStabilizerResult feedTextWithStablePrefix(const std::string& rawFullText,
                                                     const std::string& serverStablePrefix,
                                                     size_t nAgree = 2,
                                                     size_t maxTailRev = 2,
                                                     uint64_t nowMs = 0,
                                                     uint64_t cycleCoalesceMs = 45);

    // Bailian `/api-ws/v1/inference` (`qwen-audio-3.1-asr-flash-streaming`):
    // Pure-protocol punctuation-insensitive token-unit LocalAgreement-2 across the entire sentence:
    // - Onset: LA-2 when `>= 2` units or `>= 4` UTF-8 codepoints agree (else LA-3), plus 400ms
    //   warmup-only dwell on quiet 1-frame utterances confirmed by server heartbeat/repeat.
    // - Post-onset: uniform LA-2 with pure-protocol `words[]` BPE span-multiplicity guard (`>= 6`
    //   unfixed subword pieces merged into 1 token -> LA-3) and non-shrinking `words[].fixed` floor.
    InterimStabilizerResult feedBailianWords(const std::string& rawText,
                                             const std::vector<BailianWordSpan>& words,
                                             uint64_t nowMs = 0,
                                             uint64_t warmupDwellMs = 400);

    // Confirms a single steady warmup utterance after `warmupDwellMs` when Bailian emits a silence heartbeat.
    InterimStabilizerResult onBailianHeartbeat(uint64_t nowMs, uint64_t warmupDwellMs = 400);

    const std::string& emitted() const { return emitted_; }
    bool hasEmitted() const { return !emitted_.empty(); }

    struct TokenUnit {
        std::string key;
        size_t startByte = 0;
        size_t endByte = 0;       // End of spoken token bytes (excluding trailing punctuation)
        size_t endWithPunct = 0;  // End including immediately attached closing/clause/terminal punct
        bool followedByPunct = false;
        bool isUnspaced = false;
    };

    static std::vector<TokenUnit> tokenizeSpokenUnits(const std::string& s);

private:
    struct TextHistEntry {
        std::string normKey;
        std::vector<TokenUnit> units;
    };

    static size_t lcpTokenUnits(const std::vector<TokenUnit>& a,
                                const std::vector<TokenUnit>& b);
    static std::string extractPrefixMatchingWords(const std::string& rawText,
                                                  const std::vector<BailianWordSpan>& words,
                                                  size_t count);

    std::deque<TextHistEntry> textHist_;
    std::string firstRawText_;
    std::string emitted_;
    std::string emittedNorm_;
    std::vector<TokenUnit> emittedUnits_;
    uint64_t firstSameKeyMs_ = 0;
    uint64_t lastFrameMs_ = 0;
};

// Pure protocol-level per-socket finalized-tail bleed suppressor (`B6`).
// Tracks a ring buffer of the last `kMaxFinals = 5` finalized turns on the SAME WebSocket
// connection (reset on fresh socket / rollover) and strips verbatim trailing-suffix, near-tail,
// or lag-1 clause-replay carryover from incoming `interimInputTranscription` BEFORE stabilization.
class RealtimeTailBleedFilter {
public:
    void reset();
    void recordFinalTurn(const std::string& cleanFinal);
    std::string stripInterimBleed(const std::string& rawInterim) const;

private:
    struct FinalEntry {
        std::vector<RealtimeInterimStabilizer::TokenUnit> units;
        bool isUnspacedCjk = false;
        bool endsClosed = false;
    };

    static constexpr size_t kMaxFinals = 5;
    std::deque<FinalEntry> finals_;
};

} // namespace hoverdict
