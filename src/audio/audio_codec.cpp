#include "audio/audio_codec.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace hoverdict {

namespace {

void appendU16LE(std::vector<uint8_t>& dst, uint16_t v) {
    dst.push_back(static_cast<uint8_t>(v & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void appendU32LE(std::vector<uint8_t>& dst, uint32_t v) {
    dst.push_back(static_cast<uint8_t>(v & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

int16_t clampToInt16(float x) {
    const float scaled = std::clamp(x, -1.0f, 1.0f) * 32767.0f;
    return static_cast<int16_t>(std::lround(scaled));
}

// ITU-R BS.775 speech-preserving multi-channel downmix:
// On 5.1 / 7.1 surround mixes (FL=0, FR=1, FC=2, LFE=3, BL=4, BR=5), Channel 2 (Front Center)
// carries primary spoken dialogue while Channel 3 (LFE) is subwoofer bass rumble.
inline float downmixFrameToMono(const float* row, uint32_t channels) {
    if (channels == 1) return row[0];
    if (channels == 2) return 0.5f * (row[0] + row[1]);
    if (channels == 3) return 0.5f * (row[0] + row[1]) + 0.78f * row[2];
    if (channels >= 6) {
        // Unity gain for stereo-on-5.1 (0.5*(FL+FR)) + strong Center dialogue (0.78*FC), zero LFE (ch 3)
        const float m = 0.5f * (row[0] + row[1]) + 0.78f * row[2] + 0.32f * (row[4] + row[5]);
        return (std::fabs(m) > 0.92f) ? std::tanh(m) : m;
    }
    float acc = 0.0f;
    for (uint32_t c = 0; c < channels; ++c) acc += row[c];
    return acc / static_cast<float>(channels);
}

} // namespace

float computePcm16Rms(const int16_t* samples, size_t count) {
    if (!samples || count == 0) return 0.0f;
    double sumSq = 0.0;
    for (size_t i = 0; i < count; ++i) {
        const double v = static_cast<double>(samples[i]) / 32768.0;
        sumSq += v * v;
    }
    return static_cast<float>(std::sqrt(sumSq / static_cast<double>(count)));
}

float computePcm16MeterLevel(const int16_t* samples, size_t count) {
    const float rms = computePcm16Rms(samples, count);
    if (rms <= 0.0004f) return 0.0f;
    // Map [-56 dBFS, -10 dBFS] smoothly onto [0.0, 1.0] for responsive voice bar visualization.
    const float db = 20.0f * std::log10(std::max(rms, 1e-5f));
    return std::clamp((db + 56.0f) / 46.0f, 0.0f, 1.0f);
}

void StreamingResampler16k::processFloat(const float* interleaved,
                                         size_t frameCount,
                                         uint32_t channels,
                                         uint32_t srcRate,
                                         std::vector<int16_t>& appendOutMono16k) {
    if (!interleaved || frameCount == 0 || channels == 0 || srcRate == 0) return;

    if (srcRate == kCaptionSampleRate) {
        appendOutMono16k.reserve(appendOutMono16k.size() + frameCount);
        for (size_t i = 0; i < frameCount; ++i) {
            const float m = downmixFrameToMono(interleaved + i * channels, channels);
            appendOutMono16k.push_back(clampToInt16(m));
        }
        prevMono = downmixFrameToMono(interleaved + (frameCount - 1) * channels, channels);
        hasPrev = true;
        srcPhase = 0.0;
        return;
    }

    // Pre-downmix packet to contiguous mono float buffer + apply 2nd-order Butterworth anti-aliasing
    // low-pass filter (fc = 6800 Hz) when decimating from 44.1 / 48 / 96 kHz so >8 kHz music/cymbals
    // never fold down into the speech band on non-integer ratios like 44.1 -> 16 kHz.
    if (srcRate > kCaptionSampleRate && filterRate != srcRate) {
        const double fc = std::min(6800.0, static_cast<double>(srcRate) * 0.42);
        const double K = std::tan(3.14159265358979323846 * fc / static_cast<double>(srcRate));
        const double Q = 0.7071067811865475;
        const double norm = 1.0 / (1.0 + K / Q + K * K);
        b0 = static_cast<float>(K * K * norm);
        b1 = static_cast<float>(2.0 * K * K * norm);
        b2 = b0;
        a1 = static_cast<float>(2.0 * (K * K - 1.0) * norm);
        a2 = static_cast<float>((1.0 - K / Q + K * K) * norm);
        z1 = z2 = 0.0f;
        filterRate = srcRate;
    }

    monoScratch.resize(frameCount);
    float* mono = monoScratch.data();
    for (size_t i = 0; i < frameCount; ++i) {
        float x = downmixFrameToMono(interleaved + i * channels, channels);
        if (srcRate > kCaptionSampleRate) {
            const float y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = b2 * x - a2 * y;
            x = y;
        }
        mono[i] = x;
    }
    if (!hasPrev) {
        prevMono = mono[0];
        hasPrev = true;
        srcPhase = 0.0;
    }

    const double step = static_cast<double>(srcRate) / static_cast<double>(kCaptionSampleRate);
    const size_t estOut = static_cast<size_t>(static_cast<double>(frameCount) / step) + 2;
    appendOutMono16k.reserve(appendOutMono16k.size() + estOut);

    // Exact causal linear interpolation using [-1 .. frameCount-1] (where index -1 is `prevMono` from
    // the end of the previous packet): zero lookahead clamping and zero phase discontinuities!
    const double limit = static_cast<double>(frameCount) - 1.0;
    while (srcPhase <= limit) {
        const int i0 = static_cast<int>(std::floor(srcPhase));
        const float frac = static_cast<float>(srcPhase - static_cast<double>(i0));
        const float s0 = (i0 < 0) ? prevMono : mono[static_cast<size_t>(i0)];
        const float s1 = (i0 + 1 < 0)
            ? prevMono
            : mono[std::min(static_cast<size_t>(i0 + 1), frameCount - 1)];
        appendOutMono16k.push_back(clampToInt16(s0 + (s1 - s0) * frac));
        srcPhase += step;
    }

    srcPhase -= static_cast<double>(frameCount);
    prevMono = mono[frameCount - 1];
}

void StreamingResampler16k::processInt16(const int16_t* interleaved,
                                         size_t frameCount,
                                         uint32_t channels,
                                         uint32_t srcRate,
                                         std::vector<int16_t>& appendOutMono16k) {
    if (!interleaved || frameCount == 0 || channels == 0 || srcRate == 0) return;
    if (srcRate == kCaptionSampleRate && channels == 1) {
        appendOutMono16k.insert(appendOutMono16k.end(), interleaved, interleaved + frameCount);
        prevMono = static_cast<float>(interleaved[frameCount - 1]) / 32768.0f;
        hasPrev = true;
        srcPhase = 0.0;
        return;
    }
    const size_t total = frameCount * channels;
    int16Scratch.resize(total);
    float* tmp = int16Scratch.data();
    for (size_t i = 0; i < total; ++i) {
        tmp[i] = static_cast<float>(interleaved[i]) / 32768.0f;
    }
    processFloat(tmp, frameCount, channels, srcRate, appendOutMono16k);
}

void StreamingResampler16k::processSilence(size_t frameCount,
                                           uint32_t srcRate,
                                           std::vector<int16_t>& appendOutMono16k) {
    if (frameCount == 0 || srcRate == 0) return;
    if (srcRate == kCaptionSampleRate) {
        appendOutMono16k.insert(appendOutMono16k.end(), frameCount, 0);
        prevMono = 0.0f;
        hasPrev = true;
        srcPhase = 0.0;
        return;
    }
    static constexpr float kZeroBlock[256]{};
    size_t rem = frameCount;
    while (rem > 0) {
        const size_t chunk = std::min<size_t>(rem, 256);
        processFloat(kZeroBlock, chunk, 1, srcRate, appendOutMono16k);
        rem -= chunk;
    }
}

size_t IdleSilencePacer16k::pollSilenceSamples(uint64_t nowMs, uint64_t idleThresholdMs) {
    if (lastSampleClockMs == 0) {
        lastSampleClockMs = nowMs;
        return 0;
    }
    if (nowMs <= lastSampleClockMs || (nowMs - lastSampleClockMs) < idleThresholdMs) {
        return 0;
    }
    uint64_t elapsedMs = nowMs - lastSampleClockMs;
    if (elapsedMs > 80ULL) {
        lastSampleClockMs = nowMs - 80ULL;
        elapsedMs = 80ULL;
    }
    const size_t samples = static_cast<size_t>((elapsedMs * kCaptionSampleRate) / 1000ULL);
    if (samples == 0) return 0;
    const uint64_t emittedMs = (static_cast<uint64_t>(samples) * 1000ULL) / kCaptionSampleRate;
    lastSampleClockMs += emittedMs;
    return samples;
}

void DualStreamAudioMixer16k::pushSystem(const int16_t* samples, size_t count, uint64_t nowMs) {
    if (!samples || count == 0) return;
    sysFifo.insert(sysFifo.end(), samples, samples + count);
    lastSysPushMs = nowMs;
}

void DualStreamAudioMixer16k::pushMic(const int16_t* samples, size_t count, uint64_t nowMs) {
    if (!samples || count == 0) return;
    micFifo.insert(micFifo.end(), samples, samples + count);
    lastMicPushMs = nowMs;
}

void DualStreamAudioMixer16k::drainReady(uint64_t nowMs, bool sysActive, bool micActive,
                                         std::vector<int16_t>& outMixed) {
    outMixed.clear();
    if (!sysActive && !micActive) {
        reset();
        return;
    }
    if (!micActive) {
        outMixed.swap(sysFifo);
        sysFifo.clear();
        micFifo.clear();
        return;
    }
    if (!sysActive) {
        outMixed.swap(micFifo);
        micFifo.clear();
        sysFifo.clear();
        return;
    }

    constexpr uint64_t kIdlePadAfterMs = 32ULL;
    constexpr size_t kInitialIdlePadSamples = (kCaptionSampleRate * 30) / 1000; // 480 samples (30ms)
    constexpr size_t kMaxDriftSamples = (kCaptionSampleRate * 80) / 1000;       // 1280 samples (80ms)
    constexpr size_t kTargetDriftSamples = (kCaptionSampleRate * 40) / 1000;    // 640 samples (40ms)

    const bool sysIdle = (lastSysPushMs == 0)
        ? (micFifo.size() >= kInitialIdlePadSamples)
        : (nowMs >= lastSysPushMs && (nowMs - lastSysPushMs) >= kIdlePadAfterMs);
    const bool micIdle = (lastMicPushMs == 0)
        ? (sysFifo.size() >= kInitialIdlePadSamples)
        : (nowMs >= lastMicPushMs && (nowMs - lastMicPushMs) >= kIdlePadAfterMs);

    if (sysIdle && sysFifo.size() < micFifo.size()) {
        sysFifo.resize(micFifo.size(), 0);
    }
    if (micIdle && micFifo.size() < sysFifo.size()) {
        micFifo.resize(sysFifo.size(), 0);
    }

    const size_t common = std::min(sysFifo.size(), micFifo.size());
    if (common > 0) {
        mixPcm16MonoStreams(sysFifo.data(), common, micFifo.data(), common, outMixed);
        sysFifo.erase(sysFifo.begin(), sysFifo.begin() + static_cast<std::ptrdiff_t>(common));
        micFifo.erase(micFifo.begin(), micFifo.begin() + static_cast<std::ptrdiff_t>(common));
    }

    if (sysFifo.size() > kMaxDriftSamples) {
        sysFifo.erase(sysFifo.begin(),
                      sysFifo.begin() + static_cast<std::ptrdiff_t>(sysFifo.size() - kTargetDriftSamples));
    }
    if (micFifo.size() > kMaxDriftSamples) {
        micFifo.erase(micFifo.begin(),
                      micFifo.begin() + static_cast<std::ptrdiff_t>(micFifo.size() - kTargetDriftSamples));
    }
}

void downmixAndResampleFloatTo16kMono(const float* interleaved,
                                      size_t frameCount,
                                      uint32_t channels,
                                      uint32_t srcRate,
                                      std::vector<int16_t>& outMono16k) {
    outMono16k.clear();
    StreamingResampler16k rs;
    rs.processFloat(interleaved, frameCount, channels, srcRate, outMono16k);
}

void downmixAndResampleInt16To16kMono(const int16_t* interleaved,
                                      size_t frameCount,
                                      uint32_t channels,
                                      uint32_t srcRate,
                                      std::vector<int16_t>& outMono16k) {
    outMono16k.clear();
    StreamingResampler16k rs;
    rs.processInt16(interleaved, frameCount, channels, srcRate, outMono16k);
}

void mixPcm16MonoStreams(const int16_t* a, size_t aCount,
                         const int16_t* b, size_t bCount,
                         std::vector<int16_t>& outMixed) {
    const size_t n = std::max(aCount, bCount);
    outMixed.resize(n);
    for (size_t i = 0; i < n; ++i) {
        const int32_t sa = (a && i < aCount) ? static_cast<int32_t>(a[i]) : 0;
        const int32_t sb = (b && i < bCount) ? static_cast<int32_t>(b[i]) : 0;
        int32_t sum = sa + sb;
        if (sum > 24576) {
            sum = 24576 + (sum - 24576) / 3;
        } else if (sum < -24576) {
            sum = -24576 + (sum + 24576) / 3;
        }
        outMixed[i] = static_cast<int16_t>(std::clamp<int32_t>(sum, -32768, 32767));
    }
}

void normalizeSpeechPcm16Chunk(std::vector<int16_t>& pcm) {
    if (pcm.empty()) return;
    int32_t peak = 0;
    double sumSq = 0.0;
    for (int16_t s : pcm) {
        const int32_t a = (s == -32768) ? 32767 : (s < 0 ? -s : s);
        if (a > peak) peak = a;
        const double fn = static_cast<double>(s) / 32768.0;
        sumSq += fn * fn;
    }
    const float rms = static_cast<float>(std::sqrt(sumSq / static_cast<double>(pcm.size())));
    // Never amplify faint ambient background noise / hiss (rms < 0.0065 or peak < 900);
    // cap gentle speech lift to <= 3.0x so quiet dialogue is clear without inducing hallucinations.
    if (rms < 0.0065f || peak < 900 || peak >= 17500) return;
    const float gain = std::min(3.0f, 17500.0f / static_cast<float>(peak));
    if (gain <= 1.08f) return;
    for (int16_t& s : pcm) {
        const float scaled = static_cast<float>(s) * gain;
        s = static_cast<int16_t>(std::clamp<int32_t>(static_cast<int32_t>(std::lround(scaled)), -32767, 32767));
    }
}

void encodePcm16MonoToWav(const int16_t* samples,
                          size_t sampleCount,
                          uint32_t sampleRate,
                          std::vector<uint8_t>& outWav) {
    const uint32_t dataBytes = static_cast<uint32_t>(sampleCount * sizeof(int16_t));
    outWav.clear();
    outWav.reserve(44u + dataBytes);

    outWav.insert(outWav.end(), { 'R', 'I', 'F', 'F' });
    appendU32LE(outWav, 36u + dataBytes);
    outWav.insert(outWav.end(), { 'W', 'A', 'V', 'E' });

    outWav.insert(outWav.end(), { 'f', 'm', 't', ' ' });
    appendU32LE(outWav, 16u);
    appendU16LE(outWav, 1u); // WAVE_FORMAT_PCM
    appendU16LE(outWav, 1u); // Mono
    appendU32LE(outWav, sampleRate);
    appendU32LE(outWav, sampleRate * 2u);
    appendU16LE(outWav, 2u);
    appendU16LE(outWav, 16u);

    outWav.insert(outWav.end(), { 'd', 'a', 't', 'a' });
    appendU32LE(outWav, dataBytes);
    if (samples && dataBytes > 0) {
        const size_t hdr = outWav.size();
        outWav.resize(hdr + dataBytes);
        std::memcpy(outWav.data() + hdr, samples, dataBytes);
    }
}

bool encodeCaptionAudioForCloud(const int16_t* samples,
                                size_t sampleCount,
                                uint32_t sampleRate,
                                bool allowAac,
                                EncodedAudioChunk& out) {
    out = EncodedAudioChunk{};
    if (!samples || sampleCount == 0 || sampleRate == 0) return false;

    // For real-time speech chunks (<= 8 seconds = <= 256 KB), always prefer lossless 16 kHz PCM WAV:
    // preserves 100% consonant fidelity (0-8 kHz) with zero lossy codec artifacts or MDCT frame delay,
    // while costing the exact same audio duration tokens on Gemini / OpenRouter / OpenAI.
    if (sampleCount <= static_cast<size_t>(sampleRate) * 8u) {
        encodePcm16MonoToWav(samples, sampleCount, sampleRate, out.bytes);
        out.mimeType = "audio/wav";
        out.formatTag = "wav";
        out.fileExt = "wav";
        return !out.bytes.empty();
    }

    if (detail::tryEncodeNativeCompressedAudio(samples, sampleCount, sampleRate, allowAac, out) &&
        !out.bytes.empty()) {
        return true;
    }

    encodePcm16MonoToWav(samples, sampleCount, sampleRate, out.bytes);
    out.mimeType = "audio/wav";
    out.formatTag = "wav";
    out.fileExt = "wav";
    return !out.bytes.empty();
}

} // namespace hoverdict
