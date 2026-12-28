#pragma once

#include "audio/audio_codec.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <vector>

namespace hoverdict {

struct VadChunkConfig {
    // 20 ms frame size at 16 kHz = 320 samples
    size_t frameSamples = (kCaptionSampleRate * 20) / 1000;
    // Lookback pre-roll kept before speech onset so leading consonants (p/t/k/s) never clip
    size_t preRollFrames = 9;         // 180 ms
    // Consecutive voice frames required to trigger speech state (rejects transient clicks/pings)
    size_t onsetSpeechFrames = 4;     // 80 ms
    // Minimum active voiced frames required to emit (rejects coughs/clicks while preserving short "Yes"/"好" confirmations)
    size_t minActiveVoiceFrames = 8;  // 160 ms of clear voiced speech
    // Fast lead-in threshold for the first phrase after silence so streaming captions appear rapidly
    size_t leadInMinTotalFrames = 36; // 0.72 s
    size_t leadInSilenceFrames = 8;   // 160 ms micro-pause
    // Responsive phrase step once utterance reaches `clauseMinTotalFrames`
    size_t clauseMinTotalFrames = 50; // 1.00 s
    size_t clauseSilenceFrames = 10;  // 200 ms comma/breath pause
    // Full sentence stop threshold for shorter utterances (e.g. "Yes." / "好。")
    size_t shortMinTotalFrames = 14;  // 0.28 s
    size_t fullStopSilenceFrames = 22;// 440 ms full sentence pause
    // Continuous non-stop fast talker window: prefer natural breath pauses up to ~3.6-4.8s
    // before falling back to lowest-energy syllable valley cuts.
    size_t softMaxFrames = 180;       // 3.60 s
    size_t hardMaxFrames = 240;       // 4.80 s
    // Overlap frames carried into continuation chunk after a mid-speech valley cut
    size_t overlapFrames = 8;         // 160 ms
};

struct SpeechAudioChunk {
    std::vector<int16_t> pcm16Mono;
    uint32_t sampleRate = kCaptionSampleRate;
    bool isContinuation = false;        // True when continuing an incomplete utterance across a pause or valley cut
    bool endedWithFullPause = false;    // True when followed by >= 440ms sentence-ending silence
    bool isFullUtteranceWindow = false; // True when `pcm16Mono` contains the full accumulated utterance so far
    float avgRms = 0.0f;
    size_t leadingOverlapSamples = 0;   // Exact duplicated pre-cut samples carried from a mid-speech valley cut
};

// Shared two-tier deterministic voice-band + ZCR + adaptive noise-floor frame classifier.
// Rejects silence, sub-audible hiss, 50/60 Hz hum, and broadband clicks in <0.05 ms per 20 ms frame.
struct VoiceBandFrameDetector {
    float hpPrevIn = 0.0f;
    float hpPrevOut = 0.0f;
    float lpPrevOut = 0.0f;
    float noiseFloorRms = 0.0014f;

    void reset();
    bool classifyFrame(const int16_t* frame, size_t n, bool inSpeech, float& outRms);
};

// Pure C++17 deterministic two-tier Voice Activity Detector + Responsive Phrase Chunker.
// Rejects silence, sub-audible background noise, and transient clicks locally (<0.05ms per 20ms frame).
class VadClauseChunker {
public:
    using ChunkEmitFn = std::function<void(SpeechAudioChunk&& chunk)>;

    explicit VadClauseChunker(VadChunkConfig cfg = {});

    void reset();
    void feedPcm16(const int16_t* samples, size_t count, const ChunkEmitFn& onChunk);
    void flush(const ChunkEmitFn& onChunk);

    bool isInSpeech() const { return inSpeech_; }
    float noiseFloorRms() const { return detector_.noiseFloorRms; }

private:
    struct FrameMeta {
        std::vector<int16_t> samples;
        float rms = 0.0f;
        bool isVoice = false;
        bool emittedInPrevChunk = false;
    };

    bool classifyFrameVoice(const int16_t* frame, size_t n, float& outRms);
    void processSingleFrame(const int16_t* frame, const ChunkEmitFn& onChunk);
    void emitBufferedRange(size_t frameCountToEmit,
                           size_t overlapKeepFrames,
                           bool nextContinuation,
                           bool endedFullPause,
                           const ChunkEmitFn& onChunk);

    VadChunkConfig cfg_;
    std::vector<int16_t> partialFrame_;
    std::deque<FrameMeta> preRoll_;
    std::vector<FrameMeta> activeFrames_;

    VoiceBandFrameDetector detector_;
    bool inSpeech_ = false;
    bool nextIsContinuation_ = false;
    bool fastLeadInReady_ = true;
    size_t nextLeadingOverlapSamples_ = 0;
    size_t idleSilenceFrames_ = 150;
    size_t consecutiveVoice_ = 0;
    size_t consecutiveSilence_ = 0;
    size_t activeVoiceCount_ = 0;
};

} // namespace hoverdict
