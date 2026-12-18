#include "caption/vad_chunker.h"

#include <algorithm>
#include <cmath>

namespace hoverdict {

VadClauseChunker::VadClauseChunker(VadChunkConfig cfg) : cfg_(cfg) {
    if (cfg_.frameSamples < 80) cfg_.frameSamples = 320;
    partialFrame_.reserve(cfg_.frameSamples);
}

void VadClauseChunker::reset() {
    partialFrame_.clear();
    preRoll_.clear();
    activeFrames_.clear();
    hpPrevIn_ = 0.0f;
    hpPrevOut_ = 0.0f;
    lpPrevOut_ = 0.0f;
    noiseFloorRms_ = 0.0022f;
    inSpeech_ = false;
    nextIsContinuation_ = false;
    fastLeadInReady_ = true;
    nextLeadingOverlapSamples_ = 0;
    idleSilenceFrames_ = 150;
    consecutiveVoice_ = 0;
    consecutiveSilence_ = 0;
    activeVoiceCount_ = 0;
}

bool VadClauseChunker::classifyFrameVoice(const int16_t* frame, size_t n, float& outRms) {
    outRms = 0.0f;
    if (!frame || n == 0) return false;

    // Tier 1: Hard audible floor (-50 dBFS RMS / peak < 180). If a human listener at normal
    // playback volume cannot hear speech, never wake VAD or send background hiss to an LLM.
    int32_t peak = 0;
    double rawSq = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const int32_t s = frame[i];
        const int32_t a = s < 0 ? -s : s;
        if (a > peak) peak = a;
        const double fn = static_cast<double>(s) / 32768.0;
        rawSq += fn * fn;
    }
    outRms = static_cast<float>(std::sqrt(rawSq / static_cast<double>(n)));
    if (peak < 180 || outRms < 0.0032f) {
        hpPrevIn_ = 0.0f;
        hpPrevOut_ = 0.0f;
        lpPrevOut_ = 0.0f;
        noiseFloorRms_ = std::max(0.0016f, noiseFloorRms_ * 0.992f + outRms * 0.008f);
        return false;
    }

    // Tier 2: Human voice band (140 Hz - 3700 Hz @ 16 kHz) + Zero-Crossing Rate (ZCR).
    // Rejects sub-bass hum/rumble (ZCR < 0.018) and broadband hiss/clicks (ZCR > 0.54).
    constexpr float kHpAlpha = 0.942f;
    constexpr float kLpAlpha = 0.640f;
    double bandSq = 0.0;
    size_t zeroCrossings = 0;
    float prevBand = lpPrevOut_;

    for (size_t i = 0; i < n; ++i) {
        const float x = static_cast<float>(frame[i]) / 32768.0f;
        const float hp = kHpAlpha * (hpPrevOut_ + x - hpPrevIn_);
        hpPrevIn_ = x;
        hpPrevOut_ = hp;
        const float bp = lpPrevOut_ + kLpAlpha * (hp - lpPrevOut_);
        lpPrevOut_ = bp;

        bandSq += static_cast<double>(bp) * static_cast<double>(bp);
        if ((bp >= 0.0f && prevBand < 0.0f) || (bp < 0.0f && prevBand >= 0.0f)) {
            ++zeroCrossings;
        }
        prevBand = bp;
    }

    const float bandRms = static_cast<float>(std::sqrt(bandSq / static_cast<double>(n)));
    const float bandRatio = bandRms / std::max(outRms, 1e-5f);
    const float zcr = static_cast<float>(zeroCrossings) / static_cast<float>(n);

    const float dynThresh = std::clamp(noiseFloorRms_ * (inSpeech_ ? 2.10f : 2.90f), 0.0046f, 0.045f);
    const bool isVoice = (bandRms >= dynThresh) && (bandRatio >= 0.35f) && (zcr >= 0.018f && zcr <= 0.54f);

