#include "caption/local_speech_stream.h"
#include "ai/ai_chat_transport.h"
#include "ai/http_client.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstdio>

namespace hoverdict {

namespace {

std::string truncateTailUtf8Clean(const std::string& text, size_t maxBytes) {
    const std::string t = trimAscii(text);
    if (t.size() <= maxBytes) return t;
    size_t start = t.size() - maxBytes;
    while (start < t.size() && (static_cast<unsigned char>(t[start]) & 0xC0u) == 0x80u) {
        ++start;
    }
    // Snap forward to next whitespace when slicing an ASCII word so we never feed half a word
    if (start > 0 && start < t.size() && static_cast<unsigned char>(t[start]) < 0x80u && t[start] != ' ') {
        const size_t sp = t.find(' ', start);
        if (sp != std::string::npos && sp + 1 < t.size() && (t.size() - (sp + 1)) >= 16) {
            start = sp + 1;
        }
    }
    return trimAscii(t.substr(start));
}

bool executeLocalSpeechMultipartFallback(const std::string& chatOrBaseEndpoint,
                                         const std::string& modelAlias,
                                         const EncodedAudioChunk& wav,
                                         const std::string& promptHint,
                                         int timeoutMs,
                                         const std::atomic<bool>* cancelFlag,
                                         std::string& outTranscript,
                                         std::string& outError) {
    outTranscript.clear();
    outError.clear();
    const std::string base = ai_detail::extractEndpointBaseForApi(ai_detail::normalizeEndpointUrl(chatOrBaseEndpoint));
    if (base.empty()) {
        outError = "Invalid local speech endpoint URL";
        return false;
    }
    const std::string url = base + "/v1/audio/transcriptions";
    const std::string boundary = "----HoverDictLocalSpeechBoundary8d3f1c7a";

    std::string body;
    body.reserve(wav.bytes.size() + 1024);
    auto addField = [&](const char* name, const std::string& val) {
        body += "--" + boundary + "\r\n";
        body += std::string("Content-Disposition: form-data; name=\"") + name + "\"\r\n\r\n";
        body += val + "\r\n";
    };
    addField("model", modelAlias);
    addField("response_format", "json");
    addField("temperature", "0");
    if (!promptHint.empty()) addField("prompt", promptHint);

    body += "--" + boundary + "\r\n";
    body += "Content-Disposition: form-data; name=\"file\"; filename=\"speech.wav\"\r\n";
    body += "Content-Type: audio/wav\r\n\r\n";
    body.append(reinterpret_cast<const char*>(wav.bytes.data()), wav.bytes.size());
    body += "\r\n--" + boundary + "--\r\n";

    const std::string hdrs = "Content-Type: multipart/form-data; boundary=" + boundary + "\r\n";
    HttpResponse resp = httpPostJson(url, body, "", timeoutMs, cancelFlag, hdrs);
    if (!resp.ok()) {
        outError = resp.error.empty() ? ai_detail::extractApiErrorMessage(resp.statusCode, resp.body) : resp.error;
        return false;
    }
    JsonValue j;
    if (JsonValue::parse(resp.body, j) && j.isObject() && j.get("text").isString()) {
        outTranscript = sanitizeCaptionTranscript(j.get("text").asString());
        return true;
    }
    const std::string trimmed = trimAscii(resp.body);
    const std::string headLow = toLowerAscii(trimmed.substr(0, std::min<size_t>(32, trimmed.size())));
    if (headLow.rfind("<!doctype", 0) == 0 || headLow.rfind("<html", 0) == 0 ||
        (!trimmed.empty() && trimmed.front() == '{')) {
        outError = "Unexpected local transcription response";
        return false;
    }
    outTranscript = sanitizeCaptionTranscript(trimmed);
    return true;
}

} // namespace

std::string buildLocalAsrSystemContext(const std::string& asrContextHint,
                                       const std::string& priorTranscriptTail,
                                       size_t maxBytes) {
    if (maxBytes == 0) return {};
    const std::string hint = trimAscii(truncateUtf8Bytes(trimAscii(asrContextHint), std::min<size_t>(180, maxBytes)));
    const size_t tailBudget = hint.empty()
        ? std::min<size_t>(200, maxBytes)
        : ((maxBytes > hint.size() + 24) ? std::min<size_t>(160, maxBytes - hint.size() - 1) : 0);
    const std::string tail = (tailBudget >= 24) ? truncateTailUtf8Clean(priorTranscriptTail, tailBudget) : std::string{};

    if (hint.empty()) return tail;
    if (tail.empty()) return hint;
    return hint + "\n" + tail;
}

bool isLocalAsrSystemPromptEcho(const std::string& rawTranscript,
                                const std::string& asrContextHint,
                                const std::string& systemContext) {
    const std::string normOut = normalizeCaptionCompareKey(rawTranscript);
    if (normOut.empty()) return false;
    if (!systemContext.empty()) {
        const std::string normSys = normalizeCaptionCompareKey(systemContext);
        if (!normSys.empty() && normOut == normSys) return true;
    }
    if (!asrContextHint.empty()) {
        const std::string normHint = normalizeCaptionCompareKey(asrContextHint);
        if (normHint.size() >= 8 && normOut == normHint) return true;
    }
    return false;
}

LocalSpeechAudioWindow::LocalSpeechAudioWindow(LocalSpeechWindowConfig cfg) : cfg_(cfg) {
    if (cfg_.frameSamples < 80) cfg_.frameSamples = 320;
    if (cfg_.endPauseSilenceFrames < 10) cfg_.endPauseSilenceFrames = 40;
    if (cfg_.leadInMinFrames < 8) cfg_.leadInMinFrames = 28;
    if (cfg_.redecodeStepFrames < 6) cfg_.redecodeStepFrames = 28;
    if (cfg_.softSlideFrames < 80) cfg_.softSlideFrames = 450;
    if (cfg_.hardSlideFrames < cfg_.softSlideFrames + 20) cfg_.hardSlideFrames = cfg_.softSlideFrames + 80;
    if (cfg_.keepAfterSlideFrames >= cfg_.softSlideFrames) {
        cfg_.keepAfterSlideFrames = cfg_.softSlideFrames / 2;
    }
    effectiveStepFrames_ = cfg_.redecodeStepFrames;
    effectiveSoftSlideFrames_ = cfg_.softSlideFrames;
    effectiveHardSlideFrames_ = cfg_.hardSlideFrames;
    effectiveKeepAfterSlideFrames_ = cfg_.keepAfterSlideFrames;
    partialFrame_.reserve(cfg_.frameSamples);
}

void LocalSpeechAudioWindow::reset() {
    detector_.reset();
    partialFrame_.clear();
    preRoll_.clear();
    activeFrames_.clear();
    pendingFinals_.clear();
    inUtterance_ = false;
    totalFramesInUtt_ = 0;
    totalVoicedInUtt_ = 0;
    activeVoicedCount_ = 0;
    consecutiveVoice_ = 0;
    consecutiveSilence_ = 0;
    lastSnapUttId_ = 0;
    lastSnapTotalFrames_ = 0;
    lastSnapVoicedFrames_ = 0;
    lastSnapTrailSilence_ = 0;
    hasCachedInterim_ = false;
    cachedInterimUttId_ = 0;
    cachedInterimVoiced_ = 0;
    cachedInterimTrailSil_ = 0;
    cachedInterimText_.clear();
    committedRatioUttId_ = 0;
    committedRatioSnapTotalFrames_ = 0;
    committedRatioSnapWindowFrames_ = 0;
    committedRatio_ = 0.0;
}

void LocalSpeechAudioWindow::adaptToDecodeLatencyMs(uint64_t decodeMs) {
    const double d = static_cast<double>(std::clamp<uint64_t>(decodeMs, 20ULL, 12000ULL));
    emaDecodeMs_ = (emaDecodeMs_ <= 1.0) ? d : (emaDecodeMs_ * 0.65 + d * 0.35);

    if (emaDecodeMs_ <= 450.0) {
        effectiveStepFrames_ = cfg_.redecodeStepFrames;
        effectiveSoftSlideFrames_ = cfg_.softSlideFrames;
        effectiveHardSlideFrames_ = cfg_.hardSlideFrames;
        effectiveKeepAfterSlideFrames_ = cfg_.keepAfterSlideFrames;
    } else if (emaDecodeMs_ <= 1200.0) {
        effectiveStepFrames_ = std::max(cfg_.redecodeStepFrames, static_cast<size_t>(42)); // ~840 ms
        effectiveSoftSlideFrames_ = std::min(cfg_.softSlideFrames, static_cast<size_t>(400)); // 8.0 s
        effectiveHardSlideFrames_ = std::min(cfg_.hardSlideFrames, static_cast<size_t>(500)); // 10.0 s
        effectiveKeepAfterSlideFrames_ = std::min(cfg_.keepAfterSlideFrames, static_cast<size_t>(200)); // 4.0 s
    } else {
        effectiveStepFrames_ = std::max(cfg_.redecodeStepFrames, static_cast<size_t>(60)); // 1.2 s
        effectiveSoftSlideFrames_ = std::min(cfg_.softSlideFrames, static_cast<size_t>(300)); // 6.0 s
        effectiveHardSlideFrames_ = std::min(cfg_.hardSlideFrames, static_cast<size_t>(380)); // 7.6 s
        effectiveKeepAfterSlideFrames_ = std::min(cfg_.keepAfterSlideFrames, static_cast<size_t>(150)); // 3.0 s
    }
    if (effectiveKeepAfterSlideFrames_ >= effectiveSoftSlideFrames_) {
        effectiveKeepAfterSlideFrames_ = effectiveSoftSlideFrames_ / 2;
    }
}

float LocalSpeechAudioWindow::computeMeanVoicedRms(size_t frameCount, size_t& outVoicedCount) const {
    outVoicedCount = 0;
    double sum = 0.0;
    const size_t n = std::min(frameCount, activeFrames_.size());
    for (size_t i = 0; i < n; ++i) {
        if (activeFrames_[i].isVoice) {
            ++outVoicedCount;
            sum += activeFrames_[i].rms;
        }
    }
    return (outVoicedCount > 0) ? static_cast<float>(sum / static_cast<double>(outVoicedCount)) : 0.0f;
}

size_t LocalSpeechAudioWindow::trimExcessTrailingSilence(size_t frameCount) const {
    size_t end = std::min(frameCount, activeFrames_.size());
    const size_t pad = cfg_.tailSilenceKeepFrames;
    while (end > cfg_.minActiveVoiceFrames + pad && !activeFrames_[end - 1].isVoice) {
        bool allTailSilent = true;
        for (size_t k = end - pad; k < end; ++k) {
            if (activeFrames_[k].isVoice) { allTailSilent = false; break; }
        }
        if (!allTailSilent) break;
        --end;
    }
    return end;
}

void LocalSpeechAudioWindow::buildNormalizedPcm(size_t frameCount, std::vector<int16_t>& outPcm) const {
    const size_t n = std::min(frameCount, activeFrames_.size());
    outPcm.clear();
    outPcm.reserve(n * cfg_.frameSamples);
    for (size_t i = 0; i < n; ++i) {
        outPcm.insert(outPcm.end(), activeFrames_[i].samples.begin(), activeFrames_[i].samples.end());
    }
    normalizeSpeechPcm16Chunk(outPcm);
}

void LocalSpeechAudioWindow::pushPendingFinal(LocalAsrDecodeTask&& task) {
    while (pendingFinals_.size() >= cfg_.maxPendingFinals) {
        pendingFinals_.pop_front();
    }
    pendingFinals_.push_back(std::move(task));
}

void LocalSpeechAudioWindow::finalizeActiveUtterance() {
    if (!inUtterance_ || activeFrames_.empty()) {
        inUtterance_ = false;
        activeFrames_.clear();
        activeVoicedCount_ = 0;
        consecutiveVoice_ = 0;
        consecutiveSilence_ = 0;
        return;
    }

    size_t voiced = 0;
    const float meanRms = computeMeanVoicedRms(activeFrames_.size(), voiced);
    if (voiced >= cfg_.minActiveVoiceFrames && meanRms >= 0.0032f) {
        const bool canReuseZeroCost =
            hasCachedInterim_ &&
            cachedInterimUttId_ == utteranceId_ &&
            cachedInterimVoiced_ == totalVoicedInUtt_ &&
            cachedInterimTrailSil_ >= cfg_.minTrailSilenceForReuse &&
            !cachedInterimText_.empty();

        LocalAsrDecodeTask task;
        task.utteranceId = utteranceId_;
        task.totalFramesAtSnap = totalFramesInUtt_;
        task.totalVoicedAtSnap = totalVoicedInUtt_;
        task.trailingSilenceFrames = consecutiveSilence_;
        task.isFinal = true;
        if (canReuseZeroCost) {
            task.reuseCachedTranscript = true;
            task.cachedFinalTranscript = cachedInterimText_;
        } else {
            const size_t trimmedEnd = trimExcessTrailingSilence(activeFrames_.size());
            buildNormalizedPcm(trimmedEnd, task.pcm16Mono);
        }
        pushPendingFinal(std::move(task));
    }

    preRoll_.clear();
    const size_t seedStart = (activeFrames_.size() > 4) ? (activeFrames_.size() - 4) : 0;
    for (size_t i = seedStart; i < activeFrames_.size(); ++i) {
        preRoll_.push_back(std::move(activeFrames_[i]));
    }
    activeFrames_.clear();
    activeVoicedCount_ = 0;
    consecutiveVoice_ = 0;
    consecutiveSilence_ = 0;
    inUtterance_ = false;
    hasCachedInterim_ = false;
    cachedInterimText_.clear();
    committedRatioUttId_ = 0;
    committedRatioSnapTotalFrames_ = 0;
    committedRatioSnapWindowFrames_ = 0;
    committedRatio_ = 0.0;
}

void LocalSpeechAudioWindow::slideActiveWindow(bool hardCap) {
    const size_t total = activeFrames_.size();
    if (total <= 120) return;

    size_t bestCut = 0;
    bool useCommitCut = false;
    if (committedRatioUttId_ == utteranceId_ && committedRatio_ >= 0.25 &&
        committedRatioSnapWindowFrames_ > 0 && totalFramesInUtt_ >= committedRatioSnapTotalFrames_) {
        const size_t addedSinceSnap = static_cast<size_t>(totalFramesInUtt_ - committedRatioSnapTotalFrames_);
        if (addedSinceSnap < total) {
            const size_t snapEnd = total - addedSinceSnap;
            const size_t estCommittedEnd = static_cast<size_t>(static_cast<double>(snapEnd) * committedRatio_);
            // Keep ~0.9 s (45 frames) of the tail of the last committed sentence + 100% of the
            // uncommitted active tail so `stripCommittedTurnAnchors` aligns cleanly with ZERO lost words.
            if (estCommittedEnd > 55) {
                const size_t targetCut = estCommittedEnd - 45;
                const size_t maxSafeCut = estCommittedEnd - 15;
                const size_t searchBegin = (targetCut > 16) ? (targetCut - 16) : 1;
                const size_t searchEnd = std::min({ total - 80, maxSafeCut, targetCut + 16 });
                if (searchBegin <= searchEnd) {
                    bestCut = targetCut;
                    float lowestRms = 1e9f;
                    for (size_t i = searchBegin; i <= searchEnd && i + 1 < total; ++i) {
                        const float wRms = activeFrames_[i - 1].rms + activeFrames_[i].rms + activeFrames_[i + 1].rms;
                        if (wRms < lowestRms) {
                            lowestRms = wRms;
                            bestCut = i + 1;
                        }
                    }
                    if (bestCut >= 40 && total > bestCut + 80) {
                        useCommitCut = true;
                    }
                }
            }
        }
    }

    if (!useCommitCut) {
        // When no leading sentence is committed yet, skip soft slides so a single long sentence is
        // never chopped in half before it finishes or peels a clause.
        if (!hardCap) return;
        if (total <= effectiveKeepAfterSlideFrames_ + 8) return;

        // Pick lowest-energy 60 ms valley near `(total - keepAfterSlideFrames)` so we never chop a phoneme.
        const size_t targetCut = total - effectiveKeepAfterSlideFrames_;
        const size_t searchHalf = 25; // +/- 500 ms search span
        const size_t searchBegin = (targetCut > searchHalf + 1) ? (targetCut - searchHalf) : 1;
        const size_t searchEnd = std::min(total - 4, targetCut + searchHalf);

        bestCut = targetCut;
        float lowestRms = 1e9f;
        for (size_t i = searchBegin; i <= searchEnd && i + 1 < total; ++i) {
            const float wRms = activeFrames_[i - 1].rms + activeFrames_[i].rms + activeFrames_[i + 1].rms;
            if (wRms < lowestRms) {
                lowestRms = wRms;
                bestCut = i + 1;
            }
        }
    }

    // Safety net for cold-start warmup or ultra-slow CPUs: if no interim decode has ever seen this
    // utterance before sliding, emit the dropped prefix as a finalized slice so zero spoken words are lost.
    if (lastSnapUttId_ != utteranceId_ && bestCut >= cfg_.minActiveVoiceFrames) {
        size_t prefVoiced = 0;
        const float prefRms = computeMeanVoicedRms(bestCut, prefVoiced);
        if (prefVoiced >= cfg_.minActiveVoiceFrames && prefRms >= 0.0032f) {
            LocalAsrDecodeTask safetyTask;
            safetyTask.utteranceId = utteranceId_;
            safetyTask.totalFramesAtSnap = totalFramesInUtt_;
            safetyTask.windowFramesAtSnap = bestCut;
            safetyTask.totalVoicedAtSnap = totalVoicedInUtt_;
            safetyTask.isFinal = true;
            buildNormalizedPcm(bestCut, safetyTask.pcm16Mono);
            pushPendingFinal(std::move(safetyTask));
        }
    }

    activeFrames_.erase(activeFrames_.begin(), activeFrames_.begin() + static_cast<std::ptrdiff_t>(bestCut));
    activeVoicedCount_ = 0;
    for (const auto& f : activeFrames_) {
        if (f.isVoice) ++activeVoicedCount_;
    }
    // Invalidate pre-slide cached interim & commit ratio until a fresh post-slide decode runs.
    hasCachedInterim_ = false;
    cachedInterimText_.clear();
    committedRatioUttId_ = 0;
    committedRatioSnapTotalFrames_ = 0;
    committedRatioSnapWindowFrames_ = 0;
    committedRatio_ = 0.0;
}

void LocalSpeechAudioWindow::processSingleFrame(const int16_t* frame) {
    float rms = 0.0f;
    const bool voice = detector_.classifyFrame(frame, cfg_.frameSamples, inUtterance_, rms);

    Frame meta;
    meta.samples.assign(frame, frame + cfg_.frameSamples);
    meta.rms = rms;
    meta.isVoice = voice;

    if (!inUtterance_) {
        preRoll_.push_back(std::move(meta));
        while (preRoll_.size() > cfg_.preRollFrames + cfg_.onsetSpeechFrames) {
            preRoll_.pop_front();
        }
        if (voice) {
            ++consecutiveVoice_;
            if (consecutiveVoice_ >= cfg_.onsetSpeechFrames) {
                inUtterance_ = true;
                ++utteranceId_;
                totalFramesInUtt_ = 0;
                totalVoicedInUtt_ = 0;
                activeVoicedCount_ = 0;
                consecutiveSilence_ = 0;
                activeFrames_.clear();
                for (auto& pr : preRoll_) {
                    ++totalFramesInUtt_;
                    if (pr.isVoice) {
                        ++activeVoicedCount_;
                        ++totalVoicedInUtt_;
                    }
                    activeFrames_.push_back(std::move(pr));
                }
                preRoll_.clear();
                hasCachedInterim_ = false;
                cachedInterimText_.clear();
                committedRatioUttId_ = 0;
                committedRatioSnapTotalFrames_ = 0;
                committedRatioSnapWindowFrames_ = 0;
                committedRatio_ = 0.0;
            }
        } else {
            consecutiveVoice_ = 0;
        }
        return;
    }

    ++totalFramesInUtt_;
    size_t pauseJustEndedFrames = 0;
    if (voice) {
        pauseJustEndedFrames = consecutiveSilence_;
        ++activeVoicedCount_;
        ++totalVoicedInUtt_;
        consecutiveSilence_ = 0;
    } else {
        ++consecutiveSilence_;
    }
    activeFrames_.push_back(std::move(meta));

    if (consecutiveSilence_ >= cfg_.endPauseSilenceFrames) {
        finalizeActiveUtterance();
        return;
    }

    // Never slide during trailing silence when the speaker might be finishing their sentence!
    // Trigger commit-aware / soft slides only when speech resumes after a micro-pause (or actively
    // continues past the hard ceiling), preventing mid-sentence chops right before finalization.
    const bool hasCommittedPrefix = (committedRatioUttId_ == utteranceId_ && committedRatio_ >= 0.25);
    const size_t proactiveCommitFrames = std::min<size_t>(effectiveSoftSlideFrames_, static_cast<size_t>(375));
    if (voice && hasCommittedPrefix && activeFrames_.size() >= proactiveCommitFrames &&
        (pauseJustEndedFrames >= 4 || activeFrames_.size() >= effectiveSoftSlideFrames_)) {
        slideActiveWindow(/*hardCap=*/false);
    } else if (voice && activeFrames_.size() >= effectiveSoftSlideFrames_ &&
               pauseJustEndedFrames >= cfg_.slideMicroPauseFrames) {
        slideActiveWindow(/*hardCap=*/false);
    } else if ((voice && activeFrames_.size() >= effectiveHardSlideFrames_) ||
               activeFrames_.size() >= effectiveHardSlideFrames_ + cfg_.endPauseSilenceFrames) {
        slideActiveWindow(/*hardCap=*/true);
    }
}

void LocalSpeechAudioWindow::feedPcm16(const int16_t* samples, size_t count) {
    if (!samples || count == 0) return;
    size_t idx = 0;

    if (!partialFrame_.empty()) {
        const size_t need = cfg_.frameSamples - partialFrame_.size();
        const size_t take = std::min(need, count);
        partialFrame_.insert(partialFrame_.end(), samples, samples + take);
        idx += take;
        if (partialFrame_.size() == cfg_.frameSamples) {
            processSingleFrame(partialFrame_.data());
            partialFrame_.clear();
        }
    }

    while (idx + cfg_.frameSamples <= count) {
        processSingleFrame(samples + idx);
        idx += cfg_.frameSamples;
    }

    if (idx < count) {
        partialFrame_.insert(partialFrame_.end(), samples + idx, samples + count);
    }
}

void LocalSpeechAudioWindow::flush() {
    if (inUtterance_) {
        finalizeActiveUtterance();
    }
    partialFrame_.clear();
    preRoll_.clear();
    consecutiveVoice_ = 0;
    consecutiveSilence_ = 0;
}

bool LocalSpeechAudioWindow::hasPendingWork() const {
    if (!pendingFinals_.empty()) return true;
    if (!inUtterance_ || activeVoicedCount_ < cfg_.minActiveVoiceFrames) return false;
    if (lastSnapUttId_ != utteranceId_) {
        return activeFrames_.size() >= cfg_.leadInMinFrames || consecutiveSilence_ >= 8;
    }
    const bool hasNewVoice = (totalVoicedInUtt_ > lastSnapVoicedFrames_);
    const bool needTailSettle =
        (consecutiveSilence_ >= cfg_.minTrailSilenceForReuse && lastSnapTrailSilence_ < cfg_.minTrailSilenceForReuse);
    if (!hasNewVoice && !needTailSettle) return false;
    return (totalFramesInUtt_ >= lastSnapTotalFrames_ + effectiveStepFrames_) ||
           (consecutiveSilence_ >= cfg_.minTrailSilenceForReuse);
}

bool LocalSpeechAudioWindow::tryPopNextTask(LocalAsrDecodeTask& outTask) {
    outTask = LocalAsrDecodeTask{};
    if (!pendingFinals_.empty()) {
        outTask = std::move(pendingFinals_.front());
        pendingFinals_.pop_front();
        return true;
    }
    if (!hasPendingWork()) return false;

    size_t voiced = 0;
    const float meanRms = computeMeanVoicedRms(activeFrames_.size(), voiced);
    if (voiced < cfg_.minActiveVoiceFrames || meanRms < 0.0032f) return false;

    const size_t trimmedEnd = trimExcessTrailingSilence(activeFrames_.size());
    buildNormalizedPcm(trimmedEnd, outTask.pcm16Mono);
    outTask.utteranceId = utteranceId_;
    outTask.totalFramesAtSnap = totalFramesInUtt_;
    outTask.windowFramesAtSnap = trimmedEnd;
    outTask.totalVoicedAtSnap = totalVoicedInUtt_;
    outTask.trailingSilenceFrames = consecutiveSilence_;
    outTask.isFinal = false;

    lastSnapUttId_ = utteranceId_;
    lastSnapTotalFrames_ = totalFramesInUtt_;
    lastSnapVoicedFrames_ = totalVoicedInUtt_;
    lastSnapTrailSilence_ = consecutiveSilence_;
    return true;
}

void LocalSpeechAudioWindow::recordInterimResult(uint64_t utteranceId,
                                                 uint64_t voicedFramesAtSnap,
                                                 size_t trailingSilenceAtSnap,
                                                 const std::string& transcript) {
    if (!inUtterance_ || utteranceId_ != utteranceId || transcript.empty()) return;
    hasCachedInterim_ = true;
    cachedInterimUttId_ = utteranceId;
    cachedInterimVoiced_ = voicedFramesAtSnap;
    cachedInterimTrailSil_ = trailingSilenceAtSnap;
    cachedInterimText_ = transcript;
}

void LocalSpeechAudioWindow::recordCommittedPrefixRatio(uint64_t utteranceId,
                                                        uint64_t snapTotalFrames,
                                                        size_t snapWindowFrames,
                                                        double ratio) {
    if (!inUtterance_ || utteranceId_ != utteranceId || snapWindowFrames == 0) return;
    if (snapTotalFrames > totalFramesInUtt_) return;
    if (totalFramesInUtt_ - snapTotalFrames >= activeFrames_.size()) return;
    committedRatioUttId_ = utteranceId;
    committedRatioSnapTotalFrames_ = snapTotalFrames;
    committedRatioSnapWindowFrames_ = snapWindowFrames;
    committedRatio_ = std::clamp(ratio, 0.0, 0.90);
}

LocalSpeechStream::LocalSpeechStream() = default;

LocalSpeechStream::~LocalSpeechStream() {
    shutdownBlocking();
    shutdownWorker();
}

void LocalSpeechStream::setCallbacks(Callbacks cbs) {
    std::lock_guard<std::mutex> lk(cbMu_);
    cbs_ = std::move(cbs);
}

LocalSpeechStream::Callbacks LocalSpeechStream::copyCallbacks() const {
    std::lock_guard<std::mutex> lk(cbMu_);
    return cbs_;
}

void LocalSpeechStream::ensureWorkerStartedLocked() {
    if (workerExit_ || worker_.joinable()) return;
    worker_ = std::thread([this]() { workerLoop(); });
}

void LocalSpeechStream::setEndpointOverrideForTests(const std::string& endpoint,
                                                    const std::string& modelAlias,
                                                    LocalSpeechWindowConfig winCfg) {
    std::lock_guard<std::mutex> lk(mu_);
    testEndpointOverride_ = endpoint;
    testModelOverride_ = modelAlias;
    window_ = LocalSpeechAudioWindow(winCfg);
}

void LocalSpeechStream::configureSession(uint64_t gen,
                                         const AppConfig& cfg,
                                         const InstalledModel& speechModel,
                                         const std::shared_ptr<std::atomic<bool>>& cancelFlag,
                                         bool requestWarmup) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (workerExit_) return;
        const bool newGen = (activeGen_ != gen);
        const bool modelChanged = (speechModel_.modelPath != speechModel.modelPath ||
                                   speechModel_.mmprojPath != speechModel.mmprojPath);
        activeGen_ = gen;
        cfgSnap_ = cfg;
        speechModel_ = speechModel;
        cancelFlag_ = cancelFlag;
        sessionReady_ = true;
        unloadRequested_ = false;
        if (newGen) {
            paused_ = false;
            window_.reset();
            lastDeliveredUttId_ = 0;
            lastDeliveredSnapTotalFrames_ = 0;
            lastDeliveredSnapWindowFrames_ = 0;
        }
        if ((requestWarmup || modelChanged) && testEndpointOverride_.empty()) {
            warmupPending_ = true;
            warmupReqGen_ = gen;
        }
        ensureWorkerStartedLocked();
    }
    cv_.notify_one();
}

