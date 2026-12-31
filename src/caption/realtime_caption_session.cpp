#include "caption/realtime_caption_session.h"
#include "common/cancel_signal.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace hoverdict {

namespace {

std::string sanitizeSessionPromptHint(const std::string& raw, RealtimeStreamKind kind) {
    const size_t maxBytes = isGeminiRealtimeKind(kind) ? 1800u : 600u;
    std::string clean = trimAscii(raw);
    if (clean.size() <= maxBytes) return clean;
    clean = trimAscii(truncateUtf8Bytes(clean, maxBytes));
    size_t cut = std::string::npos;
    for (const char* delim : { ",", ";", "\n", "\xEF\xBC\x8C", "\xE3\x80\x81", "\xEF\xBC\x9B" }) {
        const size_t p = clean.rfind(delim);
        if (p != std::string::npos && (cut == std::string::npos || p > cut)) cut = p;
    }
    if (cut != std::string::npos && cut >= 4u) clean = trimAscii(clean.substr(0, cut));
    return clean;
}

} // namespace

RealtimeCaptionSession::RealtimeCaptionSession() = default;

RealtimeCaptionSession::~RealtimeCaptionSession() { stop(); }

std::string RealtimeCaptionSession::activeModelName() const {
    std::lock_guard<std::mutex> lk(metaMu_);
    return activeModelName_;
}

void RealtimeCaptionSession::notifyLoopWake() {
    {
        std::lock_guard<std::mutex> qlk(queueMu_);
        innerWake_ = true;
    }
    queueCv_.notify_all();
}

uint64_t RealtimeCaptionSession::nextProtocolFlushDeadlineMs(GeminiLiveWireMode wireMode) {
    if (wireMode == GeminiLiveWireMode::LiveTranslate) {
        if (!hasLiveTransAccum_.load(std::memory_order_acquire) ||
            hearingSpeech_.load(std::memory_order_acquire)) {
            return 0ULL;
        }
        std::lock_guard<std::mutex> plk(parseMu_);
        if (hearingSpeech_.load(std::memory_order_acquire)) return 0ULL;
        const uint64_t lastRx = lastServerRxMs_.load(std::memory_order_acquire);
        uint64_t earliest = 0ULL;
        auto consider = [&](uint64_t dl) {
            if (dl > 0 && (earliest == 0ULL || dl < earliest)) earliest = dl;
        };
        if (!liveTransInAccum_.empty() && liveTransLastUpdateMs_ > 0) {
            const bool sameLang = !liveTransLastInLang_.empty() &&
                                  bcp47MatchesTargetLanguage(liveTransLastInLang_, cfg_.targetLanguageCode);
            const uint64_t idleLimitMs = (liveTransInputFinished_ && (!liveTransOutAccum_.empty() || sameLang))
                ? 1200ULL : 2500ULL;
            consider(std::max(liveTransLastUpdateMs_, lastRx) + idleLimitMs);
        }
        for (const auto& slot : bailianLtSlots_) {
            if ((slot.inConfirmed.empty() && slot.inStash.empty()) || slot.lastUpdateMs == 0) continue;
            const bool sameLang = !slot.detectedLang.empty() &&
                                  bcp47MatchesTargetLanguage(slot.detectedLang, cfg_.targetLanguageCode);
            const uint64_t idleLimitMs = (slot.inputFinished && (!slot.outAccum.empty() || sameLang))
                ? 1200ULL : 2500ULL;
            consider(std::max(slot.lastUpdateMs, lastRx) + idleLimitMs);
        }
        return earliest;
    }
    if (!isGeminiRealtimeKind(cfg_.kind)) {
        if (!hasOpenAiPendingFlush_.load(std::memory_order_acquire)) return 0ULL;
        std::lock_guard<std::mutex> plk(parseMu_);
        if (!openaiCompleted_.empty() && activeOpenAiItemRxMs_ > 0) {
            return activeOpenAiItemRxMs_ + 2500ULL;
        }
        return 0ULL;
    }
    return 0ULL;
}