    if (!isVoice && !inSpeech_) {
        if (bandRms < noiseFloorRms_) {
            noiseFloorRms_ = std::max(0.0016f, noiseFloorRms_ * 0.90f + bandRms * 0.10f);
        } else {
            noiseFloorRms_ = std::min(0.018f, noiseFloorRms_ * 0.995f + bandRms * 0.005f);
        }
    }
    return isVoice;
}

void VadClauseChunker::emitBufferedRange(size_t frameCountToEmit,
                                         size_t overlapKeepFrames,
                                         bool nextContinuation,
                                         bool endedFullPause,
                                         const ChunkEmitFn& onChunk) {
    if (frameCountToEmit == 0 || activeFrames_.empty()) return;
    const size_t nFrames = std::min(frameCountToEmit, activeFrames_.size());

    size_t voicedInSlice = 0;
    double voicedRmsSum = 0.0;
    for (size_t i = 0; i < nFrames; ++i) {
        if (activeFrames_[i].isVoice) {
            ++voicedInSlice;
            voicedRmsSum += activeFrames_[i].rms;
        }
    }

    const float meanVoicedRms = (voicedInSlice > 0)
        ? static_cast<float>(voicedRmsSum / static_cast<double>(voicedInSlice))
        : 0.0f;

    // Require >= 260ms of genuinely audible voiced speech (meanVoicedRms >= 0.0055)
    bool emitted = false;
    if (voicedInSlice >= cfg_.minActiveVoiceFrames && meanVoicedRms >= 0.0055f && onChunk) {
        size_t trimmedEnd = nFrames;
        while (trimmedEnd > cfg_.minActiveVoiceFrames + 7 && !activeFrames_[trimmedEnd - 1].isVoice) {
            bool allTailSilent = true;
            for (size_t k = trimmedEnd - 7; k < trimmedEnd; ++k) {
                if (activeFrames_[k].isVoice) { allTailSilent = false; break; }
            }
            if (!allTailSilent) break;
            --trimmedEnd;
        }

        SpeechAudioChunk chunk;
        chunk.sampleRate = kCaptionSampleRate;
        chunk.isContinuation = nextIsContinuation_;
        chunk.endedWithFullPause = endedFullPause;
        chunk.avgRms = meanVoicedRms;
        chunk.leadingOverlapSamples = nextLeadingOverlapSamples_;
        chunk.pcm16Mono.reserve(trimmedEnd * cfg_.frameSamples);
        for (size_t i = 0; i < trimmedEnd; ++i) {
            chunk.pcm16Mono.insert(chunk.pcm16Mono.end(),
                                   activeFrames_[i].samples.begin(),
                                   activeFrames_[i].samples.end());
        }
        normalizeSpeechPcm16Chunk(chunk.pcm16Mono);
        onChunk(std::move(chunk));
        emitted = true;
        fastLeadInReady_ = endedFullPause;
        idleSilenceFrames_ = 0;
    }

    if (overlapKeepFrames > 0 && nFrames <= activeFrames_.size() && emitted) {
        const size_t keepStart = (nFrames > overlapKeepFrames) ? (nFrames - overlapKeepFrames) : 0;
        const size_t keptOverlapFrames = nFrames - keepStart;
        std::vector<FrameMeta> remaining(activeFrames_.begin() + static_cast<std::ptrdiff_t>(keepStart),
                                         activeFrames_.end());
        activeFrames_ = std::move(remaining);
        activeVoiceCount_ = 0;
        consecutiveSilence_ = 0;
        for (const auto& fm : activeFrames_) {
            if (fm.isVoice) ++activeVoiceCount_;
        }
        inSpeech_ = !activeFrames_.empty();
        nextIsContinuation_ = nextContinuation;
        nextLeadingOverlapSamples_ = keptOverlapFrames * cfg_.frameSamples;
    } else if (overlapKeepFrames > 0 && nFrames < activeFrames_.size()) {
        // Rejected low-energy noise slice: drop only the rejected prefix without carrying fake overlap
        std::vector<FrameMeta> remaining(activeFrames_.begin() + static_cast<std::ptrdiff_t>(nFrames),
                                         activeFrames_.end());
        activeFrames_ = std::move(remaining);
        activeVoiceCount_ = 0;
        consecutiveSilence_ = 0;
        for (const auto& fm : activeFrames_) {
            if (fm.isVoice) ++activeVoiceCount_;
        }
        inSpeech_ = !activeFrames_.empty();
        nextLeadingOverlapSamples_ = 0;
    } else {
        preRoll_.clear();
        const size_t seedStart = (activeFrames_.size() > 4) ? (activeFrames_.size() - 4) : 0;
        for (size_t i = seedStart; i < activeFrames_.size(); ++i) {
            preRoll_.push_back(std::move(activeFrames_[i]));
        }
        activeFrames_.clear();
        activeVoiceCount_ = 0;
        consecutiveVoice_ = 0;
        consecutiveSilence_ = 0;
        inSpeech_ = false;
        nextLeadingOverlapSamples_ = 0;
        if (emitted) {
            nextIsContinuation_ = nextContinuation;
        } else if (!nextContinuation) {
            nextIsContinuation_ = false;
        }
    }
}

