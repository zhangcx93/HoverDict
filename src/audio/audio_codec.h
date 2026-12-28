#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict {

constexpr uint32_t kCaptionSampleRate = 16000;

struct EncodedAudioChunk {
    std::vector<uint8_t> bytes;
    std::string mimeType;   // e.g. "audio/wav", "audio/mp3", "audio/aac"
    std::string formatTag;  // OpenAI input_audio format tag: "wav" or "mp3"
    std::string fileExt;    // Filename extension for multipart: "wav", "mp3", "aac"
};

// Stateful packet-continuous downmixer + Butterworth anti-aliased resampler to 16 kHz mono int16.
struct StreamingResampler16k {
    double srcPhase = 0.0;
    float prevMono = 0.0f;
    bool hasPrev = false;
    uint32_t filterRate = 0;
    float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f, a1 = 0.0f, a2 = 0.0f;
    float z1 = 0.0f, z2 = 0.0f;
    std::vector<float> monoScratch;
    std::vector<float> int16Scratch;

    void reset() {
        srcPhase = 0.0;
        prevMono = 0.0f;
        hasPrev = false;
        filterRate = 0;
        z1 = z2 = 0.0f;
        monoScratch.clear();
        int16Scratch.clear();
    }

    void processFloat(const float* interleaved,
                      size_t frameCount,
                      uint32_t channels,
                      uint32_t srcRate,
                      std::vector<int16_t>& appendOutMono16k);

    void processInt16(const int16_t* interleaved,
                      size_t frameCount,
                      uint32_t channels,
                      uint32_t srcRate,
                      std::vector<int16_t>& appendOutMono16k);

    void processSilence(size_t frameCount,
                        uint32_t srcRate,
                        std::vector<int16_t>& appendOutMono16k);
};

// Sample-duration-aware 1.0x real-time idle silence pacer for loopback/stream pauses.
struct IdleSilencePacer16k {
    uint64_t coveredUntilMs = 0;

    void reset(uint64_t nowMs = 0) { coveredUntilMs = nowMs; }
    void onRealSamples(uint64_t nowMs, size_t sampleCount = 0);
    size_t pollSilenceSamples(uint64_t nowMs, uint64_t idleThresholdMs = 28ULL);
};

// Stateful dual-stream 16 kHz mono FIFO mixer for AudioCaptureSource::Both (System + Microphone):
// aligns independent endpoint packet sizes/cadences (including 100 ms macOS AVAudioEngine / Bluetooth HFP buffers)
// without mid-speech zero holes or FIFO speech truncation, zero-pads whichever stream genuinely pauses, and bounds drift.
struct DualStreamAudioMixer16k {
    std::vector<int16_t> sysFifo;
    std::vector<int16_t> micFifo;
    uint64_t lastSysPushMs = 0;
    uint64_t lastMicPushMs = 0;
    uint64_t sysCoveredUntilMs = 0;
    uint64_t micCoveredUntilMs = 0;

    void reset() {
        sysFifo.clear();
        micFifo.clear();
        lastSysPushMs = 0;
        lastMicPushMs = 0;
        sysCoveredUntilMs = 0;
        micCoveredUntilMs = 0;
    }

    void pushSystem(const int16_t* samples, size_t count, uint64_t nowMs);
    void pushMic(const int16_t* samples, size_t count, uint64_t nowMs);
    void drainReady(uint64_t nowMs, bool sysActive, bool micActive, std::vector<int16_t>& outMixed);
};

// Computes normalized [0.0, 1.0] perceptual audio meter level from 16-bit PCM mono samples.
float computePcm16MeterLevel(const int16_t* samples, size_t count);

// Packet-duration-invariant exponential meter smoother so 10 ms Win32 and 50-100 ms macOS callbacks decay identically.
float smoothPcm16MeterLevel(float prevLevel, const int16_t* samples, size_t count);

// Computes linear RMS amplitude in [0.0, 1.0] from 16-bit PCM mono samples.
float computePcm16Rms(const int16_t* samples, size_t count);

// Stateless convenience wrappers (delegate to a fresh StreamingResampler16k).
void downmixAndResampleFloatTo16kMono(const float* interleaved,
                                      size_t frameCount,
                                      uint32_t channels,
                                      uint32_t srcRate,
                                      std::vector<int16_t>& outMono16k);

void downmixAndResampleInt16To16kMono(const int16_t* interleaved,
                                      size_t frameCount,
                                      uint32_t channels,
                                      uint32_t srcRate,
                                      std::vector<int16_t>& outMono16k);