void RealtimeCaptionSession::resetPerConnectionParserState() {
    hasLiveTransAccum_.store(false, std::memory_order_release);
    hasOpenAiPendingFlush_.store(false, std::memory_order_release);
    sawServerVadEvent_.store(false, std::memory_order_release);
    serverInActivity_.store(false, std::memory_order_release);
    hasVadEndAudioOffset_.store(false, std::memory_order_release);
    hasVadEndSnapshot_.store(false, std::memory_order_release);
    awaitingCommitVadEndOffset_.store(false, std::memory_order_release);
    lastVadEndAudioOffsetMs_.store(0, std::memory_order_release);
    lastVadEndSnapshotMs_.store(0, std::memory_order_release);
    oaiServerInSpeech_.store(false, std::memory_order_release);
    serverTranscriptRxSeq_.store(0, std::memory_order_release);
    manualEmptyTurnStreak_.store(0, std::memory_order_release);
    spokenAeWithoutFinalStreak_.store(0, std::memory_order_release);
    everGotTrueFinalOnSocket_.store(false, std::memory_order_release);
    openTurnLastTextChangeMs_.store(0, std::memory_order_release);
    sessionCumTokens_.store(0, std::memory_order_release);
    totalAudioSentMs_.store(0, std::memory_order_release);
    audioSentAtLastUsageMs_.store(0, std::memory_order_release);
    preUsageAudioAnchorMs_.store(0, std::memory_order_release);
    openInterimEstTokens_.store(0, std::memory_order_release);
    std::lock_guard<std::mutex> plk(parseMu_);
    geminiTurnId_ = 0;
    uncommittedVadSpans_.clear();
    vadSpanClosed_ = false;
    lastEmittedInterim_.clear();
    lastInterimLangCode_.clear();
    lastRawGeminiInterim_.clear();
    geminiPendingAeWithoutFinal_ = false;
    geminiStabilizer_.reset();
    geminiBleedFilter_.reset();
    manualTurnAccounted_ = false;
    oaiHadOpenInterim_ = false;
    openaiItemDeltas_.clear(); itemStabilizers_.clear(); openaiItemTurnIds_.clear(); openaiCompleted_.clear(); openaiItemOrder_.clear();
    activeOpenAiItemId_.clear();
    activeOpenAiItemRxMs_ = 0;
    liveTransInAccum_.clear(); liveTransOutAccum_.clear(); liveTransLastInLang_.clear();
    liveTransTurnId_ = liveTransLastUpdateMs_ = liveTransLastInMs_ = 0;
    liveTransInputFinished_ = liveTransOutputFinished_ = false;
    bailianLtSlots_.clear();
    retiredLtItemIds_.clear();
    retiredLtRespIds_.clear();
}

void RealtimeCaptionSession::emitTurnUpdateLocked(const CaptionTurnUpdate& update) {
    if (stopRequested_.load(std::memory_order_acquire)) return;
    if (isBailianRealtimeKind(cfg_.kind) && !update.atomicTurnRow) {
        CaptionTurnUpdate atomicUpd = update;
        atomicUpd.atomicTurnRow = true;
        if (cbs_.onTurnUpdate) cbs_.onTurnUpdate(atomicUpd);
    } else if (cbs_.onTurnUpdate) {
        cbs_.onTurnUpdate(update);
    }
    if (update.isFinal) {
        if (!update.retractOpenTurn && cbs_.onFinalTranscript) cbs_.onFinalTranscript(update.fullText);
    } else {
        if (cbs_.onInterimTranscript) cbs_.onInterimTranscript(update.fullText);
    }
}