void VadClauseChunker::processSingleFrame(const int16_t* frame, const ChunkEmitFn& onChunk) {
    float rms = 0.0f;
    const bool voice = classifyFrameVoice(frame, cfg_.frameSamples, rms);

    FrameMeta meta;
    meta.samples.assign(frame, frame + cfg_.frameSamples);
    meta.rms = rms;
    meta.isVoice = voice;

    if (!inSpeech_) {
        if (!voice) {
            ++idleSilenceFrames_;
            if (idleSilenceFrames_ >= 90) { // >= 1.8s silence -> re-arm fast first-phrase lead-in
                fastLeadInReady_ = true;
                nextIsContinuation_ = false;
                nextLeadingOverlapSamples_ = 0;
            }
        }
        preRoll_.push_back(std::move(meta));
        while (preRoll_.size() > cfg_.preRollFrames + cfg_.onsetSpeechFrames) {
            preRoll_.pop_front();
        }
        if (voice) {
            ++consecutiveVoice_;
            if (consecutiveVoice_ >= cfg_.onsetSpeechFrames) {
                inSpeech_ = true;
                consecutiveSilence_ = 0;
                activeFrames_.clear();
                activeVoiceCount_ = 0;
                for (auto& pr : preRoll_) {
                    if (pr.isVoice) ++activeVoiceCount_;
                    activeFrames_.push_back(std::move(pr));
                }
                preRoll_.clear();
            }
        } else {
            consecutiveVoice_ = 0;
        }
        return;
    }

    // Active speech state
    if (voice) {
        ++activeVoiceCount_;
        consecutiveSilence_ = 0;
    } else {
        ++consecutiveSilence_;
    }
    activeFrames_.push_back(std::move(meta));
    const size_t total = activeFrames_.size();

    // 1. Natural full-stop sentence pause (>= 480 ms silence)
    if (consecutiveSilence_ >= cfg_.fullStopSilenceFrames) {
        if (total >= cfg_.shortMinTotalFrames && activeVoiceCount_ >= cfg_.minActiveVoiceFrames) {
            emitBufferedRange(total, /*overlapKeepFrames=*/0, /*nextContinuation=*/false, /*endedFullPause=*/true, onChunk);
        } else {
            activeFrames_.clear();
            activeVoiceCount_ = 0;
            consecutiveVoice_ = 0;
            consecutiveSilence_ = 0;
            inSpeech_ = false;
            nextIsContinuation_ = false;
            nextLeadingOverlapSamples_ = 0;
        }
        return;
    }

    // 2. Fast first-utterance lead-in (>= 1.04s speech + >= 180ms micro-pause)
    if (fastLeadInReady_ &&
        total >= cfg_.leadInMinTotalFrames &&
        consecutiveSilence_ >= cfg_.leadInSilenceFrames &&
        activeVoiceCount_ >= cfg_.minActiveVoiceFrames) {
        emitBufferedRange(total, /*overlapKeepFrames=*/0, /*nextContinuation=*/true, /*endedFullPause=*/false, onChunk);
        return;
    }

    // 3. Natural phrase / breath pause (>= 1.36s speech + >= 220ms pause)
    if (total >= cfg_.clauseMinTotalFrames &&
        consecutiveSilence_ >= cfg_.clauseSilenceFrames &&
        activeVoiceCount_ >= cfg_.minActiveVoiceFrames) {
        emitBufferedRange(total, /*overlapKeepFrames=*/0, /*nextContinuation=*/true, /*endedFullPause=*/false, onChunk);
        return;
    }

    // 4. Continuous fast-talker streaming window (1.84s .. 2.36s):
    // Cut at the lowest-energy 60ms syllable valley so captions stream smoothly every ~2s!
    if (total >= cfg_.softMaxFrames) {
        if (consecutiveSilence_ >= 4) {
            emitBufferedRange(total, cfg_.overlapFrames, /*nextContinuation=*/true, /*endedFullPause=*/false, onChunk);
            return;
        }
        if (total >= cfg_.hardMaxFrames) {
            if (total < 6) {
                emitBufferedRange(total, cfg_.overlapFrames, /*nextContinuation=*/true, /*endedFullPause=*/false, onChunk);
                return;
            }
            const size_t softBack = (cfg_.softMaxFrames > 10) ? (cfg_.softMaxFrames - 10) : 1;
            const size_t totalBack = (total > 8) ? (total - 8) : 1;
            const size_t searchBegin = std::max<size_t>(1, std::min(softBack, totalBack));
            const size_t searchEnd   = std::max(searchBegin, total - 4);
            size_t bestCut = total - 2;
            float lowestWindowRms = 1e9f;
            for (size_t i = searchBegin; i <= searchEnd && i + 1 < total; ++i) {
                const float wRms = activeFrames_[i - 1].rms + activeFrames_[i].rms + activeFrames_[i + 1].rms;
                if (wRms < lowestWindowRms) {
                    lowestWindowRms = wRms;
                    bestCut = i + 1;
                }
            }
            emitBufferedRange(bestCut, cfg_.overlapFrames, /*nextContinuation=*/true, /*endedFullPause=*/false, onChunk);
            return;
        }
    }
}