bool LocalSpeechStream::pushPcm16(const int16_t* samples, size_t count, bool acceptAudio) {
    bool hearing = false;
    bool notify = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!acceptAudio || paused_ || !sessionReady_ || workerExit_) {
            return false;
        }
        window_.feedPcm16(samples, count);
        hearing = window_.isHearingSpeech();
        notify = window_.hasPendingWork();
    }
    if (notify) cv_.notify_one();
    return hearing;
}

void LocalSpeechStream::updatePromptHint(const std::string& hint) {
    std::lock_guard<std::mutex> lk(mu_);
    cachedPromptHint_ = trimAscii(truncateUtf8Bytes(trimAscii(hint), 200));
}

void LocalSpeechStream::reportCommittedPrefixRatio(uint64_t gen, double ratio) {
    std::lock_guard<std::mutex> lk(mu_);
    if (activeGen_ != gen || lastDeliveredUttId_ == 0 || lastDeliveredSnapWindowFrames_ == 0) return;
    window_.recordCommittedPrefixRatio(lastDeliveredUttId_, lastDeliveredSnapTotalFrames_,
                                       lastDeliveredSnapWindowFrames_, ratio);
}

void LocalSpeechStream::setPaused(bool paused) {
    std::lock_guard<std::mutex> lk(mu_);
    if (paused_ == paused) return;
    paused_ = paused;
    window_.reset();
    lastDeliveredUttId_ = 0;
    lastDeliveredSnapTotalFrames_ = 0;
    lastDeliveredSnapWindowFrames_ = 0;
}

