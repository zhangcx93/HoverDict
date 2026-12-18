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

    void reset() {
        srcPhase = 0.0;
        prevMono = 0.0f;
        hasPrev = false;
        filterRate = 0;
        z1 = z2 = 0.0f;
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
};

// Computes normalized [0.0, 1.0] perceptual audio meter level from 16-bit PCM mono samples.
float computePcm16MeterLevel(const int16_t* samples, size_t count);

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
// cleanly toward -4.7 dBFS peak (capped at 7.5x max gain so quiet hiss is never over-amplified).
void normalizeSpeechPcm16Chunk(std::vector<int16_t>& pcm);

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