void VadClauseChunker::feedPcm16(const int16_t* samples, size_t count, const ChunkEmitFn& onChunk) {
    if (!samples || count == 0) return;
    size_t idx = 0;

    if (!partialFrame_.empty()) {
        const size_t need = cfg_.frameSamples - partialFrame_.size();
        const size_t take = std::min(need, count);
        partialFrame_.insert(partialFrame_.end(), samples, samples + take);
        idx += take;
        if (partialFrame_.size() == cfg_.frameSamples) {
            processSingleFrame(partialFrame_.data(), onChunk);
            partialFrame_.clear();
        }
    }

    while (idx + cfg_.frameSamples <= count) {
        processSingleFrame(samples + idx, onChunk);
        idx += cfg_.frameSamples;
    }

    if (idx < count) {
        partialFrame_.insert(partialFrame_.end(), samples + idx, samples + count);
    }
}

void VadClauseChunker::flush(const ChunkEmitFn& onChunk) {
    if (inSpeech_ && activeFrames_.size() >= cfg_.shortMinTotalFrames &&
        activeVoiceCount_ >= cfg_.minActiveVoiceFrames) {
        emitBufferedRange(activeFrames_.size(), /*overlapKeepFrames=*/0, /*nextContinuation=*/false, /*endedFullPause=*/true, onChunk);
    }
    reset();
}

} // namespace hoverdict