void LocalSpeechStream::flushActiveSpeech() {
    bool notify = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        window_.flush();
        notify = window_.hasPendingWork();
    }
    if (notify) cv_.notify_one();
}

void LocalSpeechStream::resetWindow() {
    std::lock_guard<std::mutex> lk(mu_);
    window_.reset();
    lastDeliveredUttId_ = 0;
    lastDeliveredSnapTotalFrames_ = 0;
    lastDeliveredSnapWindowFrames_ = 0;
}

void LocalSpeechStream::requestStopAndUnload(uint64_t newGen) {
    speechRuntime_.requestAbort();
    {
        std::lock_guard<std::mutex> lk(mu_);
        activeGen_ = newGen;
        unloadReqGen_ = newGen;
        sessionReady_ = false;
        paused_ = false;
        warmupPending_ = false;
        window_.reset();
        lastDeliveredUttId_ = 0;
        lastDeliveredSnapTotalFrames_ = 0;
        lastDeliveredSnapWindowFrames_ = 0;
        if (worker_.joinable() || speechRuntime_.isRunning()) {
            unloadRequested_ = true;
        }
    }
    cv_.notify_all();
}

void LocalSpeechStream::shutdownBlocking() {
    speechRuntime_.requestAbort();
    {
        std::unique_lock<std::mutex> lk(mu_);
        sessionReady_ = false;
        paused_ = false;
        warmupPending_ = false;
        unloadRequested_ = false;
        window_.reset();
        cv_.notify_all();
        idleCv_.wait(lk, [&]() {
            return !workerBusy_ && !warmupPending_ && !unloadRequested_;
        });
    }
    speechRuntime_.stopImmediate();
}

