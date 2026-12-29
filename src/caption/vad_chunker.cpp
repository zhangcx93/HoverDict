#include "caption/vad_chunker.h"

#include <algorithm>
#include <cmath>

namespace hoverdict {

void VoiceBandFrameDetector::reset() {
    hpPrevIn = 0.0f;
    hpPrevOut = 0.0f;
    lpPrevOut = 0.0f;
    noiseFloorRms = 0.0014f;
}

bool VoiceBandFrameDetector::classifyFrame(const int16_t* frame, size_t n, bool inSpeech, float& outRms) {
    outRms = 0.0f;
    if (!frame || n == 0) return false;

    // Tier 1: Hard audible floor (-53 dBFS RMS / peak < 120). Matches RealtimeCaptionSession
    // sensitivity so calm/moderate-volume video playback is never clipped at session startup,
    // while still ignoring digital silence and sub-audible noise floor hiss.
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
    if (peak < 120 || outRms < 0.0022f) {
        hpPrevIn = 0.0f;
        hpPrevOut = 0.0f;
        lpPrevOut = 0.0f;
        noiseFloorRms = std::max(0.0012f, noiseFloorRms * 0.992f + outRms * 0.008f);
        return false;
    }

    // Tier 2: Human voice band (~98 Hz - 3700 Hz @ 16 kHz) + Zero-Crossing Rate (ZCR).
    // Preserves deep bass/baritone fundamentals down to ~80 Hz (ZCR >= 0.0095) and high-frequency
    // unvoiced sibilants (/s/, /sh/, /f/, /th/) above ambient floor while rejecting 50/60 Hz AC hum.
    constexpr float kHpAlpha = 0.963f;
    constexpr float kLpAlpha = 0.640f;
    double bandSq = 0.0;
    size_t zeroCrossings = 0;
    float prevBand = lpPrevOut;

    for (size_t i = 0; i < n; ++i) {
        const float x = static_cast<float>(frame[i]) / 32768.0f;
        const float hp = kHpAlpha * (hpPrevOut + x - hpPrevIn);
        hpPrevIn = x;
        hpPrevOut = hp;
        const float bp = lpPrevOut + kLpAlpha * (hp - lpPrevOut);
        lpPrevOut = bp;

        bandSq += static_cast<double>(bp) * static_cast<double>(bp);
        if ((bp >= 0.0f && prevBand < 0.0f) || (bp < 0.0f && prevBand >= 0.0f)) {
            ++zeroCrossings;
        }
        prevBand = bp;
    }

    const float bandRms = static_cast<float>(std::sqrt(bandSq / static_cast<double>(n)));
    const float bandRatio = bandRms / std::max(outRms, 1e-5f);
    const float zcr = static_cast<float>(zeroCrossings) / static_cast<float>(n);

    const float dynThresh = std::clamp(noiseFloorRms * (inSpeech ? 1.85f : 2.35f), 0.0030f, 0.036f);
    const bool voicedFormant = (bandRms >= dynThresh) && (bandRatio >= 0.28f) &&
                               (zcr >= 0.0095f && zcr <= 0.62f);
    const bool unvoicedSibilant = (zcr > 0.62f && zcr <= 0.88f) && (bandRatio >= 0.15f) &&
                                  (std::max(bandRms, outRms * 0.55f) >= dynThresh * (inSpeech ? 1.10f : 1.35f));
    const bool isVoice = voicedFormant || unvoicedSibilant;

    if (!isVoice && !inSpeech) {
        if (bandRms < noiseFloorRms) {
            noiseFloorRms = std::max(0.0012f, noiseFloorRms * 0.72f + bandRms * 0.28f);
        } else {
            noiseFloorRms = std::min(0.025f, noiseFloorRms * 0.996f + bandRms * 0.004f);
        }
    } else if (inSpeech && bandRms < 0.018f) {
        // Fast downward recovery across sudden loud->quiet scene cuts; gentle upward tracking on steady BGM.
        const float rate = (bandRms < noiseFloorRms) ? 0.16f : 0.0015f;
        noiseFloorRms = std::clamp(noiseFloorRms * (1.0f - rate) + std::min(bandRms, 0.016f) * rate, 0.0012f, 0.016f);
    }
    return isVoice;
}

VadClauseChunker::VadClauseChunker(VadChunkConfig cfg) : cfg_(cfg) {
    if (cfg_.frameSamples < 80) cfg_.frameSamples = 320;
    partialFrame_.reserve(cfg_.frameSamples);
}

void VadClauseChunker::reset() {
    partialFrame_.clear();
    preRoll_.clear();
    activeFrames_.clear();
    detector_.reset();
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
    return detector_.classifyFrame(frame, n, inSpeech_, outRms);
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

    // Require >= cfg_.minActiveVoiceFrames of genuinely audible voiced speech (meanVoicedRms >= 0.0030)
    bool emitted = false;
    size_t trimmedEnd = nFrames;
    if (voicedInSlice >= cfg_.minActiveVoiceFrames && meanVoicedRms >= 0.0030f && onChunk) {
        // Never trim trailing silence on overlap-carrying mid-speech cuts (would shift `nextLeadingOverlapSamples_` off real audio).
        if (overlapKeepFrames == 0) {
            while (trimmedEnd > cfg_.minActiveVoiceFrames + 7 && !activeFrames_[trimmedEnd - 1].isVoice) {
                bool allTailSilent = true;
                for (size_t k = trimmedEnd - 7; k < trimmedEnd; ++k) {
                    if (activeFrames_[k].isVoice) { allTailSilent = false; break; }
                }
                if (!allTailSilent) break;
                --trimmedEnd;
            }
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
        onChunk(std::move(chunk));
        emitted = true;
        fastLeadInReady_ = endedFullPause;
        idleSilenceFrames_ = 0;
    }

    if (overlapKeepFrames > 0 && nFrames <= activeFrames_.size() && emitted) {
        const size_t keepStart = (nFrames > overlapKeepFrames) ? (nFrames - overlapKeepFrames) : 0;
        const size_t keptOverlapFrames = nFrames - keepStart;
        std::vector<FrameMeta> remaining;
        remaining.reserve(activeFrames_.size() - keepStart);
        for (size_t i = keepStart; i < activeFrames_.size(); ++i) {
            activeFrames_[i].emittedInPrevChunk = (i < trimmedEnd);
            remaining.push_back(std::move(activeFrames_[i]));
        }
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
        for (auto& fm : remaining) fm.emittedInPrevChunk = false;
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
        const size_t tailKeep = emitted ? cfg_.preRollFrames : 4u;
        const size_t minStart = emitted ? trimmedEnd : 0u;
        const size_t seedStart = std::max(
            minStart, (activeFrames_.size() > tailKeep) ? (activeFrames_.size() - tailKeep) : 0u);
        for (size_t i = seedStart; i < activeFrames_.size(); ++i) {
            activeFrames_[i].emittedInPrevChunk = (emitted && i < trimmedEnd);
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

    if (!inSpeech_) {
        if (!voice) {
            ++idleSilenceFrames_;
            if (idleSilenceFrames_ >= 90) { // >= 1.8s silence -> re-arm fast first-phrase lead-in
                fastLeadInReady_ = true;
                nextIsContinuation_ = false;
                nextLeadingOverlapSamples_ = 0;
            }
        }
        const size_t maxPreRoll = cfg_.preRollFrames + cfg_.onsetSpeechFrames;
        if (preRoll_.size() >= maxPreRoll && maxPreRoll > 0) {
            FrameMeta recycled = std::move(preRoll_.front());
            preRoll_.pop_front();
            while (preRoll_.size() >= maxPreRoll) preRoll_.pop_front();
            recycled.samples.assign(frame, frame + cfg_.frameSamples);
            recycled.rms = rms;
            recycled.isVoice = voice;
            recycled.emittedInPrevChunk = false;
            preRoll_.push_back(std::move(recycled));
        } else if (maxPreRoll > 0) {
            FrameMeta meta;
            meta.samples.assign(frame, frame + cfg_.frameSamples);
            meta.rms = rms;
            meta.isVoice = voice;
            preRoll_.push_back(std::move(meta));
        }
        if (voice) {
            ++consecutiveVoice_;
            if (consecutiveVoice_ >= cfg_.onsetSpeechFrames) {
                inSpeech_ = true;
                consecutiveSilence_ = 0;
                activeFrames_.clear();
                activeVoiceCount_ = 0;
                size_t preRollOverlapFrames = 0;
                for (auto& pr : preRoll_) {
                    if (pr.isVoice) ++activeVoiceCount_;
                    if (pr.emittedInPrevChunk) ++preRollOverlapFrames;
                    pr.emittedInPrevChunk = false;
                    activeFrames_.push_back(std::move(pr));
                }
                preRoll_.clear();
                nextLeadingOverlapSamples_ = preRollOverlapFrames * cfg_.frameSamples;
            }
        } else {
            consecutiveVoice_ = 0;
        }
        return;
    }

    // Active speech state
    FrameMeta meta;
    meta.samples.assign(frame, frame + cfg_.frameSamples);
    meta.rms = rms;
    meta.isVoice = voice;
    if (voice) {
        ++activeVoiceCount_;
        consecutiveSilence_ = 0;
    } else {
        ++consecutiveSilence_;
    }
    activeFrames_.push_back(std::move(meta));
    const size_t total = activeFrames_.size();

    // 1. Natural full-stop sentence pause (>= cfg_.fullStopSilenceFrames)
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

    // 2. Fast first-utterance lead-in (>= cfg_.leadInMinTotalFrames + >= cfg_.leadInSilenceFrames)
    if (fastLeadInReady_ &&
        total >= cfg_.leadInMinTotalFrames &&
        consecutiveSilence_ >= cfg_.leadInSilenceFrames &&
        activeVoiceCount_ >= cfg_.minActiveVoiceFrames) {
        emitBufferedRange(total, /*overlapKeepFrames=*/0, /*nextContinuation=*/true, /*endedFullPause=*/false, onChunk);
        return;
    }

    // 3. Natural phrase / breath pause (>= cfg_.clauseMinTotalFrames + >= cfg_.clauseSilenceFrames)
    if (total >= cfg_.clauseMinTotalFrames &&
        consecutiveSilence_ >= cfg_.clauseSilenceFrames &&
        activeVoiceCount_ >= cfg_.minActiveVoiceFrames) {
        emitBufferedRange(total, /*overlapKeepFrames=*/0, /*nextContinuation=*/true, /*endedFullPause=*/false, onChunk);
        return;
    }

    // 4. Continuous fast-talker streaming window (cfg_.softMaxFrames .. cfg_.hardMaxFrames):
    // Cut on >= 80ms micro-pause or at the lowest-energy 60ms syllable valley.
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
    const size_t minTotal = nextIsContinuation_
        ? 8u
        : std::min(cfg_.shortMinTotalFrames, cfg_.minActiveVoiceFrames);
    const size_t minVoice = nextIsContinuation_ ? 5u : cfg_.minActiveVoiceFrames;
    if (inSpeech_ && activeFrames_.size() >= minTotal && activeVoiceCount_ >= minVoice) {
        emitBufferedRange(activeFrames_.size(), /*overlapKeepFrames=*/0, /*nextContinuation=*/false, /*endedFullPause=*/true, onChunk);
    }
    reset();
}

} // namespace hoverdict
