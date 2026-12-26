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

AdaptiveSpeechFrameStats AdaptiveSpeechLeveler16k::processInPlace(int16_t* samples, size_t count) {
    AdaptiveSpeechFrameStats st;
    st.appliedGain = currentGain;
    if (!samples || count == 0) return st;

    static constexpr size_t kSubSamples = (kCaptionSampleRate * 20) / 1000; // 320 samples = 20 ms
    static constexpr size_t kLookaheadFrames = 3;       // +60 ms intra-chunk lookahead (80 ms window with current frame)
    static constexpr float kHpAlpha = 0.958f;           // ~110 Hz high-pass @ 16 kHz
    static constexpr float kLpAlpha = 0.650f;           // ~3800 Hz low-pass @ 16 kHz
    static constexpr float kTargetSpeechRms = 0.100f;   // -20.0 dBFS (ITU-T P.56 optimal ASR active speech level)
    static constexpr float kMinGain = 0.68f;            // Gently tames hot -6 dBFS close-mic narrators
    static constexpr float kMaxGain = 15.0f;            // +23.5 dB lift for -50..-42 dBFS distant/clip speech

    struct SubAnalysis {
        size_t off = 0;
        size_t n = 0;
        int32_t rawPeak = 0;
        float rawRms = 0.0f;
        float bandRms = 0.0f;
        float bandRatio = 0.0f;
        float zcr = 0.0f;
        bool bandShapeOk = false;
    };

    const size_t subCount = (count + kSubSamples - 1u) / kSubSamples;
    std::vector<SubAnalysis> subs(subCount);
    double totalRawSq = 0.0, totalLevSq = 0.0;

    // Pass 1: Pre-analyze all 20ms subframes so Pass 2 has 60-80ms lookahead across the buffer
    // with zero cross-call sample delay (protects initial word consonants & ducks sudden bursts pre-clip!).
    for (size_t k = 0; k < subCount; ++k) {
        SubAnalysis& sa = subs[k];
        sa.off = k * kSubSamples;
        sa.n = std::min(kSubSamples, count - sa.off);
        const int16_t* sub = samples + sa.off;

        double subRawSq = 0.0, subBandSq = 0.0;
        size_t zc = 0;
        float prevBp = lpPrevOut;
        for (size_t i = 0; i < sa.n; ++i) {
            const int32_t sv = sub[i];
            const int32_t av = (sv == -32768) ? 32767 : (sv < 0 ? -sv : sv);
            if (av > sa.rawPeak) sa.rawPeak = av;
            const float x = static_cast<float>(sv) / 32768.0f;
            subRawSq += static_cast<double>(x) * static_cast<double>(x);

            const float hp = kHpAlpha * (hpPrevOut + x - hpPrevIn);
            hpPrevIn = x;
            hpPrevOut = hp;
            const float bp = lpPrevOut + kLpAlpha * (hp - lpPrevOut);
            lpPrevOut = bp;
            subBandSq += static_cast<double>(bp) * static_cast<double>(bp);
            if ((bp >= 0.0f && prevBp < 0.0f) || (bp < 0.0f && prevBp >= 0.0f)) ++zc;
            prevBp = bp;
        }
        if (sa.rawPeak > st.rawPeak) st.rawPeak = sa.rawPeak;
        totalRawSq += subRawSq;

        sa.rawRms = static_cast<float>(std::sqrt(subRawSq / static_cast<double>(sa.n)));
        sa.bandRms = static_cast<float>(std::sqrt(subBandSq / static_cast<double>(sa.n)));
        if (sa.rawPeak < 16 && sa.rawRms < 0.0003f) {
            hpPrevIn = hpPrevOut = lpPrevOut = 0.0f;
        }
        sa.bandRatio = sa.bandRms / std::max(sa.rawRms, 1e-5f);
        sa.zcr = static_cast<float>(zc) / static_cast<float>(sa.n);
        sa.bandShapeOk = (sa.rawPeak >= 20 && sa.bandRms >= 0.00040f) &&
                         (sa.bandRatio >= 0.28f) && (sa.zcr >= 0.0092f && sa.zcr <= 0.55f);
    }

    // Pass 2: Minimum-statistics floor + lookahead onset/peak gain synthesis.
    size_t voicedSubCount = 0;
    float maxSnr = 1.0f;
    for (size_t k = 0; k < subCount; ++k) {
        const SubAnalysis& sa = subs[k];
        int16_t* sub = samples + sa.off;

        if (sa.bandRms < 0.00025f) {
            // Near-digital silence / hard scene cut resets stale high BGM buckets immediately (< 20ms).
            const float low = std::max(sa.bandRms, 0.00035f);
            for (size_t b = 0; b < kMinBuckets; ++b) minBuckets[b] = std::min(minBuckets[b], low);
        } else {
            minBuckets[curBucket] = std::min(minBuckets[curBucket], sa.bandRms);
        }
        if (++bucketFrames >= 8u) { // Rotate minimum bucket every 160ms (12 x 160ms = 1.92s window)
            bucketFrames = 0;
            curBucket = (curBucket + 1u) % static_cast<uint32_t>(kMinBuckets);
            minBuckets[curBucket] = std::max(sa.bandRms, 0.00035f);
        }
        float minFloor = 1.0f;
        for (size_t b = 0; b < kMinBuckets; ++b) minFloor = std::min(minFloor, minBuckets[b]);
        noiseFloorBandRms = std::clamp(minFloor, 0.00035f, 0.042f);

        const float subSnr = sa.bandRms / std::max(noiseFloorBandRms, 0.0004f);
        maxSnr = std::max(maxSnr, subSnr);
        const float reqSnr = (voiceHoldFrames > 0) ? 1.40f : 1.52f;
        const bool subIsVoice = sa.bandShapeOk && (subSnr >= reqSnr);

        // Scan 60ms ahead (`k .. min(subCount - 1, k + 3)`) for peak ducking & quiet-onset pre-adaptation!
        const size_t lookEnd = std::min(subCount - 1u, k + kLookaheadFrames);
        int32_t lookaheadMaxPeak = sa.rawPeak;
        float lookaheadVoiceRaw = 0.0f;
        for (size_t j = k; j <= lookEnd; ++j) {
            if (subs[j].rawPeak > lookaheadMaxPeak) lookaheadMaxPeak = subs[j].rawPeak;
            if (subs[j].bandShapeOk && subs[j].bandRms >= noiseFloorBandRms * 1.52f) {
                if (lookaheadVoiceRaw <= 0.0f || subs[j].rawRms > lookaheadVoiceRaw) {
                    lookaheadVoiceRaw = subs[j].rawRms;
                }
            }
        }

        // Pre-adjust `speechRms` downward BEFORE scaling leading consonants of a quiet post-pause/cut speaker!
        if (speechRms > 0.0f && lookaheadVoiceRaw > 0.0f && lookaheadVoiceRaw < speechRms * 0.50f) {
            const float keepOld = (voiceHoldFrames == 0) ? 0.12f : 0.24f;
            speechRms = speechRms * keepOld + lookaheadVoiceRaw * (1.0f - keepOld);
            fastVoicedRms = lookaheadVoiceRaw;
            voiceHoldFrames = std::max(voiceHoldFrames, 12u);
        }

        if (subIsVoice) {
            ++voicedSubCount;
            voiceHoldFrames = 22u; // 440 ms inter-syllable hold prevents mid-word gain pumping
            fastVoicedRms = (fastVoicedRms <= 0.0f) ? sa.rawRms : (fastVoicedRms * 0.52f + sa.rawRms * 0.48f);
            if (speechRms <= 0.0f) speechRms = sa.rawRms;
            else if (sa.rawRms > speechRms) speechRms = speechRms * 0.62f + sa.rawRms * 0.38f;
            else speechRms = speechRms * 0.78f + fastVoicedRms * 0.22f;
        } else if (voiceHoldFrames > 0) {
            if (--voiceHoldFrames == 0) fastVoicedRms = 0.0f;
        } else {
            fastVoicedRms = 0.0f;
        }

        // Protect near-silent room hiss (< -53 dBFS) with -34 dBFS ceiling while allowing attenuated
        // program mixes (quiet speech + BGM at 15% player volume) to restore cleanly to -20 dBFS!
        const float maxBoostedFloor = (noiseFloorBandRms >= 0.0022f) ? 0.052f : 0.020f;
        float targetGain = currentGain;
        if (subIsVoice || voiceHoldFrames > 0) {
            const float noiseSafeCap = std::clamp(maxBoostedFloor / std::max(noiseFloorBandRms, 0.00045f), 1.0f, kMaxGain);
            const float desired = kTargetSpeechRms / std::max(speechRms, 0.0020f);
            targetGain = std::clamp(desired, kMinGain, noiseSafeCap);
        } else {
            // Never rest below 1.0x during pauses (eliminates post-pause first-syllable attenuation!)
            // while keeping mains hum / digital silence strictly at 1.0x (zero background hiss pumping).
            if (currentGain < 1.0f) {
                targetGain = 1.0f;
            } else {
                const float bleed = (sa.zcr < 0.009f || sa.bandRatio < 0.28f) ? 0.72f : 0.88f;
                targetGain = 1.0f + (currentGain - 1.0f) * bleed;
                if (targetGain < 1.02f) targetGain = 1.0f;
            }
        }

        const float peakSafeGain = (lookaheadMaxPeak > 0) ? (27800.0f / static_cast<float>(lookaheadMaxPeak)) : kMaxGain;
        if (targetGain > peakSafeGain) targetGain = std::max(0.65f, peakSafeGain);

        float startGain = currentGain;
        float nextGain = currentGain;
        if (targetGain < currentGain) {
            if (sa.rawPeak > 0 && static_cast<float>(sa.rawPeak) * currentGain > 28500.0f) {
                startGain = std::min(currentGain, std::max(0.65f, 29000.0f / static_cast<float>(sa.rawPeak)));
                nextGain = targetGain;
            } else {
                nextGain = currentGain * 0.48f + targetGain * 0.52f;
            }
        } else {
            nextGain = currentGain * 0.62f + targetGain * 0.38f;
        }

        const float invN = 1.0f / static_cast<float>(sa.n);
        for (size_t i = 0; i < sa.n; ++i) {
            const float g = startGain + (nextGain - startGain) * (static_cast<float>(i + 1) * invN);
            float y = (static_cast<float>(sub[i]) / 32768.0f) * g;
            if (y > 0.88f) y = 0.88f + 0.119f * std::tanh((y - 0.88f) / 0.119f);
            else if (y < -0.88f) y = -0.88f - 0.119f * std::tanh((-y - 0.88f) / 0.119f);
            const int16_t outS = clampToInt16(y);
            sub[i] = outS;
            const int32_t oa = (outS == -32768) ? 32767 : (outS < 0 ? -outS : outS);
            if (oa > st.leveledPeak) st.leveledPeak = oa;
            const float fy = static_cast<float>(outS) / 32768.0f;
            totalLevSq += static_cast<double>(fy) * static_cast<double>(fy);
        }
        currentGain = nextGain;
    }

    st.rawRms = static_cast<float>(std::sqrt(totalRawSq / static_cast<double>(count)));
    st.leveledRms = static_cast<float>(std::sqrt(totalLevSq / static_cast<double>(count)));
    st.voiceRatio = (subCount > 0) ? (static_cast<float>(voicedSubCount) / static_cast<float>(subCount)) : 0.0f;
    st.localSnr = maxSnr;
    st.appliedGain = currentGain;
    return st;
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