void LocalSpeechStream::shutdownWorker() {
    speechRuntime_.requestAbort();
    {
        std::lock_guard<std::mutex> lk(mu_);
        workerExit_ = true;
        sessionReady_ = false;
        warmupPending_ = false;
        unloadRequested_ = false;
        window_.reset();
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
    setCallbacks({});
}

bool LocalSpeechStream::hasActiveWork() const {
    if (decoding_.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lk(mu_);
    return window_.hasPendingWork();
}

void LocalSpeechStream::workerLoop() {
    while (true) {
        bool doUnload = false;
        bool doWarmup = false;
        bool hasTask = false;
        uint64_t gen = 0;
        uint64_t unloadGen = 0;
        uint64_t warmupGen = 0;
        AppConfig cfg;
        InstalledModel speechModel;
        std::shared_ptr<std::atomic<bool>> cancel;
        std::string promptHintSnap;
        std::string testEp, testMd;
        LocalAsrDecodeTask task;

        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [&]() {
                if (workerExit_) return true;
                if (unloadRequested_ || warmupPending_) return true;
                if (sessionReady_ && window_.hasPendingWork()) return true;
                return false;
            });
            if (workerExit_) break;

            if (unloadRequested_) {
                unloadRequested_ = false;
                unloadGen = unloadReqGen_;
                doUnload = true;
            } else if (warmupPending_) {
                warmupPending_ = false;
                warmupGen = warmupReqGen_;
                gen = activeGen_;
                cfg = cfgSnap_;
                speechModel = speechModel_;
                cancel = cancelFlag_;
                doWarmup = true;
            } else if (sessionReady_ && window_.tryPopNextTask(task)) {
                gen = activeGen_;
                cfg = cfgSnap_;
                speechModel = speechModel_;
                cancel = cancelFlag_;
                promptHintSnap = cachedPromptHint_;
                testEp = testEndpointOverride_;
                testMd = testModelOverride_;
                hasTask = true;
            } else {
                continue;
            }
            workerBusy_ = true;
        }

        struct BusyGuard {
            LocalSpeechStream* self = nullptr;
            ~BusyGuard() {
                bool idle = false;
                {
                    std::lock_guard<std::mutex> lk(self->mu_);
                    self->workerBusy_ = false;
                    idle = (!self->warmupPending_ && !self->unloadRequested_);
                }
                if (idle) self->idleCv_.notify_all();
            }
        } busyGuard{ this };

        if (doUnload) {
            bool stillUnload = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                stillUnload = (activeGen_ == unloadGen);
            }
            if (stillUnload) {
                speechRuntime_.stopImmediate();
            }
            continue;
        }

        const Callbacks cbs = copyCallbacks();
        if (!cancel || cancel->load(std::memory_order_acquire)) continue;

        if (doWarmup) {
            if (warmupGen == gen) {
                std::string ep, alias, err;
                const bool ok = speechRuntime_.ensureReady(
                    cfg, speechModel, cancel.get(),
                    [&](const std::string& st) {
                        if (cbs.onStatus) cbs.onStatus(gen, /*warming=*/true, /*isErr=*/false, st, false);
                    },
                    ep, alias, err);
                if (cbs.onStatus) {
                    if (ok) cbs.onStatus(gen, /*warming=*/false, /*isErr=*/false, {}, /*resetListening=*/true);
                    else if (err != "Cancelled") cbs.onStatus(gen, /*warming=*/false, /*isErr=*/true, err, false);
                    else cbs.onStatus(gen, /*warming=*/false, /*isErr=*/false, {}, false);
                }
            }
            continue;
        }

        if (!hasTask) continue;

        // Zero-cost finalization fast path: interim pass already decoded all voiced frames with clean tail silence!
        if (task.reuseCachedTranscript && !task.cachedFinalTranscript.empty()) {
            if (cbs.onFinalTranscript) {
                cbs.onFinalTranscript(gen, task.cachedFinalTranscript);
            }
            continue;
        }
        if (task.pcm16Mono.empty()) continue;

        decoding_.store(true, std::memory_order_release);
        struct DecodeGuard {
            std::atomic<bool>* flag;
            ~DecodeGuard() { flag->store(false, std::memory_order_release); }
        } decodeGuard{ &decoding_ };

        std::string speechEp, speechAlias, speechErr;
        if (!testEp.empty()) {
            speechEp = testEp;
            speechAlias = testMd.empty() ? "qwen3-asr" : testMd;
        } else if (!speechRuntime_.ensureReady(
                       cfg, speechModel, cancel.get(),
                       [&](const std::string& st) {
                           if (cbs.onStatus) cbs.onStatus(gen, /*warming=*/true, /*isErr=*/false, st, false);
                       },
                       speechEp, speechAlias, speechErr)) {
            if (cbs.onStatus && speechErr != "Cancelled") {
                cbs.onStatus(gen, /*warming=*/false, /*isErr=*/true, speechErr, false);
            }
            continue;
        }
        if (cancel->load(std::memory_order_acquire)) continue;

        std::string asrHint = promptHintSnap;
        std::string priorTail;
        if (cbs.queryContext) {
            std::string queriedHint;
            cbs.queryContext(gen, queriedHint, priorTail);
            if (!queriedHint.empty()) asrHint = std::move(queriedHint);
        }
        const std::string sysCtx = buildLocalAsrSystemContext(asrHint, priorTail, 280);

        EncodedAudioChunk wav;
        encodePcm16MonoToWav(task.pcm16Mono.data(), task.pcm16Mono.size(), kCaptionSampleRate, wav.bytes);
        wav.mimeType = "audio/wav";
        wav.formatTag = "wav";
        wav.fileExt = "wav";

        const double clipSec = static_cast<double>(task.pcm16Mono.size()) / static_cast<double>(kCaptionSampleRate);
        const int timeoutMs = std::clamp(cfg.ai.timeoutMs, 6000, 15000);

        ai_detail::ChatCallRequest asrReq;
        asrReq.endpoint = speechEp;
        asrReq.model = speechAlias;
        if (!sysCtx.empty()) asrReq.systemPrompt = sysCtx;
        asrReq.audioBytes = &wav.bytes;
        asrReq.audioMimeType = "audio/wav";
        asrReq.audioFormatTag = "wav";
        asrReq.maxTokens = 320;
        asrReq.timeoutMs = timeoutMs;
        asrReq.cancelFlag = cancel.get();
        asrReq.schema = ai_detail::AiJsonSchemaKind::None;
        asrReq.allowLocalTransientRetry = true;
        asrReq.allowHedge = false;

        const uint64_t t0 = platform::monotonicMs();
        std::string acc;
        ai_detail::ChatCallResponse resp = ai_detail::executeChatCompletionStream(
            asrReq, [&](const std::string& delta) { acc += delta; });

        std::string transcript;
        std::string decodeErr;
        if (!resp.ok) {
            if (!executeLocalSpeechMultipartFallback(speechEp, speechAlias, wav, sysCtx, timeoutMs,
                                                     cancel.get(), transcript, decodeErr)) {
                if (decodeErr.empty()) decodeErr = resp.error;
            }
        } else {
            transcript = sanitizeCaptionTranscript(acc.empty() ? resp.assistantText : acc);
        }

        const uint64_t elapsedMs = platform::monotonicMs() - t0;
        if (cancel->load(std::memory_order_acquire)) continue;

        {
            std::lock_guard<std::mutex> lk(mu_);
            if (activeGen_ != gen) continue;
            window_.adaptToDecodeLatencyMs(elapsedMs);
        }

        if (!decodeErr.empty()) {
            if (decodeErr != "Cancelled" && cbs.onStatus) {
                cbs.onStatus(gen, /*warming=*/false, /*isErr=*/true, decodeErr, false);
            }
            continue;
        }

        if (transcript.empty() ||
            isLocalAsrSystemPromptEcho(transcript, asrHint, sysCtx) ||
            !isPlausibleSpeechForAudioDuration(transcript, {}, clipSec)) {
            continue;
        }

        char durBuf[24];
        std::snprintf(durBuf, sizeof(durBuf), "%.2fs", clipSec);
        logInfo("LiveCaption [LocalSpeech " + speechAlias + "] " +
                (task.isFinal ? "FINAL " : "live ") + "win=" + std::string(durBuf) +
                " latency=" + std::to_string(elapsedMs) + "ms");

        if (task.isFinal) {
            if (cbs.onFinalTranscript) cbs.onFinalTranscript(gen, transcript);
        } else {
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (activeGen_ == gen) {
                    window_.recordInterimResult(task.utteranceId, task.totalVoicedAtSnap,
                                                task.trailingSilenceFrames, transcript);
                    lastDeliveredUttId_ = task.utteranceId;
                    lastDeliveredSnapTotalFrames_ = task.totalFramesAtSnap;
                    lastDeliveredSnapWindowFrames_ = task.windowFramesAtSnap;
                }
            }
            if (cbs.onInterimTranscript) cbs.onInterimTranscript(gen, transcript);
        }
    }
}

} // namespace hoverdict