void RealtimeCaptionSession::start(const RealtimeSessionConfig& cfg, RealtimeCaptionCallbacks cbs) {
    stop();
    cfg_ = cfg;
    cbs_ = std::move(cbs);
    stopRequested_.store(false, std::memory_order_release);
    paused_.store(false, std::memory_order_release);
    connectCancel_.store(false, std::memory_order_release);
    connected_.store(false, std::memory_order_release);
    manualVadActive_.store(false, std::memory_order_release);
    hearingSpeech_.store(false, std::memory_order_release);
    silentAudioChunks_.store(99u, std::memory_order_release);
    serverFinalSeq_.store(0, std::memory_order_release);
    serverTrueFinalSeq_.store(0, std::memory_order_release);
    serverVadEndSeq_.store(0, std::memory_order_release);
    serverTranscriptRxSeq_.store(0, std::memory_order_release);
    serverRxSeq_.store(0, std::memory_order_release);
    manualEmptyTurnStreak_.store(0, std::memory_order_release);
    lastServerRxMs_.store(platform::monotonicMs(), std::memory_order_release);

    const bool defaultManualCommit =
        (cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe) &&
        (trimAscii(cfg_.modelOverride).empty() ||
         toLowerAscii(cfg_.modelOverride).find("live-transcribe") != std::string::npos);
    useManualCommit_.store(defaultManualCommit, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(metaMu_);
        activeModelName_.clear();
        promptHint_ = sanitizeSessionPromptHint(cfg_.initialPromptHint, cfg_.kind);
        glossaryHint_ = sanitizeRealtimeGlossaryHint(cfg_.initialGlossaryHint, 960);
        languageCodes_ = sanitizeGeminiLanguageCodes(cfg_.initialLanguageCodes);
    }
    promptHintSeq_.store(0, std::memory_order_release);
    turnDiscardedSeq_.store(0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> alk(audioMu_);
        chunkAccum_.clear();
        chunkAccum_.reserve(kChunkSamples100Ms * 2);
        sparePreRollChunk_.clear();
        preRoll_.clear();
        streamAwake_ = false;
        silentChunksSinceVoice_ = activeChunksSinceCommit_ = bgmDipChunks_ = 0;
        noiseFloorRms_ = bgmFloorRms_ = 0.0015f;
        prevAudibleRms_ = smoothAudibleRms_ = 0.0f;
        speechLeveler_.reset();
    }
    {
        std::lock_guard<std::mutex> qlk(queueMu_);
        sendQueue_.clear();
        wakeRequested_ = true;
        innerWake_ = false;
    }
    resetPerConnectionParserState();
    {
        std::lock_guard<std::mutex> clk(connMu_);
        activeConn_.reset();
        standbyConn_.reset();
        savedResumptionHandle_.clear();
    }

    running_.store(true, std::memory_order_release);
    worker_ = std::thread([this]() { runLoop(); });
}

void RealtimeCaptionSession::stop() {
    stopRequested_.store(true, std::memory_order_release);
    signalCancel(connectCancel_);
    running_.store(false, std::memory_order_release);
    connected_.store(false, std::memory_order_release);
    manualVadActive_.store(false, std::memory_order_release);
    hearingSpeech_.store(false, std::memory_order_release);
    silentAudioChunks_.store(99u, std::memory_order_release);

    std::shared_ptr<WsConnState> ac, sc;
    {
        std::lock_guard<std::mutex> clk(connMu_);
        ac = activeConn_;
        sc = standbyConn_;
    }
    if (ac) {
        ac->routingActive.store(false, std::memory_order_release);
        { std::lock_guard<std::mutex> wlk(ac->mu); ac->wakeLoop.store(true, std::memory_order_release); }
        ac->cv.notify_all();
    }
    if (sc) {
        sc->routingActive.store(false, std::memory_order_release);
        { std::lock_guard<std::mutex> wlk(sc->mu); sc->wakeLoop.store(true, std::memory_order_release); }
        sc->cv.notify_all();
    }
    notifyLoopWake();
    if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) {
        worker_.join();
    }
}

