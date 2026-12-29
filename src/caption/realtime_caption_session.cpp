#include "caption/realtime_caption_session.h"
#include "common/cancel_signal.h"
#include "caption/caption_reconciler.h"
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

bool isExplicitAcousticTagOnly(const std::string& raw) {
    return isExplicitAcousticNoiseTag(raw);
}

bool isUnspacedCjkOrFullwidthPunctCp(uint32_t cp) {
    return isUnspacedScriptCp(cp) || cp == 0x30FCu ||
           (cp >= 0x3000u && cp <= 0x303Fu) ||
           (cp >= 0xFF01u && cp <= 0xFF65u);
}

std::string joinVadSpans(const std::vector<std::string>& spans) {
    std::string out;
    for (const auto& s : spans) {
        if (s.empty()) continue;
        if (!out.empty() && out.back() != ' ' && s.front() != ' ') {
            size_t i = 0;
            uint32_t lastCp = 0;
            while (i < out.size()) lastCp = decodeUtf8Codepoint(out, i);
            size_t j = 0;
            const uint32_t firstCp = decodeUtf8Codepoint(s, j);
            if (!(isUnspacedCjkOrFullwidthPunctCp(lastCp) && isUnspacedCjkOrFullwidthPunctCp(firstCp))) {
                out.push_back(' ');
            }
        }
        out += s;
    }
    return out;
}

bool isCumulativeMultiSpanInterim(const std::string& firstSpan, const std::string& incoming) {
    if (firstSpan.empty() || incoming.empty()) return false;
    if (incoming.size() >= firstSpan.size() && incoming.compare(0, firstSpan.size(), firstSpan) == 0) {
        return true;
    }
    std::string stem = trimAscii(firstSpan);
    while (!stem.empty()) {
        const char b = stem.back();
        if (b == '.' || b == ',' || b == '!' || b == '?' || b == ';' || b == ':') {
            stem.pop_back();
            continue;
        }
        bool poppedUtf8 = false;
        for (const char* p : { "\xE3\x80\x82", "\xEF\xBC\x8C", "\xEF\xBC\x81", "\xEF\xBC\x9F",
                               "\xEF\xBC\x9B", "\xEF\xBC\x9A", "\xE3\x80\x81" }) {
            const size_t n = std::strlen(p);
            if (stem.size() >= n && stem.compare(stem.size() - n, n, p) == 0) {
                stem.erase(stem.size() - n);
                poppedUtf8 = true;
                break;
            }
        }
        if (!poppedUtf8) break;
    }
    return countUtf8Codepoints(stem) >= 3u &&
           incoming.size() >= stem.size() &&
           incoming.compare(0, stem.size(), stem) == 0;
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
    std::lock_guard<std::mutex> plk(parseMu_);
    if (cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe) {
        if (!openaiCompleted_.empty() && activeOpenAiItemRxMs_ > 0) {
            return activeOpenAiItemRxMs_ + 2500ULL;
        }
        return 0ULL;
    }
    if (wireMode == GeminiLiveWireMode::LiveTranslate) {
        if (!liveTransInAccum_.empty() && !hearingSpeech_.load(std::memory_order_acquire) &&
            liveTransLastUpdateMs_ > 0) {
            const bool sameLang = !liveTransLastInLang_.empty() &&
                                  bcp47MatchesTargetLanguage(liveTransLastInLang_, cfg_.targetLanguageCode);
            const uint64_t idleLimitMs = (liveTransInputFinished_ && (!liveTransOutAccum_.empty() || sameLang))
                ? 1200ULL : 2500ULL;
            const uint64_t anchorMs = std::max(liveTransLastUpdateMs_,
                                               lastServerRxMs_.load(std::memory_order_acquire));
            return anchorMs + idleLimitMs;
        }
    }
    return 0ULL;
}

