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
    // Minimum active voiced frames required to emit (rejects coughs/clicks while preserving short phrases)
    size_t minActiveVoiceFrames = 13; // 260 ms of clear voiced speech
    // Fast lead-in threshold for the first phrase after silence so streaming captions appear rapidly
    size_t leadInMinTotalFrames = 36; // 0.72 s
    size_t leadInSilenceFrames = 8;   // 160 ms micro-pause
    // Responsive phrase step once utterance reaches `clauseMinTotalFrames`
    size_t clauseMinTotalFrames = 50; // 1.00 s
    size_t clauseSilenceFrames = 10;  // 200 ms comma/breath pause
    // Full sentence stop threshold for shorter utterances (e.g. "Yes, exactly.")
    size_t shortMinTotalFrames = 20;  // 0.40 s
    size_t fullStopSilenceFrames = 22;// 440 ms full sentence pause
    // Continuous non-stop fast talker window: cut at cleanest syllable valley every ~1.4-1.85s
    // so fallback/local live captions stream smoothly without falling behind.
    size_t softMaxFrames = 70;        // 1.40 s
    size_t hardMaxFrames = 92;        // 1.84 s
    // Overlap frames carried into continuation chunk after a mid-speech valley cut
    size_t overlapFrames = 8;         // 160 ms
};

struct SpeechAudioChunk {
    std::vector<int16_t> pcm16Mono;
    uint32_t sampleRate = kCaptionSampleRate;
    bool isContinuation = false;        // True when continuing an incomplete utterance across a pause or valley cut
    bool endedWithFullPause = false;    // True when followed by >= 440ms sentence-ending silence
    float avgRms = 0.0f;
    size_t leadingOverlapSamples = 0;   // Exact duplicated pre-cut samples carried from a mid-speech valley cut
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
    float noiseFloorRms() const { return noiseFloorRms_; }

private:
    struct FrameMeta {
        std::vector<int16_t> samples;
        float rms = 0.0f;
        bool isVoice = false;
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

    float hpPrevIn_ = 0.0f;
    float hpPrevOut_ = 0.0f;
    float lpPrevOut_ = 0.0f;

    float noiseFloorRms_ = 0.0022f;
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