void RealtimeCaptionSession::pushPcm16(const int16_t* samples, size_t count) {
    if (!running_.load(std::memory_order_acquire) ||
        stopRequested_.load(std::memory_order_acquire) ||
        paused_.load(std::memory_order_acquire)) return;
    if (!samples || count == 0) return;

    std::vector<OutboundItem> toPush;
    bool nowHearing = false;
    uint32_t curSilentChunks = 99u;
    const bool isGemini = isGeminiRealtimeKind(cfg_.kind);
    const bool isBailian = isBailianRealtimeKind(cfg_.kind);
    const size_t chunkSamples = isBailian ? kChunkSamples40Ms : kChunkSamples100Ms;
    const size_t preRollLimit = isBailian ? 12u : kPreRollChunks;
    const size_t maxQueuedChunks = isBailian ? 200u : kMaxQueuedChunks;
    const bool oaiManual = (cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe ||
                            cfg_.kind == RealtimeStreamKind::BailianRealtimeTranscribe) &&
                           useManualCommit_.load(std::memory_order_acquire);
    const bool gemManual = isGemini && manualVadActive_.load(std::memory_order_acquire);
    const bool manualFraming = oaiManual || gemManual;

    {
        std::lock_guard<std::mutex> alk(audioMu_);
        chunkAccum_.insert(chunkAccum_.end(), samples, samples + count);

        size_t consumed = 0;
        while (chunkAccum_.size() - consumed >= chunkSamples) {
            std::vector<int16_t> chunk = std::move(sparePreRollChunk_);
            chunk.assign(
                chunkAccum_.begin() + static_cast<std::ptrdiff_t>(consumed),
                chunkAccum_.begin() + static_cast<std::ptrdiff_t>(consumed + chunkSamples));
            consumed += chunkSamples;

            const AdaptiveSpeechFrameStats agc = speechLeveler_.processInPlace(chunk.data(), chunk.size());
            const float rawRms = agc.rawRms;
            const float rms = agc.leveledRms;
            const int32_t peak = agc.leveledPeak;
            const bool chunkHasVoice = (agc.voiceRatio >= 0.35f);
            const float minThresh = oaiManual ? 0.0018f : 0.0007f;
            const float maxThresh = oaiManual ? 0.022f  : 0.0038f;
            const float maxFloor  = oaiManual ? 0.013f  : 0.0020f;
            const int32_t minPeak = oaiManual ? 90      : 36;
            const float thresh = std::clamp(noiseFloorRms_ * (streamAwake_ ? 1.65f : 2.0f), minThresh, maxThresh);
            const bool audible = (peak >= minPeak && rms >= thresh);

            if (!audible && !streamAwake_) {
                const float a = (rms < noiseFloorRms_) ? 0.14f : 0.06f;
                noiseFloorRms_ = std::clamp(noiseFloorRms_ * (1.0f - a) + rms * a, 0.0004f, maxFloor);
            } else if (streamAwake_ && rms < maxFloor * 1.6f) {
                const float a = (rms < noiseFloorRms_) ? 0.12f : (oaiManual ? 0.022f : 0.008f);
                noiseFloorRms_ = std::clamp(noiseFloorRms_ * (1.0f - a) + std::min(rms, maxFloor) * a, 0.0004f, maxFloor);
            }

            if (audible) {
                silentChunksSinceVoice_ = 0;
                if (!streamAwake_) {
                    streamAwake_ = true;
                    activeChunksSinceCommit_ = bgmDipChunks_ = 0;
                    bgmFloorRms_ = std::clamp(std::min(bgmFloorRms_, rawRms), 0.0005f, 0.035f);
                    smoothAudibleRms_ = rawRms;
                    for (auto& pr : preRoll_) {
                        toPush.push_back(OutboundItem{ OutboundItem::Kind::AudioPcm16k, std::move(pr), {}, false, false, true });
                    }
                    preRoll_.clear();
                }
                toPush.push_back(OutboundItem{ OutboundItem::Kind::AudioPcm16k, std::move(chunk), {}, true, chunkHasVoice, false });
                ++activeChunksSinceCommit_;

                const bool quietSpeakerSwitch = (smoothAudibleRms_ > 0.0f && rawRms < smoothAudibleRms_ * 0.30f &&
                                                 agc.voiceRatio >= 0.55f && agc.localSnr >= 2.0f);
                if (quietSpeakerSwitch) {
                    smoothAudibleRms_ = rawRms;
                    bgmFloorRms_ = std::min(bgmFloorRms_, rawRms * 0.65f);
                }

                const bool hadSpeechMod = smoothAudibleRms_ > std::max(0.0012f, bgmFloorRms_ * 1.38f);
                if (rawRms < bgmFloorRms_) bgmFloorRms_ = std::max(0.0003f, bgmFloorRms_ * 0.76f + rawRms * 0.24f);
                else bgmFloorRms_ = std::min(0.035f, bgmFloorRms_ * (hadSpeechMod ? 0.992f : 0.980f) +
                                                     rawRms * (hadSpeechMod ? 0.008f : 0.020f));

                const bool atBgmBed = gemManual && !quietSpeakerSwitch && hadSpeechMod &&
                                      (rawRms <= bgmFloorRms_ * 1.30f) && (rawRms <= smoothAudibleRms_ * 0.58f);
                if (atBgmBed) {
                    ++bgmDipChunks_;
                    smoothAudibleRms_ = smoothAudibleRms_ * 0.97f + rawRms * 0.03f;
                } else {
                    bgmDipChunks_ = 0;
                    const float aEnv = (smoothAudibleRms_ <= 0.0f) ? 1.0f : ((rawRms > smoothAudibleRms_) ? 0.28f : 0.06f);
                    smoothAudibleRms_ = smoothAudibleRms_ * (1.0f - aEnv) + rawRms * aEnv;
                }

                const uint64_t lastChgMs = gemManual ? openTurnLastTextChangeMs_.load(std::memory_order_acquire) : 0ULL;
                const bool hasInt = (lastChgMs != 0ULL);
                const uint64_t nowMs = hasInt ? platform::monotonicMs() : 0ULL;
                const uint64_t sinceChgMs = (hasInt && nowMs >= lastChgMs) ? (nowMs - lastChgMs) : 0ULL;

                const uint64_t transSeqNow = gemManual ? serverTranscriptRxSeq_.load(std::memory_order_acquire) : 0ULL;
                const bool pureBgmFlush = gemManual && !hasInt &&
                    ((transSeqNow == 0 && activeChunksSinceCommit_ >= 65u) ||
                     (activeChunksSinceCommit_ >= 80u && bgmDipChunks_ >= 2u) || activeChunksSinceCommit_ >= 90u);
                const bool bgmPauseCommit = gemManual &&
                    ((activeChunksSinceCommit_ >= 24u && bgmDipChunks_ >= 8u) ||
                     (!hasInt && transSeqNow > 0 &&
                      ((activeChunksSinceCommit_ >= 45u && bgmDipChunks_ >= 2u) || activeChunksSinceCommit_ >= 56u)) ||
                     (hasInt && activeChunksSinceCommit_ >= 40u && bgmDipChunks_ >= 5u && sinceChgMs >= 900ULL));
                const uint32_t softValley = gemManual ? 135u : 240u;
                const uint32_t hardValley = gemManual ? 165u : 280u;
                const bool energyValleySafetyCut = manualFraming &&
                    ((activeChunksSinceCommit_ >= softValley && (!gemManual || !hasInt || bgmDipChunks_ >= 2u) &&
                      ((prevAudibleRms_ > 0.0f && rawRms < prevAudibleRms_ * 0.58f) ||
                       (smoothAudibleRms_ > 0.0f && rawRms < smoothAudibleRms_ * 0.62f))) ||
                     activeChunksSinceCommit_ >= hardValley);
                prevAudibleRms_ = rawRms;
                if (pureBgmFlush || bgmPauseCommit || energyValleySafetyCut) {
                    if (cbs_.onWireTrace) cbs_.onWireTrace("PUSH_FLUSH", std::string(pureBgmFlush ? "pureBgm" : (bgmPauseCommit ? "bgmPause" : "energyValley")) + " act=" + std::to_string(activeChunksSinceCommit_) + " dip=" + std::to_string(bgmDipChunks_) + " rawRms=" + std::to_string(rawRms) + " gain=" + std::to_string(agc.appliedGain) + " sinceChg=" + std::to_string(sinceChgMs));
                    toPush.push_back(OutboundItem{ OutboundItem::Kind::FlushEnd, {}, {}, false, false });
                    openTurnLastTextChangeMs_.store(0, std::memory_order_release);
                    activeChunksSinceCommit_ = bgmDipChunks_ = 0;
                    smoothAudibleRms_ = rawRms;
                    if (pureBgmFlush) {
                        streamAwake_ = false;
                        preRoll_.clear();
                    }
                }
            } else if (streamAwake_) {
                ++silentChunksSinceVoice_;
                bgmDipChunks_ = 0;
                prevAudibleRms_ = 0.0f;
                smoothAudibleRms_ *= 0.85f;
                bgmFloorRms_ = std::max(0.0003f, bgmFloorRms_ * 0.82f + rawRms * 0.18f);
                if (gemManual) {
                    const uint32_t fullPauseChunks = (activeChunksSinceCommit_ >= 85u) ? 3u
                        : ((activeChunksSinceCommit_ >= 25u) ? 5u : 7u);
                    toPush.push_back(OutboundItem{ OutboundItem::Kind::AudioPcm16k, std::move(chunk), {}, false, false });
                    if (silentChunksSinceVoice_ >= fullPauseChunks) {
                        if (activeChunksSinceCommit_ >= 1u) {
                            if (cbs_.onWireTrace) cbs_.onWireTrace("PUSH_FLUSH", "gemManualSilent act=" + std::to_string(activeChunksSinceCommit_) + " sil=" + std::to_string(silentChunksSinceVoice_) + " rawRms=" + std::to_string(rawRms));
                            toPush.push_back(OutboundItem{ OutboundItem::Kind::FlushEnd, {}, {}, false, false });
                            openTurnLastTextChangeMs_.store(0, std::memory_order_release);
                            activeChunksSinceCommit_ = 0;
                        }
                        streamAwake_ = false;
                        preRoll_.clear();
                    }
                } else if (oaiManual) {
                    const uint32_t shortActLimit = isBailian ? 30u : 12u;
                    const uint32_t fullPauseChunks = (activeChunksSinceCommit_ <= shortActLimit)
                        ? (isBailian ? 10u : 4u) : (isBailian ? 15u : 6u);
                    const bool saveForPreRoll = (silentChunksSinceVoice_ >= fullPauseChunks);
                    OutboundItem it;
                    it.kind = OutboundItem::Kind::AudioPcm16k;
                    it.pcm = saveForPreRoll ? chunk : std::move(chunk);
                    toPush.push_back(std::move(it));
                    const uint32_t mono1 = isBailian ? 275u : 110u;
                    const uint32_t mono2 = isBailian ? 438u : 175u;
                    const uint32_t mono3 = isBailian ? 550u : 220u;
                    const bool monologueBreathCommit =
                        (activeChunksSinceCommit_ >= mono1 && silentChunksSinceVoice_ >= (isBailian ? 7u : 3u)) ||
                        (activeChunksSinceCommit_ >= mono2 && silentChunksSinceVoice_ >= (isBailian ? 5u : 2u)) ||
                        (activeChunksSinceCommit_ >= mono3 && silentChunksSinceVoice_ >= (isBailian ? 3u : 1u));
                    if (saveForPreRoll) {
                        if (activeChunksSinceCommit_ >= 1) {
                            toPush.push_back(OutboundItem{ OutboundItem::Kind::FlushEnd, {}, {}, false, false });
                            activeChunksSinceCommit_ = 0;
                        }
                        streamAwake_ = false;
                        preRoll_.clear();
                        preRoll_.push_back(std::move(chunk));
                    } else if (monologueBreathCommit) {
                        toPush.push_back(OutboundItem{ OutboundItem::Kind::FlushEnd, {}, {}, false, false });
                        activeChunksSinceCommit_ = 0;
                    }
                } else {
                    const uint32_t maxTrailSilent = (cfg_.kind == RealtimeStreamKind::GeminiLiveTranslate)
                        ? 22u : (isGemini ? 30u : (isBailian ? 60u : 24u));
                    if (silentChunksSinceVoice_ <= maxTrailSilent) {
                        toPush.push_back(OutboundItem{ OutboundItem::Kind::AudioPcm16k, std::move(chunk), {}, false, false });
                    } else {
                        if (cbs_.onWireTrace) cbs_.onWireTrace("PUSH_FLUSH", "autoTrailSilent sil=" + std::to_string(silentChunksSinceVoice_) + " act=" + std::to_string(activeChunksSinceCommit_));
                        toPush.push_back(OutboundItem{ OutboundItem::Kind::FlushEnd, {}, {}, false, false });
                        streamAwake_ = false;
                        activeChunksSinceCommit_ = 0;
                        preRoll_.clear();
                        preRoll_.push_back(std::move(chunk));
                    }
                }
            } else {
                if (preRoll_.size() >= preRollLimit) {
                    sparePreRollChunk_ = std::move(preRoll_.front());
                    preRoll_.pop_front();
                }
                preRoll_.push_back(std::move(chunk));
            }
        }
        if (consumed > 0) {
            if (consumed >= chunkAccum_.size()) chunkAccum_.clear();
            else chunkAccum_.erase(chunkAccum_.begin(), chunkAccum_.begin() + static_cast<std::ptrdiff_t>(consumed));
        }
        const uint32_t effQuietChunks = std::max(silentChunksSinceVoice_, bgmDipChunks_);
        const uint32_t quietLimit = isBailian ? 7u : 3u;
        nowHearing = streamAwake_ && (effQuietChunks <= quietLimit);
        curSilentChunks = streamAwake_ ? effQuietChunks : 99u;
    }

    const bool prevHearing = hearingSpeech_.exchange(nowHearing, std::memory_order_acq_rel);
    silentAudioChunks_.store(curSilentChunks, std::memory_order_release);

    if (!toPush.empty() || prevHearing != nowHearing) {
        std::lock_guard<std::mutex> qlk(queueMu_);
        for (auto& item : toPush) {
            while (sendQueue_.size() >= maxQueuedChunks) {
                // Evict oldest audio chunk first, never evicting control frames (`FlushEnd` / `UpdatePrompt`).
                auto victim = std::find_if(sendQueue_.begin(), sendQueue_.end(), [](const OutboundItem& q) {
                    return q.kind == OutboundItem::Kind::AudioPcm16k;
                });
                if (victim != sendQueue_.end()) sendQueue_.erase(victim);
                else sendQueue_.pop_front();
            }
            sendQueue_.push_back(std::move(item));
        }
        if (!toPush.empty()) wakeRequested_ = true;
        innerWake_ = true;
    }
    if (!toPush.empty() || prevHearing != nowHearing) queueCv_.notify_one();
}