void RealtimeCaptionSession::resetPerConnectionParserState() {
    sawServerVadEvent_.store(false, std::memory_order_release);
    serverInActivity_.store(false, std::memory_order_release);
    hasVadEndAudioOffset_.store(false, std::memory_order_release);
    awaitingCommitVadEndOffset_.store(false, std::memory_order_release);
    lastVadEndAudioOffsetMs_.store(0, std::memory_order_release);
    oaiServerInSpeech_.store(false, std::memory_order_release);
    serverTranscriptRxSeq_.store(0, std::memory_order_release);
    manualEmptyTurnStreak_.store(0, std::memory_order_release);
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
    manualTurnAccounted_ = false;
    oaiHadOpenInterim_ = false;
    openaiItemDeltas_.clear(); openaiItemTurnIds_.clear(); openaiCompleted_.clear(); openaiItemOrder_.clear();
    activeOpenAiItemId_.clear();
    activeOpenAiItemRxMs_ = 0;
    liveTransInAccum_.clear(); liveTransOutAccum_.clear(); liveTransLastInLang_.clear();
    liveTransTurnId_ = liveTransLastUpdateMs_ = liveTransLastInMs_ = 0;
    liveTransInputFinished_ = false;
}

void RealtimeCaptionSession::emitTurnUpdateLocked(const CaptionTurnUpdate& update) {
    if (stopRequested_.load(std::memory_order_acquire)) return;
    if (cbs_.onTurnUpdate) cbs_.onTurnUpdate(update);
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
    const bool oaiManual = (cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe) &&
                           useManualCommit_.load(std::memory_order_acquire);
    const bool gemManual = isGemini && manualVadActive_.load(std::memory_order_acquire);
    const bool manualFraming = oaiManual || gemManual;

    {
        std::lock_guard<std::mutex> alk(audioMu_);
        chunkAccum_.insert(chunkAccum_.end(), samples, samples + count);

        size_t consumed = 0;
        while (chunkAccum_.size() - consumed >= kChunkSamples100Ms) {
            std::vector<int16_t> chunk = std::move(sparePreRollChunk_);
            chunk.assign(
                chunkAccum_.begin() + static_cast<std::ptrdiff_t>(consumed),
                chunkAccum_.begin() + static_cast<std::ptrdiff_t>(consumed + kChunkSamples100Ms));
            consumed += kChunkSamples100Ms;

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
                    const uint32_t fullPauseChunks = (activeChunksSinceCommit_ <= 12u) ? 4u : 6u;
                    const bool saveForPreRoll = (silentChunksSinceVoice_ >= fullPauseChunks);
                    OutboundItem it;
                    it.kind = OutboundItem::Kind::AudioPcm16k;
                    it.pcm = saveForPreRoll ? chunk : std::move(chunk);
                    toPush.push_back(std::move(it));
                    const bool monologueBreathCommit =
                        (activeChunksSinceCommit_ >= 110u && silentChunksSinceVoice_ >= 3u) ||
                        (activeChunksSinceCommit_ >= 175u && silentChunksSinceVoice_ >= 2u) ||
                        (activeChunksSinceCommit_ >= 220u && silentChunksSinceVoice_ >= 1u);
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
                        ? 22u : (isGemini ? 30u : 24u);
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
                if (preRoll_.size() >= kPreRollChunks) {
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
        nowHearing = streamAwake_ && (effQuietChunks <= 3u);
        curSilentChunks = streamAwake_ ? effQuietChunks : 99u;
    }

    const bool prevHearing = hearingSpeech_.exchange(nowHearing, std::memory_order_acq_rel);
    silentAudioChunks_.store(curSilentChunks, std::memory_order_release);

    if (!toPush.empty() || prevHearing != nowHearing) {
        std::lock_guard<std::mutex> qlk(queueMu_);
        for (auto& item : toPush) {
            while (sendQueue_.size() >= kMaxQueuedChunks) {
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

    if (cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe &&
        promptChanged && connected_.load(std::memory_order_acquire)) {
        {
            std::lock_guard<std::mutex> qlk(queueMu_);
            sendQueue_.erase(std::remove_if(sendQueue_.begin(), sendQueue_.end(), [](const OutboundItem& it) {
                return it.kind == OutboundItem::Kind::UpdatePrompt;
            }), sendQueue_.end());
            sendQueue_.push_back(OutboundItem{ OutboundItem::Kind::UpdatePrompt, {}, clean, false });
        }
        queueCv_.notify_one();
    } else if (isGeminiRealtimeKind(cfg_.kind) && connected_.load(std::memory_order_acquire)) {
        notifyLoopWake();
    }
}

void RealtimeCaptionSession::flushLiveTranslateAccumIfNeeded(bool force) {
    std::lock_guard<std::mutex> elk(emitMu_);
    CaptionTurnUpdate flushUpd;
    bool hasFlush = false;
    {
        std::lock_guard<std::mutex> plk(parseMu_);
        if (liveTransInAccum_.empty()) return;
        if (!force) {
            if (hearingSpeech_.load(std::memory_order_acquire)) return;
            const uint64_t now = platform::monotonicMs();
            const bool sameLang = !liveTransLastInLang_.empty() &&
                                  bcp47MatchesTargetLanguage(liveTransLastInLang_, cfg_.targetLanguageCode);
            const uint64_t idleLimitMs = (liveTransInputFinished_ && (!liveTransOutAccum_.empty() || sameLang))
                ? 1200ULL : 2500ULL;
            const uint64_t lastRxMs = lastServerRxMs_.load(std::memory_order_acquire);
            const bool idleElapsed = (liveTransLastUpdateMs_ > 0 && now >= liveTransLastUpdateMs_ + idleLimitMs) &&
                                     (lastRxMs == 0 || now >= lastRxMs + idleLimitMs);
            if (!idleElapsed) return;
        }
        const std::string cleanIn = sanitizeCaptionTranscript(liveTransInAccum_, /*streamingPartial=*/false);
        const std::string cleanOut = sanitizeCaptionTranscript(liveTransOutAccum_, /*streamingPartial=*/false, /*isTranslation=*/true);
        const std::string cleanLang = liveTransLastInLang_;
        const uint64_t tid = (liveTransTurnId_ != 0) ? liveTransTurnId_ : ++nextTurnId_;
        liveTransTurnId_ = liveTransLastUpdateMs_ = liveTransLastInMs_ = 0;
        liveTransInAccum_.clear(); liveTransOutAccum_.clear();
        liveTransInputFinished_ = false;
        if (!cleanIn.empty()) {
            flushUpd = CaptionTurnUpdate{ tid, cleanIn, cleanIn, /*isFinal=*/true, true, cleanOut, false, cleanLang };
            hasFlush = true;
        }
    }
    if (hasFlush && !stopRequested_.load(std::memory_order_acquire)) {
        serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
        emitTurnUpdateLocked(flushUpd);
    }
}

void RealtimeCaptionSession::flushPendingActivityEndLocked(bool force) {
    if (!force) return;
    CaptionTurnUpdate sealUpd;
    bool hasSeal = false;
    {
        std::lock_guard<std::mutex> plk(parseMu_);
        if (uncommittedVadSpans_.empty() || (!vadSpanClosed_ && uncommittedVadSpans_.size() <= 1u)) {
            return;
        }
        const uint64_t tid = (geminiTurnId_ != 0) ? geminiTurnId_ : ++nextTurnId_;
        const std::string text = sanitizeCaptionTranscript(joinVadSpans(uncommittedVadSpans_), /*streamingPartial=*/false);
        const std::string lang = std::move(lastInterimLangCode_);
        geminiTurnId_ = 0;
        uncommittedVadSpans_.clear();
        vadSpanClosed_ = false;
        lastEmittedInterim_.clear();
        lastInterimLangCode_.clear();
        if (!text.empty()) {
            sealUpd = CaptionTurnUpdate{ tid, text, text, /*isFinal=*/true, false, {}, /*atomicTurnRow=*/true, lang };
            hasSeal = true;
        }
    }
    if (hasSeal && !stopRequested_.load(std::memory_order_acquire)) {
        openInterimEstTokens_.store(0, std::memory_order_release);
        openTurnLastTextChangeMs_.store(0, std::memory_order_release);
        serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
        emitTurnUpdateLocked(sealUpd);
    }
}

void RealtimeCaptionSession::flushPendingActivityEndIfNeeded(bool force) {
    if (!force) return;
    std::lock_guard<std::mutex> elk(emitMu_);
    flushPendingActivityEndLocked(true);
}

void RealtimeCaptionSession::noteClientActivityBoundary(bool isStart) {
    std::lock_guard<std::mutex> elk(emitMu_);
    if (isStart) {
        std::lock_guard<std::mutex> plk(parseMu_);
        manualTurnAccounted_ = false;
        if (geminiTurnId_ != 0 && vadSpanClosed_ && !uncommittedVadSpans_.empty()) {
            if (!uncommittedVadSpans_.back().empty()) uncommittedVadSpans_.emplace_back();
            vadSpanClosed_ = false;
        }
        return;
    }
    CaptionTurnUpdate pauseUpd;
    bool emitPauseHint = false;
    {
        std::lock_guard<std::mutex> plk(parseMu_);
        if (geminiTurnId_ != 0 && !lastEmittedInterim_.empty() && !vadSpanClosed_) {
            vadSpanClosed_ = true;
            pauseUpd = CaptionTurnUpdate{
                geminiTurnId_, {}, lastEmittedInterim_, /*isFinal=*/false, false, {},
                /*atomicTurnRow=*/true, lastInterimLangCode_, /*speakerPaused=*/true
            };
            emitPauseHint = true;
        }
    }
    if (emitPauseHint && !stopRequested_.load(std::memory_order_acquire)) {
        emitTurnUpdateLocked(pauseUpd);
    }
}

void RealtimeCaptionSession::handleIncomingJson(const std::shared_ptr<WsConnState>& connState,
                                                const std::string& jsonText,
                                                GeminiLiveWireMode wireMode) {
    if (!connState || stopRequested_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) return;

    if (isGeminiRealtimeKind(cfg_.kind)) {
        if (static_cast<bool>(cbs_.onWireTrace)) {
            const char* prefix = connState->routingActive.load(std::memory_order_acquire) ? "[active] " : "[inactive] ";
            std::string traced;
            traced.reserve(11u + jsonText.size());
            traced.append(prefix);
            traced.append(jsonText);
            cbs_.onWireTrace("RX_RAW", traced);
        }
        GeminiLiveServerEvent ev;
        if (!parseGeminiLiveServerMessage(jsonText, ev)) return;

        if (ev.isSetupComplete || ev.isGoAway || ev.hasResumptionUpdate) {
            {
                std::lock_guard<std::mutex> wlk(connState->mu);
                if (ev.isSetupComplete) connState->setupComplete = true;
                if (ev.isGoAway) {
                    connState->goAwayReceived = true;
                    connState->wakeLoop.store(true, std::memory_order_release);
                }
                if (ev.hasResumptionUpdate) {
                    if (ev.resumptionValid && !ev.resumptionHandle.empty()) {
                        connState->resumptionHandle = ev.resumptionHandle;
                        connState->resumptionCleared = false;
                    } else if (!ev.resumptionValid) {
                        connState->resumptionHandle.clear();
                        connState->resumptionCleared = true;
                    }
                }
            }
            if (ev.isSetupComplete) connState->cv.notify_all();
            if (ev.isGoAway) {
                notifyLoopWake();
                logInfo("RealtimeCaption: Gemini GoAway received (timeLeft=" + ev.goAwayTimeLeft + "); scheduling rollover");
            }
        }

        if (!connState->routingActive.load(std::memory_order_acquire)) return;

        if (wireMode == GeminiLiveWireMode::LiveTranslate) {
            if (ev.hasModelOutput || ev.voiceActivityStart || ev.voiceActivityEnd) {
                noteServerRx(platform::monotonicMs());
            }
            if (ev.hasInputTransObj || ev.hasOutputTransObj || ev.turnComplete ||
                ev.generationComplete || ev.interrupted || ev.outputFinished || ev.inputFinished) {
                const uint64_t nowMs = platform::monotonicMs();
                noteServerRx(nowMs);
                std::lock_guard<std::mutex> elk(emitMu_);
                CaptionTurnUpdate upd;
                bool emit = false;
                {
                    std::lock_guard<std::mutex> plk(parseMu_);
                    if (!ev.inputLanguageCode.empty()) liveTransLastInLang_ = ev.inputLanguageCode;
                    bool addedInput = false;
                    if (ev.hasInputTransObj) {
                        if (!ev.finalText.empty() && !isExplicitAcousticTagOnly(ev.finalText) &&
                            (!liveTransInAccum_.empty() || hasCaptionSpokenToken(ev.finalText))) {
                            liveTransInAccum_ += ev.finalText;
                            liveTransLastInMs_ = nowMs;
                            addedInput = true;
                        }
                        if (!liveTransInAccum_.empty()) liveTransInputFinished_ = ev.inputFinished;
                    }
                    bool addedOutput = false;
                    if (!ev.outputTransText.empty() && !liveTransInAccum_.empty() &&
                        !isExplicitAcousticTagOnly(ev.outputTransText)) {
                        liveTransOutAccum_ += ev.outputTransText;
                        addedOutput = true;
                    }
                    if (!liveTransInAccum_.empty() && (addedInput || addedOutput)) {
                        liveTransLastUpdateMs_ = nowMs;
                    }

                    const bool sameLang = !liveTransLastInLang_.empty() &&
                                          bcp47MatchesTargetLanguage(liveTransLastInLang_, cfg_.targetLanguageCode);
                    const bool outputDone = ev.turnComplete || ev.interrupted || ev.outputFinished ||
                                            (ev.generationComplete && (!liveTransOutAccum_.empty() || sameLang));
                    const bool sameLangDone = ev.inputFinished && sameLang && liveTransOutAccum_.empty();

                    if ((outputDone || sameLangDone) && !liveTransInAccum_.empty()) {
                        const std::string cleanIn = sanitizeCaptionTranscript(liveTransInAccum_, /*streamingPartial=*/false);
                        const std::string cleanOut = sanitizeCaptionTranscript(liveTransOutAccum_, /*streamingPartial=*/false, /*isTranslation=*/true);
                        const std::string cleanLang = liveTransLastInLang_;
                        const uint64_t tid = (liveTransTurnId_ != 0) ? liveTransTurnId_ : ++nextTurnId_;
                        liveTransTurnId_ = 0;
                        liveTransInAccum_.clear();
                        liveTransOutAccum_.clear();
                        liveTransLastUpdateMs_ = 0;
                        liveTransLastInMs_ = 0;
                        liveTransInputFinished_ = false;
                        if (!cleanIn.empty()) {
                            upd.turnId = tid;
                            upd.stablePrefix = cleanIn;
                            upd.fullText = cleanIn;
                            upd.isFinal = true;
                            upd.hasNativeTranslation = true;
                            upd.nativeTranslation = cleanOut;
                            upd.detectedLanguageCode = cleanLang;
                            emit = true;
                        }
                    } else if (!liveTransInAccum_.empty() && (addedInput || addedOutput)) {
                        const std::string liveIn = sanitizeCaptionTranscript(liveTransInAccum_, /*streamingPartial=*/true);
                        const std::string liveOut = sanitizeCaptionTranscript(liveTransOutAccum_, /*streamingPartial=*/true, /*isTranslation=*/true);
                        if (!liveIn.empty()) {
                            if (liveTransTurnId_ == 0) liveTransTurnId_ = ++nextTurnId_;
                            upd.turnId = liveTransTurnId_;
                            upd.fullText = liveIn;
                            upd.isFinal = false;
                            upd.hasNativeTranslation = true;
                            upd.nativeTranslation = liveOut;
                            upd.detectedLanguageCode = liveTransLastInLang_;
                            emit = true;
                        }
                    }
                }
                if (emit) {
                    serverTranscriptRxSeq_.fetch_add(1, std::memory_order_acq_rel);
                    if (upd.isFinal) { serverTrueFinalSeq_.fetch_add(1, std::memory_order_acq_rel); serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel); }
                    emitTurnUpdateLocked(upd);
                }
                notifyLoopWake();
            }
            return;
        }

        // Dedicated live transcription mode (`models/gemini-transcribe-live-1`):
        // `usageTotalTokens` is reported per-turn; advance `audioSentAtLastUsageMs_` monotonically
        // from `usagePromptTokens` and refine on the matching commit `ACTIVITY_END(offsetMs)`.
        if (ev.usageTotalTokens > 0) {
            const uint64_t sentNow = totalAudioSentMs_.load(std::memory_order_acquire);
            const uint64_t prevAnchor = audioSentAtLastUsageMs_.load(std::memory_order_acquire);
            const uint64_t promptAudioMs = static_cast<uint64_t>(ev.usagePromptTokens) * kGeminiLiveAudioMsPerToken;
            uint64_t candAnchor = sentNow;
            if (ev.hasVoiceActivityOffset) {
                candAnchor = std::min(ev.voiceActivityOffsetMs, sentNow);
                awaitingCommitVadEndOffset_.store(false, std::memory_order_release);
            } else {
                preUsageAudioAnchorMs_.store(prevAnchor, std::memory_order_release);
                if (promptAudioMs > 0) candAnchor = std::min(prevAnchor + promptAudioMs, sentNow);
                awaitingCommitVadEndOffset_.store(true, std::memory_order_release);
            }
            audioSentAtLastUsageMs_.store(std::max(prevAnchor, candAnchor), std::memory_order_release);
            sessionCumTokens_.fetch_add(static_cast<uint64_t>(ev.usageTotalTokens), std::memory_order_acq_rel);
        }
        if (ev.voiceActivityStart || ev.voiceActivityEnd) {
            sawServerVadEvent_.store(true, std::memory_order_release);
            serverInActivity_.store(ev.voiceActivityStart && !ev.voiceActivityEnd, std::memory_order_release);
            if (ev.voiceActivityStart) {
                hasVadEndAudioOffset_.store(false, std::memory_order_release);
                awaitingCommitVadEndOffset_.store(false, std::memory_order_release);
                std::lock_guard<std::mutex> plk(parseMu_);
                manualTurnAccounted_ = false;
                if (geminiTurnId_ != 0 && vadSpanClosed_ && !uncommittedVadSpans_.empty()) {
                    if (!uncommittedVadSpans_.back().empty()) uncommittedVadSpans_.emplace_back();
                    vadSpanClosed_ = false;
                }
            }
            if (ev.voiceActivityEnd) {
                if (ev.hasVoiceActivityOffset) {
                    lastVadEndAudioOffsetMs_.store(ev.voiceActivityOffsetMs, std::memory_order_release);
                    hasVadEndAudioOffset_.store(true, std::memory_order_release);
                    if (awaitingCommitVadEndOffset_.exchange(false, std::memory_order_acq_rel)) {
                        const uint64_t sentNow = totalAudioSentMs_.load(std::memory_order_acquire);
                        const uint64_t floorAnchor = preUsageAudioAnchorMs_.load(std::memory_order_acquire);
                        audioSentAtLastUsageMs_.store(
                            std::max(floorAnchor, std::min(ev.voiceActivityOffsetMs, sentNow)),
                            std::memory_order_release);
                    }
                } else {
                    awaitingCommitVadEndOffset_.store(false, std::memory_order_release);
                }
                serverVadEndSeq_.fetch_add(1, std::memory_order_acq_rel);
                notifyLoopWake();
            }
            noteServerRx(platform::monotonicMs());
        }

        std::lock_guard<std::mutex> elk(emitMu_);

        if (!ev.interimText.empty() && !ev.hasInputTransObj) {
            const uint64_t nowMs = platform::monotonicMs();
            noteServerRx(nowMs);
            const std::string clean = sanitizeCaptionTranscript(ev.interimText, /*streamingPartial=*/true);
            CaptionTurnUpdate upd;
            bool emit = false;
            std::string joined;
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                const std::string prevLang = lastInterimLangCode_;
                if (!ev.inputLanguageCode.empty()) lastInterimLangCode_ = ev.inputLanguageCode;
                if (!clean.empty()) {
                    if (uncommittedVadSpans_.empty()) {
                        uncommittedVadSpans_.push_back(clean);
                        vadSpanClosed_ = false;
                    } else if (uncommittedVadSpans_.size() > 1u &&
                               (isCumulativeMultiSpanInterim(uncommittedVadSpans_.front(), clean) ||
                                (!isDisjointPostActivityUtterance(uncommittedVadSpans_.front(), clean) &&
                                 countUtf8Codepoints(clean) >= countUtf8Codepoints(uncommittedVadSpans_.front())))) {
                        uncommittedVadSpans_.assign(1u, clean);
                        vadSpanClosed_ = false;
                    } else if (vadSpanClosed_ && !uncommittedVadSpans_.back().empty() &&
                               !isCumulativeMultiSpanInterim(uncommittedVadSpans_.back(), clean) &&
                               isDisjointPostActivityUtterance(uncommittedVadSpans_.back(), clean)) {
                        uncommittedVadSpans_.push_back(clean);
                        vadSpanClosed_ = false;
                    } else {
                        uncommittedVadSpans_.back() = clean;
                    }
                    joined = joinVadSpans(uncommittedVadSpans_);
                    const std::string effLang = !ev.inputLanguageCode.empty() ? ev.inputLanguageCode : lastInterimLangCode_;
                    const bool newlyLearnedLang = (geminiTurnId_ != 0) && prevLang.empty() && !effLang.empty();
                    const bool textChanged = (joined != lastEmittedInterim_);
                    if (textChanged || newlyLearnedLang) {
                        if (geminiTurnId_ == 0) geminiTurnId_ = ++nextTurnId_;
                        if (textChanged) {
                            lastEmittedInterim_ = joined;
                            openTurnLastTextChangeMs_.store(nowMs, std::memory_order_release);
                        }
                        manualTurnAccounted_ = true;
                        upd = CaptionTurnUpdate{
                            geminiTurnId_, {}, joined, /*isFinal=*/false, false, {}, /*atomicTurnRow=*/true, effLang
                        };
                        emit = true;
                    }
                }
            }
            if (!joined.empty()) {
                serverTranscriptRxSeq_.fetch_add(1, std::memory_order_acq_rel);
                openInterimEstTokens_.store(estimateCaptionUtf8Tokens(joined), std::memory_order_release);
            }
            if (emit) emitTurnUpdateLocked(upd);
        }

        if (ev.hasInputTransObj) {
            const std::string clean = sanitizeCaptionTranscript(ev.finalText, /*streamingPartial=*/false);
            const uint64_t nowMs = platform::monotonicMs();
            bool hadOpenInterim = false;
            uint64_t turnId = 0;
            std::string lang = ev.inputLanguageCode;
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                hadOpenInterim = (geminiTurnId_ != 0);
                if (!clean.empty() || hadOpenInterim) {
                    turnId = hadOpenInterim ? geminiTurnId_ : ++nextTurnId_;
                }
                if (lang.empty()) lang = lastInterimLangCode_;
                geminiTurnId_ = 0;
                uncommittedVadSpans_.clear();
                vadSpanClosed_ = false;
                lastEmittedInterim_.clear();
                lastInterimLangCode_.clear();
                manualTurnAccounted_ = true;
            }
            openInterimEstTokens_.store(0, std::memory_order_release);
            openTurnLastTextChangeMs_.store(0, std::memory_order_release);
            if (!clean.empty()) {
                serverTranscriptRxSeq_.fetch_add(1, std::memory_order_acq_rel);
                manualEmptyTurnStreak_.store(0, std::memory_order_release);
            } else if (manualVadActive_.load(std::memory_order_acquire)) {
                manualEmptyTurnStreak_.fetch_add(1, std::memory_order_acq_rel);
            }
            noteServerRx(nowMs);
            serverTrueFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
            serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
            notifyLoopWake();
            if (!clean.empty()) {
                emitTurnUpdateLocked(CaptionTurnUpdate{
                    turnId, clean, clean, /*isFinal=*/true, false, {}, /*atomicTurnRow=*/true, lang
                });
            } else if (hadOpenInterim) {
                emitTurnUpdateLocked(CaptionTurnUpdate{
                    turnId, {}, {}, /*isFinal=*/true, false, {}, /*atomicTurnRow=*/true, {},
                    /*speakerPaused=*/false, /*retractOpenTurn=*/true
                });
            }
        } else if (ev.turnComplete || ev.generationComplete || ev.voiceActivityEnd) {
            noteServerRx(platform::monotonicMs());
            CaptionTurnUpdate pauseUpd;
            bool emitPauseHint = false, emptyManualTurn = false;
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                if (geminiTurnId_ != 0 && !lastEmittedInterim_.empty()) {
                    if (!vadSpanClosed_) {
                        vadSpanClosed_ = true;
                        const std::string lang = !ev.inputLanguageCode.empty() ? ev.inputLanguageCode : lastInterimLangCode_;
                        pauseUpd = CaptionTurnUpdate{
                            geminiTurnId_, {}, lastEmittedInterim_, /*isFinal=*/false, false, {},
                            /*atomicTurnRow=*/true, lang, /*speakerPaused=*/true
                        };
                        emitPauseHint = true;
                    }
                } else if (ev.voiceActivityEnd && manualVadActive_.load(std::memory_order_acquire) &&
                           !manualTurnAccounted_) {
                    manualTurnAccounted_ = true;
                    emptyManualTurn = true;
                }
            }
            if (emptyManualTurn) {
                manualEmptyTurnStreak_.fetch_add(1, std::memory_order_acq_rel);
                notifyLoopWake();
            }
            if (emitPauseHint) emitTurnUpdateLocked(pauseUpd);
        }
        return;
    }

    // 3. OpenAI Realtime Transcription (`gpt-live-transcribe`, `gpt-4o-mini-transcribe`)
    if (cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe) {
        handleOpenAiIncomingJson(connState, jsonText);
        bool hasBufferedCompleted = false;
        {
            std::lock_guard<std::mutex> plk(parseMu_);
            hasBufferedCompleted = !openaiCompleted_.empty() && activeOpenAiItemRxMs_ > 0;
        }
        if (hasBufferedCompleted) notifyLoopWake();
    }
}

} // namespace hoverdict