// Mixes two 16-bit mono streams of identical rate into `outMixed` with soft clipping protection.
void mixPcm16MonoStreams(const int16_t* a, size_t aCount,
                         const int16_t* b, size_t bCount,
                         std::vector<int16_t>& outMixed);

// Peak-safe speech gain normalizer: boosts quiet system/mic voice chunks (e.g. low YouTube volume slider)
// cleanly toward -4.7 dBFS peak (capped at 3.0x max gain so quiet hiss is never over-amplified).
void normalizeSpeechPcm16Chunk(std::vector<int16_t>& pcm);

struct AdaptiveSpeechFrameStats {
    float rawRms = 0.0f;      // Physical pre-leveler linear RMS [0, 1]
    float leveledRms = 0.0f;  // Post-leveler linear RMS [0, 1]
    int32_t rawPeak = 0;      // Physical pre-leveler peak [0, 32767]
    int32_t leveledPeak = 0;  // Post-leveler peak [0, 32767]
    float voiceRatio = 0.0f;  // Fraction of 20ms subframes classified as speech-band voice [0, 1]
    float localSnr = 1.0f;    // Speech-band SNR above current adaptive noise floor
    float appliedGain = 1.0f; // Final linear gain at end of buffer
};

// Transparent, monotonic boost-only voice-band speech leveler + lookahead peak limiter:
// - Passes normal & loud audio (>= -27.5 dBFS, e.g. pre-volume system audio) at 100% bit-exact 1.0x raw PCM
//   with zero downward compression and zero pause-to-pause pumping.
// - Smoothly lifts sustained quiet speech monotonically up toward ~-27.5 dBFS capped by the measured
//   background floor, advancing statistics strictly once per 20 ms (320 samples) regardless of OS packet size.
struct AdaptiveSpeechLeveler16k {
    static constexpr size_t kMinBuckets = 12; // 12 x 160ms = 1.92s minimum-statistics window

    float hpPrevIn = 0.0f;
    float hpPrevOut = 0.0f;
    float lpPrevOut = 0.0f;
    float minBuckets[kMinBuckets]{};
    uint32_t curBucket = 0;
    uint32_t bucketFrames = 0;
    uint32_t subSampleProgress = 0;
    uint32_t winZc = 0;
    int32_t winRawPeak = 0;
    double winRawSq = 0.0;
    double winBandSq = 0.0;
    float noiseFloorBandRms = 0.0008f;
    float quietSpeechRms = 0.0f;
    float currentGain = 1.0f;
    float latchedTargetGain = 1.0f;
    uint32_t voiceHoldFrames = 0;
    uint32_t quietVoiceFrames = 0;
    bool lastFrameIsVoice = false;

    AdaptiveSpeechLeveler16k() { reset(); }

    void reset() {
        hpPrevIn = hpPrevOut = lpPrevOut = 0.0f;
        for (size_t b = 0; b < kMinBuckets; ++b) minBuckets[b] = 0.0008f;
        curBucket = bucketFrames = 0;
        subSampleProgress = 0;
        winZc = 0;
        winRawPeak = 0;
        winRawSq = 0.0;
        winBandSq = 0.0;
        noiseFloorBandRms = 0.0008f;
        quietSpeechRms = 0.0f;
        currentGain = 1.0f;
        latchedTargetGain = 1.0f;
        voiceHoldFrames = quietVoiceFrames = 0;
        lastFrameIsVoice = false;
    }

    AdaptiveSpeechFrameStats processInPlace(int16_t* samples, size_t count);
};

// Lossless, zero-latency RIFF WAVE container wrapper for 16-bit mono PCM.
void encodePcm16MonoToWav(const int16_t* samples,
                          size_t sampleCount,
                          uint32_t sampleRate,
                          std::vector<uint8_t>& outWav);

// RFC 4648 standard Base64 encoder (implemented in src/ai/ai_decision.cpp).
std::string base64Encode(const uint8_t* data, size_t len);

// Encodes a speech chunk for cloud/local inference.
// Uses lossless 16 kHz 16-bit mono WAV for real-time voice chunks (<= 8s) to preserve 100% consonant
// fidelity with zero MP3/ACM distortion (Gemini/Audio-LLMs bill strictly by duration, not byte size).
bool encodeCaptionAudioForCloud(const int16_t* samples,
                                size_t sampleCount,
                                uint32_t sampleRate,
                                bool allowAac,
                                EncodedAudioChunk& out);

namespace detail {
bool tryEncodeNativeCompressedAudio(const int16_t* samples,
                                    size_t sampleCount,
                                    uint32_t sampleRate,
                                    bool allowAac,
                                    EncodedAudioChunk& out);
} // namespace detail

} // namespace hoverdict