void RealtimeCaptionSession::updatePromptHint(const std::string& promptHint) {
    std::vector<std::string> keepLangs;
    std::string keepGlossary;
    {
        std::lock_guard<std::mutex> lk(metaMu_);
        keepLangs = languageCodes_;
        keepGlossary = glossaryHint_;
    }
    updateSessionContext(promptHint, keepLangs, keepGlossary);
}

void RealtimeCaptionSession::updateSessionContext(const std::string& promptHint,
                                                  const std::vector<std::string>& languageCodes,
                                                  const std::string& glossaryHint) {
    const std::string clean = sanitizeSessionPromptHint(promptHint, cfg_.kind);
    const std::string cleanGlossary = sanitizeRealtimeGlossaryHint(glossaryHint, 960);
    const std::vector<std::string> cleanLangs = sanitizeGeminiLanguageCodes(languageCodes);
    bool promptChanged = false, langChanged = false, glossaryChanged = false;
    {
        std::lock_guard<std::mutex> lk(metaMu_);
        if (promptHint_ != clean) { promptHint_ = clean; promptChanged = true; }
        if (languageCodes_ != cleanLangs) { languageCodes_ = cleanLangs; langChanged = true; }
        if (glossaryHint_ != cleanGlossary) { glossaryHint_ = cleanGlossary; glossaryChanged = true; }
    }
    if (!promptChanged && !langChanged && !glossaryChanged) return;
    promptHintSeq_.fetch_add(1, std::memory_order_acq_rel);
    if (!running_.load(std::memory_order_acquire) ||
        stopRequested_.load(std::memory_order_acquire) ||
        paused_.load(std::memory_order_acquire)) return;

    if ((cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe ||
         cfg_.kind == RealtimeStreamKind::BailianRealtimeTranscribe) &&
        (promptChanged || (cfg_.kind == RealtimeStreamKind::BailianRealtimeTranscribe && langChanged)) &&
        connected_.load(std::memory_order_acquire)) {
        {
            std::lock_guard<std::mutex> qlk(queueMu_);
            sendQueue_.erase(std::remove_if(sendQueue_.begin(), sendQueue_.end(), [](const OutboundItem& it) {
                return it.kind == OutboundItem::Kind::UpdatePrompt;
            }), sendQueue_.end());
            sendQueue_.push_back(OutboundItem{ OutboundItem::Kind::UpdatePrompt, {}, clean, false });
        }
        notifyLoopWake();
    } else if ((isGeminiRealtimeKind(cfg_.kind) || isBailianRealtimeKind(cfg_.kind)) &&
               connected_.load(std::memory_order_acquire)) {
        notifyLoopWake();
    }
}

