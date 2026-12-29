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

// C^1-continuous soft-knee limiter above +-0.88 full scale (asymptote +-0.999, tangent slope 1.0 at knee).
inline float softKneeLimitUnit(float x) {
    if (x > 0.88f) return 0.88f + 0.119f * std::tanh((x - 0.88f) / 0.119f);
    if (x < -0.88f) return -0.88f - 0.119f * std::tanh((-x - 0.88f) / 0.119f);
    return x;
}

// ITU-R BS.775 speech-preserving multi-channel downmix:
// On 5.1 / 7.1 surround mixes (FL=0, FR=1, FC=2, LFE=3, BL=4, BR=5), Channel 2 (Front Center)
// carries primary spoken dialogue while Channel 3 (LFE) is subwoofer bass rumble.
inline float downmixFrameToMono(const float* row, uint32_t channels) {
    if (channels == 1) return row[0];
    if (channels == 2) return 0.5f * (row[0] + row[1]);
    if (channels == 3) return softKneeLimitUnit(0.5f * (row[0] + row[1]) + 0.78f * row[2]);
    if (channels >= 6) {
        // Unity gain for stereo-on-5.1 (0.5*(FL+FR)) + strong Center dialogue (0.78*FC), zero LFE (ch 3)
        return softKneeLimitUnit(0.5f * (row[0] + row[1]) + 0.78f * row[2] + 0.32f * (row[4] + row[5]));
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

float smoothPcm16MeterLevel(float prevLevel, const int16_t* samples, size_t count) {
    const float rawLvl = computePcm16MeterLevel(samples, count);
    const float dt = std::clamp(
        static_cast<float>(count) / static_cast<float>(kCaptionSampleRate), 0.001f, 0.500f);
    // Reference time constants: tauAttack = 9.5 ms (~0.35 keep @ 10 ms), tauRelease = 40 ms (~0.78 keep @ 10 ms).
    const float tau = (rawLvl >= prevLevel) ? 0.0095f : 0.040f;
    const float keep = std::exp(-dt / tau);
    return prevLevel * keep + rawLvl * (1.0f - keep);
}

void StreamingResampler16k::processFloat(const float* interleaved,
                                         size_t frameCount,
                                         uint32_t channels,
                                         uint32_t srcRate,
                                         std::vector<int16_t>& appendOutMono16k) {
    if (!interleaved || frameCount == 0 || channels == 0 || srcRate == 0) return;

    if (srcRate == kCaptionSampleRate) {
        filterRate = 0;
        z1 = z2 = 0.0f;
        appendOutMono16k.reserve(appendOutMono16k.size() + frameCount);
        float lastMono = 0.0f;
        for (size_t i = 0; i < frameCount; ++i) {
            lastMono = downmixFrameToMono(interleaved + i * channels, channels);
            appendOutMono16k.push_back(clampToInt16(lastMono));
        }
        prevMono = lastMono;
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
        filterRate = 0;
        z1 = z2 = 0.0f;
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
        filterRate = 0;
        z1 = z2 = 0.0f;
        appendOutMono16k.insert(appendOutMono16k.end(), frameCount, 0);
        prevMono = 0.0f;
        hasPrev = true;
        srcPhase = 0.0;
        return;
    }
    if (!hasPrev || (std::fabs(prevMono) < 1e-6f && std::fabs(z1) < 1e-6f && std::fabs(z2) < 1e-6f)) {
        if (!hasPrev) {
            hasPrev = true;
            srcPhase = 0.0;
        }
        prevMono = 0.0f;
        z1 = 0.0f;
        z2 = 0.0f;
        const double step = static_cast<double>(srcRate) / static_cast<double>(kCaptionSampleRate);
        const double limit = static_cast<double>(frameCount) - 1.0;
        size_t outCount = 0;
        if (srcPhase <= limit) {
            outCount = static_cast<size_t>((limit - srcPhase) / step) + 1u;
            srcPhase += static_cast<double>(outCount) * step;
            while (srcPhase <= limit) { ++outCount; srcPhase += step; }
            while (outCount > 0 && (srcPhase - step) > limit) { --outCount; srcPhase -= step; }
        }
        srcPhase -= static_cast<double>(frameCount);
        if (outCount > 0) appendOutMono16k.insert(appendOutMono16k.end(), outCount, 0);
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

void IdleSilencePacer16k::onRealSamples(uint64_t nowMs, size_t sampleCount) {
    if (sampleCount == 0) {
        coveredUntilMs = nowMs;
        return;
    }
    const uint64_t baseMs = (coveredUntilMs > nowMs)
        ? std::min(coveredUntilMs, nowMs + 250ULL)
        : nowMs;
    coveredUntilMs = baseMs + (static_cast<uint64_t>(sampleCount) * 1000ULL) / kCaptionSampleRate;
}

size_t IdleSilencePacer16k::pollSilenceSamples(uint64_t nowMs, uint64_t idleThresholdMs) {
    if (coveredUntilMs == 0) {
        coveredUntilMs = nowMs;
        return 0;
    }
    if (nowMs <= coveredUntilMs || (nowMs - coveredUntilMs) <= idleThresholdMs) {
        return 0;
    }
    uint64_t elapsedMs = nowMs - coveredUntilMs;
    if (elapsedMs > 80ULL) {
        coveredUntilMs = nowMs - 80ULL;
        elapsedMs = 80ULL;
    }
    const size_t samples = static_cast<size_t>((elapsedMs * kCaptionSampleRate) / 1000ULL);
    if (samples == 0) return 0;
    const uint64_t emittedMs = (static_cast<uint64_t>(samples) * 1000ULL) / kCaptionSampleRate;
    coveredUntilMs += emittedMs;
    return samples;
}

void DualStreamAudioMixer16k::pushSystem(const int16_t* samples, size_t count, uint64_t nowMs) {
    if (!samples || count == 0) return;
    sysFifo.insert(sysFifo.end(), samples, samples + count);
    lastSysPushMs = nowMs;
    const uint64_t baseMs = (sysCoveredUntilMs > nowMs)
        ? std::min(sysCoveredUntilMs, nowMs + 250ULL)
        : nowMs;
    sysCoveredUntilMs = baseMs + (static_cast<uint64_t>(count) * 1000ULL) / kCaptionSampleRate;
}

void DualStreamAudioMixer16k::pushMic(const int16_t* samples, size_t count, uint64_t nowMs) {
    if (!samples || count == 0) return;
    micFifo.insert(micFifo.end(), samples, samples + count);
    lastMicPushMs = nowMs;
    const uint64_t baseMs = (micCoveredUntilMs > nowMs)
        ? std::min(micCoveredUntilMs, nowMs + 250ULL)
        : nowMs;
    micCoveredUntilMs = baseMs + (static_cast<uint64_t>(count) * 1000ULL) / kCaptionSampleRate;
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
    constexpr uint64_t kCoveredGraceMs = 24ULL;
    constexpr size_t kInitialIdlePadSamples = (kCaptionSampleRate * 120) / 1000; // 1920 samples (120ms)
    constexpr size_t kMaxDriftSamples = (kCaptionSampleRate * 240) / 1000;       // 3840 samples (240ms)
    constexpr size_t kTargetDriftSamples = (kCaptionSampleRate * 100) / 1000;    // 1600 samples (100ms)

    const bool sysIdle = (lastSysPushMs == 0)
        ? (micFifo.size() >= kInitialIdlePadSamples)
        : (nowMs >= lastSysPushMs && (nowMs - lastSysPushMs) >= kIdlePadAfterMs &&
           nowMs >= sysCoveredUntilMs && (nowMs - sysCoveredUntilMs) >= kCoveredGraceMs);
    const bool micIdle = (lastMicPushMs == 0)
        ? (sysFifo.size() >= kInitialIdlePadSamples)
        : (nowMs >= lastMicPushMs && (nowMs - lastMicPushMs) >= kIdlePadAfterMs &&
           nowMs >= micCoveredUntilMs && (nowMs - micCoveredUntilMs) >= kCoveredGraceMs);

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
    static constexpr size_t kLookaheadFrames = 3;       // +60 ms intra-chunk lookahead
    static constexpr float kHpAlpha = 0.958f;           // ~110 Hz high-pass @ 16 kHz
    static constexpr float kLpAlpha = 0.650f;           // ~3800 Hz low-pass @ 16 kHz
    static constexpr float kTargetQuietRms = 0.042f;    // -27.5 dBFS smooth monotonic unity knee & target floor
    static constexpr float kMaxBoostedFloor = 0.020f;   // -34.0 dBFS steady background noise ceiling
    static constexpr float kMaxGain = 14.0f;            // +22.9 dB cap for -50..-38 dBFS mic/in-app slider speech
    static constexpr uint32_t kQuietConfirmFrames = 7u; // 140 ms sustained quiet speech (ignores 60ms ambient clinks)

    struct SubSlice {
        size_t off = 0;
        size_t n = 0;
        int32_t rawPeak = 0;
        double rawSq = 0.0;
        double bandSq = 0.0;
        uint32_t zc = 0;
    };

    // Partition buffer aligned to exact 320-sample (20 ms) stream boundaries across arbitrary OS packet sizes.
    static constexpr size_t kStackSubCap = 16u;
    SubSlice stackSubs[kStackSubCap];
    std::vector<SubSlice> heapSubs;
    const size_t estSubs = (count / kSubSamples) + 2u;
    if (estSubs > kStackSubCap) heapSubs.reserve(estSubs);
    size_t subCount = 0;
    {
        size_t curOff = 0;
        uint32_t simProg = subSampleProgress;
        while (curOff < count) {
            const size_t remInFrame = kSubSamples - std::min<size_t>(simProg, kSubSamples - 1u);
            const size_t take = std::min(count - curOff, remInFrame);
            SubSlice ss;
            ss.off = curOff;
            ss.n = take;
            if (estSubs <= kStackSubCap && subCount < kStackSubCap) {
                stackSubs[subCount] = ss;
            } else {
                if (heapSubs.empty() && subCount > 0) heapSubs.assign(stackSubs, stackSubs + subCount);
                heapSubs.push_back(ss);
            }
            ++subCount;
            curOff += take;
            simProg += static_cast<uint32_t>(take);
            if (simProg >= kSubSamples) simProg = 0;
        }
    }
    SubSlice* subs = heapSubs.empty() ? stackSubs : heapSubs.data();
    double totalRawSq = 0.0, totalLevSq = 0.0;

    for (size_t k = 0; k < subCount; ++k) {
        SubSlice& sa = subs[k];
        const int16_t* sub = samples + sa.off;
        float prevBp = lpPrevOut;
        for (size_t i = 0; i < sa.n; ++i) {
            const int32_t sv = sub[i];
            const int32_t av = (sv == -32768) ? 32767 : (sv < 0 ? -sv : sv);
            if (av > sa.rawPeak) sa.rawPeak = av;
            const float x = static_cast<float>(sv) / 32768.0f;
            sa.rawSq += static_cast<double>(x) * static_cast<double>(x);

            const float hp = kHpAlpha * (hpPrevOut + x - hpPrevIn);
            hpPrevIn = x;
            hpPrevOut = hp;
            const float bp = lpPrevOut + kLpAlpha * (hp - lpPrevOut);
            lpPrevOut = bp;
            sa.bandSq += static_cast<double>(bp) * static_cast<double>(bp);
            if ((bp >= 0.0f && prevBp < 0.0f) || (bp < 0.0f && prevBp >= 0.0f)) ++sa.zc;
            prevBp = bp;
        }
        if (sa.rawPeak > st.rawPeak) st.rawPeak = sa.rawPeak;
        totalRawSq += sa.rawSq;
        const float sliceRawRms = static_cast<float>(std::sqrt(sa.rawSq / static_cast<double>(sa.n)));
        if (sa.rawPeak < 16 && sliceRawRms < 0.0003f) {
            hpPrevIn = hpPrevOut = lpPrevOut = 0.0f;
        }
    }

    size_t voicedWeightSamples = 0;
    float maxSnr = 1.0f;
    for (size_t k = 0; k < subCount; ++k) {
        const SubSlice& sa = subs[k];
        int16_t* sub = samples + sa.off;

        winRawSq += sa.rawSq;
        winBandSq += sa.bandSq;
        winZc += sa.zc;
        if (sa.rawPeak > winRawPeak) winRawPeak = sa.rawPeak;
        subSampleProgress += static_cast<uint32_t>(sa.n);

        bool sliceIsVoice = lastFrameIsVoice;
        if (subSampleProgress >= static_cast<uint32_t>(kSubSamples)) {
            const double invWin = 1.0 / static_cast<double>(subSampleProgress);
            const float fRawRms = static_cast<float>(std::sqrt(winRawSq * invWin));
            const float fBandRms = static_cast<float>(std::sqrt(winBandSq * invWin));
            const float fBandRatio = fBandRms / std::max(fRawRms, 1e-5f);
            const float fZcr = static_cast<float>(winZc) / static_cast<float>(subSampleProgress);
            const int32_t fPeak = winRawPeak;

            const float floorDenom = std::max(noiseFloorBandRms, 0.0004f);
            const float subSnr = fBandRms / floorDenom;
            const float sibilantSnr = std::max(fBandRms, fRawRms * 0.45f) / floorDenom;
            maxSnr = std::max(maxSnr, subSnr);

            const float reqSnr = (voiceHoldFrames > 0) ? 1.40f : 1.52f;
            const bool voicedFormant = (fPeak >= 20 && fBandRms >= 0.00040f) &&
                                       (fBandRatio >= 0.28f) &&
                                       (fZcr >= 0.0092f && fZcr <= 0.58f) &&
                                       (subSnr >= reqSnr);
            const bool unvoicedSibilant = (fPeak >= 28 && fRawRms >= 0.00055f) &&
                                          (fBandRatio >= 0.16f) &&
                                          (fZcr > 0.58f && fZcr <= 0.88f) &&
                                          (sibilantSnr >= (voiceHoldFrames > 0 ? 1.80f : 2.30f));
            const bool subIsVoice = voicedFormant || unvoicedSibilant;
            lastFrameIsVoice = subIsVoice;
            sliceIsVoice = subIsVoice;

            // Update minimum-statistics noise floor: downward drops always apply, but never rotate or
            // overwrite buckets upward during confirmed voiced speech (prevents >1.92s speech self-poisoning).
            if (fBandRms < 0.00025f) {
                const float low = std::max(fBandRms, 0.00035f);
                for (size_t b = 0; b < kMinBuckets; ++b) minBuckets[b] = std::min(minBuckets[b], low);
            } else {
                minBuckets[curBucket] = std::min(minBuckets[curBucket], std::max(fBandRms, 0.00035f));
            }
            if (!subIsVoice && ++bucketFrames >= 8u) {
                bucketFrames = 0;
                curBucket = (curBucket + 1u) % static_cast<uint32_t>(kMinBuckets);
                minBuckets[curBucket] = std::max(fBandRms, 0.00035f);
            }
            float minFloor = 1.0f;
            for (size_t b = 0; b < kMinBuckets; ++b) minFloor = std::min(minFloor, minBuckets[b]);
            noiseFloorBandRms = std::clamp(minFloor, 0.00035f, 0.042f);

            // Smooth monotonic boost-only envelope: signals above kTargetQuietRms taper smoothly to 1.0x
            // without wiping quietSpeechRms on single stressed-syllable peaks.
            const float effSnr = std::max(subSnr, sibilantSnr);
            if (subIsVoice) {
                if (fRawRms < kTargetQuietRms && effSnr >= 1.52f) {
                    if (quietVoiceFrames == 0) {
                        quietSpeechRms = fRawRms;
                    } else {
                        quietSpeechRms = quietSpeechRms * 0.65f + fRawRms * 0.35f;
                    }
                    quietVoiceFrames = std::min(quietVoiceFrames + 1u, 100u);
                } else {
                    quietSpeechRms = (quietSpeechRms <= 0.0f)
                        ? fRawRms
                        : (quietSpeechRms * 0.65f + fRawRms * 0.35f);
                    if (quietSpeechRms >= kTargetQuietRms) {
                        voiceHoldFrames = 0;
                        if (currentGain <= 1.01f) quietVoiceFrames = 0;
                        else if (quietVoiceFrames > 0) --quietVoiceFrames;
                    } else if (currentGain <= 1.01f && quietVoiceFrames > 0) {
                        --quietVoiceFrames;
                    }
                }
            } else if (quietVoiceFrames > 0 && voiceHoldFrames == 0) {
                --quietVoiceFrames;
                if (quietVoiceFrames == 0) quietSpeechRms = 0.0f;
            }

            float targetGain = 1.0f;
            if (subIsVoice && quietVoiceFrames >= kQuietConfirmFrames && quietSpeechRms < kTargetQuietRms) {
                voiceHoldFrames = 24u; // 480 ms inter-syllable hold while quiet speaker is active
                const float noiseSafeCap = std::clamp(
                    kMaxBoostedFloor / std::max(noiseFloorBandRms, 0.00045f), 1.0f, kMaxGain);
                const float desired = std::pow(kTargetQuietRms / std::max(quietSpeechRms, 0.0020f), 0.95f);
                targetGain = std::clamp(desired, 1.0f, noiseSafeCap);
            } else if (!subIsVoice && currentGain > 1.0f) {
                if (voiceHoldFrames > 0) {
                    --voiceHoldFrames;
                    targetGain = currentGain;
                } else {
                    targetGain = 1.0f + (currentGain - 1.0f) * 0.96f;
                    if (targetGain < 1.02f) targetGain = 1.0f;
                }
            }
            latchedTargetGain = targetGain;

            subSampleProgress = 0;
            winZc = 0;
            winRawPeak = 0;
            winRawSq = 0.0;
            winBandSq = 0.0;
        } else if (subSampleProgress >= 160u) {
            const double invWin = 1.0 / static_cast<double>(subSampleProgress);
            const float pRawRms = static_cast<float>(std::sqrt(winRawSq * invWin));
            const float pBandRms = static_cast<float>(std::sqrt(winBandSq * invWin));
            const float pBandRatio = pBandRms / std::max(pRawRms, 1e-5f);
            const float pZcr = static_cast<float>(winZc) / static_cast<float>(subSampleProgress);
            const float pSnr = pBandRms / std::max(noiseFloorBandRms, 0.0004f);
            maxSnr = std::max(maxSnr, pSnr);
            sliceIsVoice = (winRawPeak >= 20 && pBandRms >= 0.00040f && pBandRatio >= 0.28f &&
                            pZcr >= 0.0092f && pZcr <= 0.65f && pSnr >= 1.52f);
        }

        if (sliceIsVoice) voicedWeightSamples += sa.n;

        const size_t lookEnd = std::min(subCount - 1u, k + kLookaheadFrames);
        int32_t lookaheadMaxPeak = sa.rawPeak;
        for (size_t j = k; j <= lookEnd; ++j) {
            if (subs[j].rawPeak > lookaheadMaxPeak) lookaheadMaxPeak = subs[j].rawPeak;
        }

        float targetGain = latchedTargetGain;
        const float peakSafeGain = (lookaheadMaxPeak > 0)
            ? (27800.0f / static_cast<float>(lookaheadMaxPeak))
            : kMaxGain;
        if (targetGain > peakSafeGain) targetGain = std::max(1.0f, peakSafeGain);

        const float stepFrac = static_cast<float>(sa.n) / static_cast<float>(kSubSamples);
        float startGain = currentGain;
        float nextGain = currentGain;
        if (targetGain < currentGain) {
            if (sa.rawPeak > 0 && static_cast<float>(sa.rawPeak) * currentGain > 28500.0f) {
                startGain = std::min(currentGain, std::max(1.0f, 29000.0f / static_cast<float>(sa.rawPeak)));
                nextGain = targetGain;
            } else {
                const float keep = (sa.n == kSubSamples) ? 0.45f : std::pow(0.45f, stepFrac);
                nextGain = currentGain * keep + targetGain * (1.0f - keep);
                if (targetGain <= 1.0f && nextGain < 1.015f) nextGain = 1.0f;
            }
        } else {
            const float keep = (sa.n == kSubSamples) ? 0.55f : std::pow(0.55f, stepFrac);
            nextGain = currentGain * keep + targetGain * (1.0f - keep);
        }

        if (std::fabs(startGain - 1.0f) < 1e-4f && std::fabs(nextGain - 1.0f) < 1e-4f) {
            if (sa.rawPeak > st.leveledPeak) st.leveledPeak = sa.rawPeak;
            totalLevSq += sa.rawSq;
            currentGain = 1.0f;
            continue;
        }

        const float invN = 1.0f / static_cast<float>(sa.n);
        for (size_t i = 0; i < sa.n; ++i) {
            const float g = startGain + (nextGain - startGain) * (static_cast<float>(i + 1) * invN);
            const float y = softKneeLimitUnit((static_cast<float>(sub[i]) / 32768.0f) * g);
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
    st.voiceRatio = static_cast<float>(voicedWeightSamples) / static_cast<float>(count);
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