void RealtimeCaptionSession::handleIncomingJson(const std::shared_ptr<WsConnState>& connState,
                                                const std::string& jsonText,
                                                GeminiLiveWireMode wireMode) {
    if (!connState || stopRequested_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) return;

    if (static_cast<bool>(cbs_.onWireTrace)) {
        const char* prefix = connState->routingActive.load(std::memory_order_acquire) ? "[active] " : "[inactive] ";
        std::string traced;
        traced.reserve(11u + jsonText.size());
        traced.append(prefix);
        traced.append(jsonText);
        cbs_.onWireTrace("RX_RAW", traced);
    }

    // 1. Gemini Live (`gemini-transcribe-live-1`, `gemini-4-live-translate`)
    if (isGeminiRealtimeKind(cfg_.kind)) {
        handleGeminiIncomingJson(connState, jsonText, wireMode);
        return;
    }

    // 2. Bailian `/api-ws/v1/inference` duplex streaming ASR (`qwen-audio-3.1-asr-flash-streaming`)
    if (isBailianRealtimeKind(cfg_.kind) && connState->bailianInferenceTask) {
        handleBailianInferenceIncomingJson(connState, jsonText);
        return;
    }

    // 3. Bailian LiveTranslate (`qwen3.8-livetranslate-flash-realtime`)
    if (cfg_.kind == RealtimeStreamKind::BailianLiveTranslate &&
        wireMode == GeminiLiveWireMode::LiveTranslate) {
        handleBailianLiveTranslateIncomingJson(connState, jsonText);
        return;
    }

    // 4. OpenAI & Bailian `/api-ws/v1/realtime` Transcription (`gpt-live-transcribe`, explicit `*-realtime`)
    if (cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe || isBailianRealtimeKind(cfg_.kind)) {
        handleOpenAiIncomingJson(connState, jsonText);
        if (hasOpenAiPendingFlush_.load(std::memory_order_acquire)) notifyLoopWake();
    }
}

} // namespace hoverdict
