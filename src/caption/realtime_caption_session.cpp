#include "caption/realtime_caption_session.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"
#include "caption/caption_translator.h"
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
    // Snap cleanly to last ASCII or CJK delimiter so multi-byte terms are never chopped mid-word.
    size_t cut = std::string::npos;
    for (const char* delim : { ",", ";", "\xEF\xBC\x8C", "\xE3\x80\x81", "\xEF\xBC\x9B" }) {
        const size_t p = clean.rfind(delim);
        if (p != std::string::npos && (cut == std::string::npos || p > cut)) cut = p;
    }
    if (cut != std::string::npos && cut >= 4u) clean = trimAscii(clean.substr(0, cut));
    return clean;
}

bool isExplicitAcousticTagOnly(const std::string& raw) {
    const std::string low = toLowerAscii(trimAscii(raw));
    if (low.empty()) return false;
    static constexpr const char* kTags[] = {
        "[silence]", "(silence)", "[music]", "(music)", "[applause]", "(applause)",
        "[blank_audio]", "[inaudible]", "(inaudible)", "[noise]", "(noise)",
        "(laughter)", "[laughter]", "(laughing)", "[laughing]"
    };
    for (const char* tag : kTags) {
        if (low == tag) return true;
    }
    return false;
}

std::string stripTrailingQuoteClosers(std::string t) {
    t = trimAscii(std::move(t));
    while (!t.empty()) {
        if (t.back() == '"' || t.back() == '\'' || t.back() == ')' || t.back() == ']') { t.pop_back(); continue; }
        bool popped = false;
        for (const char* q : { "\xE2\x80\x9D", "\xE2\x80\x99", "\xE3\x80\x8D", "\xE3\x80\x8F", "\xEF\xBC\x89", "\xE3\x80\x91", "\xE3\x80\x8B" }) {
            const size_t n = std::strlen(q);
            if (t.size() >= n && t.compare(t.size() - n, n, q) == 0) { t.erase(t.size() - n); popped = true; break; }
        }
        if (!popped) break;
    }
    return t;
}

bool endsWithTerminalSentencePunct(const std::string& s) {
    const std::string t = stripTrailingQuoteClosers(s);
    if (t.empty()) return false;
    if (t.back() == '?' || t.back() == '!') return true;
    if (t.back() == '.' && (t.size() < 2 || t[t.size() - 2] != '.')) return true;
    for (const char* p : { "\xE3\x80\x82", "\xEF\xBC\x9F", "\xEF\xBC\x81", "\xD8\x9F", "\xDB\x94", "\xE0\xA5\xA4" }) {
        const size_t n = std::strlen(p);
        if (t.size() >= n && t.compare(t.size() - n, n, p) == 0) return true;
    }
    return false;
}

bool endsWithClauseOrSentencePunct(const std::string& s) {
    if (endsWithTerminalSentencePunct(s)) return true;
    const std::string t = stripTrailingQuoteClosers(s);
    if (t.empty()) return false;
    if (t.back() == ',' || t.back() == ';' || t.back() == ':') return true;
    for (const char* p : { "\xEF\xBC\x8C", "\xEF\xBC\x9B", "\xE3\x80\x81", "\xEF\xBC\x9A" }) {
        const size_t n = std::strlen(p);
        if (t.size() >= n && t.compare(t.size() - n, n, p) == 0) return true;
    }
    return false;
}

bool sharesConvergedInterimAnchor(const std::string& prevInterim, const std::string& nextInterim) {
    const std::string nPrev = normalizeCaptionCompareKey(prevInterim);
    const std::string nNext = normalizeCaptionCompareKey(nextInterim);
    if (nPrev.empty() || nNext.empty()) return false;
    const size_t minAnchor = std::min<size_t>({ 4u, countUtf8Codepoints(nPrev), countUtf8Codepoints(nNext) });
    if (minAnchor < 3u) return false;
    size_t iPrev = 0, iNext = 0, sharedHead = 0;
    while (iPrev < nPrev.size() && iNext < nNext.size() && sharedHead < minAnchor) {
        if (decodeUtf8Codepoint(nPrev, iPrev) != decodeUtf8Codepoint(nNext, iNext)) break;
        ++sharedHead;
    }
    return sharedHead >= minAnchor;
}

std::string filterRealtimeDetectedLang(const std::string& rawCode, const std::string& text) {
    if (rawCode.empty() || text.empty()) return rawCode;
    if (!captionTextCanPlausiblyBeTargetLang(text, rawCode)) return {};
    if ((bcp47MatchesTargetLanguage(rawCode, "zh") || bcp47MatchesTargetLanguage(rawCode, "ko") ||
         bcp47MatchesTargetLanguage(rawCode, "ru") || bcp47MatchesTargetLanguage(rawCode, "ar")) &&
        !captionTextAlreadyPureTargetLang(text, rawCode)) {
        return {};
    }
    if (bcp47MatchesTargetLanguage(rawCode, "ja")) {
        const ScriptCounts sc = countScriptsUtf8(text);
        if (sc.latin >= 8 && sc.cjkAll() < sc.latin) return {};
    }
    return rawCode;
}

} // namespace

RealtimeCaptionSession::RealtimeCaptionSession() = default;

RealtimeCaptionSession::~RealtimeCaptionSession() { stop(); }

std::string RealtimeCaptionSession::activeModelName() const {
    std::lock_guard<std::mutex> lk(metaMu_);
    return activeModelName_;
}

void RealtimeCaptionSession::resetPerConnectionParserState() {
    sawServerVadEvent_.store(false, std::memory_order_release);
    serverInActivity_.store(false, std::memory_order_release);
    hasVadEndAudioOffset_.store(false, std::memory_order_release);
    lastVadEndAudioOffsetMs_.store(0, std::memory_order_release);
    oaiServerInSpeech_.store(false, std::memory_order_release);
    serverTranscriptRxSeq_.store(0, std::memory_order_release);
    manualEmptyTurnStreak_.store(0, std::memory_order_release);
    openTurnLastTextChangeMs_.store(0, std::memory_order_release);
    openTurnPunctState_.store(0, std::memory_order_release);
    sessionCumTokens_.store(0, std::memory_order_release);
    openInterimEstTokens_.store(0, std::memory_order_release);
    std::lock_guard<std::mutex> plk(parseMu_);
    geminiTurnId_ = 0;
    interimStableFrames_ = 0;
    lastEmittedInterim_.clear();
    lastInterimLangCode_.clear();
    hadInterimInOpenTurn_ = false;
    manualTurnHadSpeech_ = false;
    serverActivityEndPending_ = false;
    activityEndPendingMs_ = 0;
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
        glossaryHint_ = trimAscii(truncateUtf8Bytes(trimAscii(cfg_.initialGlossaryHint), 960));
        languageCodes_ = sanitizeGeminiLanguageCodes(cfg_.initialLanguageCodes);
    }
    promptHintSeq_.store(0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> alk(audioMu_);
        chunkAccum_.clear();
        chunkAccum_.reserve(kChunkSamples100Ms * 2);
        preRoll_.clear();
        recentTurnTail_.clear();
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
    connectCancel_.store(true, std::memory_order_release);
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
    if (ac) { ac->routingActive.store(false, std::memory_order_release); ac->wakeLoop.store(true, std::memory_order_release); ac->cv.notify_all(); }
    if (sc) { sc->routingActive.store(false, std::memory_order_release); sc->wakeLoop.store(true, std::memory_order_release); sc->cv.notify_all(); }
    queueCv_.notify_all();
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
            std::vector<int16_t> chunk(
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
                    recentTurnTail_.clear();
                    bgmFloorRms_ = std::clamp(std::min(bgmFloorRms_, rawRms), 0.0005f, 0.035f);
                    smoothAudibleRms_ = rawRms;
                    for (auto& pr : preRoll_) {
                        recentTurnTail_.push_back(pr);
                        while (recentTurnTail_.size() > 4u) recentTurnTail_.pop_front();
                        toPush.push_back(OutboundItem{ OutboundItem::Kind::AudioPcm16k, std::move(pr), {}, true, chunkHasVoice });
                        ++activeChunksSinceCommit_;
                    }
                    preRoll_.clear();
                }
                if (gemManual) {
                    recentTurnTail_.push_back(chunk);
                    while (recentTurnTail_.size() > 4u) recentTurnTail_.pop_front();
                }
                toPush.push_back(OutboundItem{ OutboundItem::Kind::AudioPcm16k, std::move(chunk), {}, true, chunkHasVoice });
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
                const uint8_t punctSt = gemManual ? openTurnPunctState_.load(std::memory_order_acquire) : 0u;
                const bool hasInt = (lastChgMs != 0ULL);
                const uint64_t nowMs = hasInt ? platform::monotonicMs() : 0ULL;
                const uint64_t sinceChgMs = (hasInt && nowMs >= lastChgMs) ? (nowMs - lastChgMs) : 0ULL;

                const bool pureBgmFlush = gemManual && !hasInt &&
                    ((serverTranscriptRxSeq_.load(std::memory_order_acquire) == 0 && activeChunksSinceCommit_ >= 65u) ||
                     (activeChunksSinceCommit_ >= 80u && bgmDipChunks_ >= 2u) || activeChunksSinceCommit_ >= 90u);
                const bool bgmPauseCommit = gemManual &&
                    ((activeChunksSinceCommit_ >= 24u && bgmDipChunks_ >= 8u) ||
                     (hasInt && punctSt == 2u && activeChunksSinceCommit_ >= 35u &&
                      ((sinceChgMs >= 650ULL && bgmDipChunks_ >= 2u) || sinceChgMs >= 1150ULL)) ||
                     (hasInt && activeChunksSinceCommit_ >= 40u && bgmDipChunks_ >= 5u && sinceChgMs >= 900ULL) ||
                     (hasInt && punctSt >= 1u && activeChunksSinceCommit_ >= 95u &&
                      sinceChgMs >= 550ULL && bgmDipChunks_ >= 2u));
                const uint32_t softValley = gemManual ? 135u : 240u;
                const uint32_t hardValley = gemManual ? 165u : 280u;
                const bool energyValleySafetyCut = manualFraming &&
                    ((activeChunksSinceCommit_ >= softValley && (!gemManual || !hasInt || punctSt >= 1u || bgmDipChunks_ >= 2u) &&
                      ((prevAudibleRms_ > 0.0f && rawRms < prevAudibleRms_ * 0.58f) ||
                       (smoothAudibleRms_ > 0.0f && rawRms < smoothAudibleRms_ * 0.62f))) ||
                     activeChunksSinceCommit_ >= hardValley);
                prevAudibleRms_ = rawRms;
                if (pureBgmFlush || bgmPauseCommit || energyValleySafetyCut) {
                    if (cbs_.onWireTrace) cbs_.onWireTrace("PUSH_FLUSH", std::string(pureBgmFlush ? "pureBgm" : (bgmPauseCommit ? "bgmPause" : "energyValley")) + " act=" + std::to_string(activeChunksSinceCommit_) + " dip=" + std::to_string(bgmDipChunks_) + " rawRms=" + std::to_string(rawRms) + " gain=" + std::to_string(agc.appliedGain) + " punct=" + std::to_string(punctSt) + " sinceChg=" + std::to_string(sinceChgMs));
                    toPush.push_back(OutboundItem{ OutboundItem::Kind::FlushEnd, {}, {}, false, false });
                    openTurnLastTextChangeMs_.store(0, std::memory_order_release);
                    openTurnPunctState_.store(0, std::memory_order_release);
                    activeChunksSinceCommit_ = bgmDipChunks_ = 0;
                    smoothAudibleRms_ = rawRms;
                    if (pureBgmFlush) {
                        streamAwake_ = false;
                        preRoll_.clear();
                    }
                    recentTurnTail_.clear();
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
                            openTurnPunctState_.store(0, std::memory_order_release);
                            activeChunksSinceCommit_ = 0;
                        }
                        streamAwake_ = false;
                        preRoll_.clear();
                        recentTurnTail_.clear();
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
                preRoll_.push_back(std::move(chunk));
                while (preRoll_.size() > kPreRollChunks) preRoll_.pop_front();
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

    hearingSpeech_.store(nowHearing, std::memory_order_release);
    silentAudioChunks_.store(curSilentChunks, std::memory_order_release);

    if (!toPush.empty()) {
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
        wakeRequested_ = true;
    }
    if (!toPush.empty()) queueCv_.notify_one();
}

void RealtimeCaptionSession::setPaused(bool paused) {
    const bool prev = paused_.exchange(paused, std::memory_order_acq_rel);
    if (prev == paused) return;
    if (paused) {
        connectCancel_.store(true, std::memory_order_release);
        manualVadActive_.store(false, std::memory_order_release);
        hearingSpeech_.store(false, std::memory_order_release);
        silentAudioChunks_.store(99u, std::memory_order_release);
        {
            std::lock_guard<std::mutex> alk(audioMu_);
            chunkAccum_.clear();
            preRoll_.clear();
            recentTurnTail_.clear();
            streamAwake_ = false;
            silentChunksSinceVoice_ = activeChunksSinceCommit_ = bgmDipChunks_ = 0;
            bgmFloorRms_ = 0.0015f;
            prevAudibleRms_ = smoothAudibleRms_ = 0.0f;
            speechLeveler_.reset();
        }
        {
            std::lock_guard<std::mutex> qlk(queueMu_);
            sendQueue_.clear();
            wakeRequested_ = false;
        }
        std::shared_ptr<WsConnState> ac, sc;
        {
            std::lock_guard<std::mutex> clk(connMu_);
            savedResumptionHandle_.clear();
            ac = activeConn_;
            sc = standbyConn_;
        }
        if (ac) { ac->routingActive.store(false, std::memory_order_release); ac->wakeLoop.store(true, std::memory_order_release); ac->cv.notify_all(); }
        if (sc) { sc->routingActive.store(false, std::memory_order_release); sc->wakeLoop.store(true, std::memory_order_release); sc->cv.notify_all(); }
        queueCv_.notify_all();
    } else {
        if (!stopRequested_.load(std::memory_order_acquire)) {
            connectCancel_.store(false, std::memory_order_release);
        }
        {
            std::lock_guard<std::mutex> qlk(queueMu_);
            wakeRequested_ = true;
        }
        queueCv_.notify_all();
    }
}

void RealtimeCaptionSession::flushActiveSpeech() {
    if (!running_.load(std::memory_order_acquire)) return;
    bool hadAwake = false;
    std::vector<int16_t> tail;
    {
        std::lock_guard<std::mutex> alk(audioMu_);
        hadAwake = streamAwake_;
        if (streamAwake_ && !chunkAccum_.empty()) {
            tail = std::move(chunkAccum_);
            chunkAccum_.clear();
        }
        streamAwake_ = false;
        silentChunksSinceVoice_ = 0;
        activeChunksSinceCommit_ = 0;
        bgmDipChunks_ = 0;
        preRoll_.clear();
        recentTurnTail_.clear();
    }
    openTurnLastTextChangeMs_.store(0, std::memory_order_release);
    openTurnPunctState_.store(0, std::memory_order_release);
    hearingSpeech_.store(false, std::memory_order_release);
    silentAudioChunks_.store(99u, std::memory_order_release);
    if (!hadAwake) return;

    {
        std::lock_guard<std::mutex> qlk(queueMu_);
        if (!tail.empty()) sendQueue_.push_back(OutboundItem{ OutboundItem::Kind::AudioPcm16k, std::move(tail), {}, true });
        sendQueue_.push_back(OutboundItem{ OutboundItem::Kind::FlushEnd, {}, {}, false });
    }
    queueCv_.notify_one();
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
    const std::string cleanGlossary = trimAscii(truncateUtf8Bytes(trimAscii(glossaryHint), 960));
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
        queueCv_.notify_one();
    }
}

void RealtimeCaptionSession::flushLiveTranslateAccumIfNeeded(bool force) {
    std::lock_guard<std::mutex> elk(emitMu_);
    CaptionTurnUpdate flushUpd;
    bool hasFlush = false;
    {
        std::lock_guard<std::mutex> plk(parseMu_);
        if (liveTransInAccum_.empty()) return;
        const uint64_t now = platform::monotonicMs();
        const std::string verifiedLang = filterRealtimeDetectedLang(liveTransLastInLang_, liveTransInAccum_);
        const bool sameLang = !verifiedLang.empty() &&
                              bcp47MatchesTargetLanguage(verifiedLang, cfg_.targetLanguageCode);
        const bool convergedPauseBoundary =
            (liveTransInAccum_.size() >= 110u || liveTransInputFinished_) &&
            (liveTransLastInMs_ > 0 && now >= liveTransLastInMs_ + 650ULL) &&
            (liveTransLastUpdateMs_ > 0 && now >= liveTransLastUpdateMs_ + 500ULL) &&
            endsWithTerminalSentencePunct(liveTransInAccum_) &&
            ((!liveTransOutAccum_.empty() && endsWithTerminalSentencePunct(liveTransOutAccum_)) ||
             (sameLang && liveTransOutAccum_.empty()));
        const uint64_t idleLimitMs = (liveTransInputFinished_ && (!liveTransOutAccum_.empty() || sameLang))
            ? 1200ULL : 2500ULL;
        const bool idleElapsed = (liveTransLastUpdateMs_ > 0 && now >= liveTransLastUpdateMs_ + idleLimitMs);
        if (!force && !idleElapsed && !convergedPauseBoundary) return;
        const std::string cleanIn = sanitizeCaptionTranscript(liveTransInAccum_, /*streamingPartial=*/false);
        const std::string cleanOut = sanitizeCaptionTranscript(liveTransOutAccum_, /*streamingPartial=*/false, /*isTranslation=*/true);
        const std::string cleanLang = filterRealtimeDetectedLang(liveTransLastInLang_, cleanIn);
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
    CaptionTurnUpdate sealUpd;
    bool hasSeal = false;
    {
        std::lock_guard<std::mutex> plk(parseMu_);
        if (activityEndPendingMs_ == 0 || !hadInterimInOpenTurn_) {
            activityEndPendingMs_ = 0;
            return;
        }
        const uint64_t now = platform::monotonicMs();
        if (!force && now < activityEndPendingMs_ + 1200ULL) return;
        const uint64_t tid = (geminiTurnId_ != 0) ? geminiTurnId_ : ++nextTurnId_;
        const std::string text = sanitizeCaptionTranscript(std::move(lastEmittedInterim_), /*streamingPartial=*/false);
        const std::string lang = filterRealtimeDetectedLang(std::move(lastInterimLangCode_), text);
        geminiTurnId_ = interimStableFrames_ = 0;
        activityEndPendingMs_ = 0;
        serverActivityEndPending_ = false;
        lastEmittedInterim_.clear(); lastInterimLangCode_.clear();
        hadInterimInOpenTurn_ = false;
        if (!text.empty()) {
            sealUpd = CaptionTurnUpdate{ tid, text, text, /*isFinal=*/true, false, {}, /*atomicTurnRow=*/true, lang };
            hasSeal = true;
        }
    }
    if (hasSeal && !stopRequested_.load(std::memory_order_acquire)) {
        openInterimEstTokens_.store(0, std::memory_order_release);
        openTurnLastTextChangeMs_.store(0, std::memory_order_release);
        openTurnPunctState_.store(0, std::memory_order_release);
        serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
        emitTurnUpdateLocked(sealUpd);
    }
}

// Deferred ACTIVITY_END / turnComplete watchdog: if `gemini-transcribe-live-1` signaled turn/activity end
// and then genuinely dropped the matching `inputTranscription` FINAL for >= 1200ms (or before next turn starts),
// seal the open interim cleanly ONCE without ever fabricating premature duplicates!
void RealtimeCaptionSession::flushPendingActivityEndIfNeeded(bool force) {
    std::lock_guard<std::mutex> elk(emitMu_);
    flushPendingActivityEndLocked(force);
}

void RealtimeCaptionSession::noteClientActivityBoundary(bool isStart) {
    std::lock_guard<std::mutex> elk(emitMu_);
    if (isStart) {
        // Do NOT force-seal on client `activityStart`: Turn 1's authoritative `inputTranscription` FINAL
        // may still be in flight across network RTT after client `activityEnd`; only expire if 1200ms elapsed.
        flushPendingActivityEndLocked(/*force=*/false);
        std::lock_guard<std::mutex> plk(parseMu_);
        manualTurnHadSpeech_ = false;
        return;
    }
    bool emitPauseHint = false;
    std::string pausedText, lang;
    uint64_t turnId = 0;
    {
        std::lock_guard<std::mutex> plk(parseMu_);
        if (hadInterimInOpenTurn_ && !lastEmittedInterim_.empty() && activityEndPendingMs_ == 0) {
            activityEndPendingMs_ = platform::monotonicMs();
            turnId = geminiTurnId_;
            pausedText = lastEmittedInterim_;
            lang = filterRealtimeDetectedLang(lastInterimLangCode_, pausedText);
            emitPauseHint = true;
        }
    }
    if (emitPauseHint && !stopRequested_.load(std::memory_order_acquire)) {
        emitTurnUpdateLocked(CaptionTurnUpdate{
            turnId, {}, pausedText, /*isFinal=*/false, false, {}, /*atomicTurnRow=*/true, lang, /*speakerPaused=*/true
        });
    }
}

void RealtimeCaptionSession::handleIncomingJson(const std::shared_ptr<WsConnState>& connState,
                                                const std::string& jsonText,
                                                GeminiLiveWireMode wireMode) {
    if (!connState || stopRequested_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) return;

    if (isGeminiRealtimeKind(cfg_.kind)) {
        if (cbs_.onWireTrace) cbs_.onWireTrace("RX_RAW", std::string(connState->routingActive.load(std::memory_order_acquire) ? "[active] " : "[inactive] ") + jsonText);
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
                queueCv_.notify_all();
                logInfo("RealtimeCaption: Gemini GoAway received (timeLeft=" + ev.goAwayTimeLeft + "); scheduling rollover");
            }
        }

        if (!connState->routingActive.load(std::memory_order_acquire)) return;

        // 1. Native simultaneous interpreter mode (`models/gemini-4-live-translate`):
        //    Wait for `outputTranscription` / `generationComplete` / `turnComplete` (never seal prematurely
        //    on `ev.inputFinished` while translated output is still streaming!), and seal cleanly at
        //    converged sentence-pause boundaries so continuous lectures never become mega-rows.
        if (wireMode == GeminiLiveWireMode::LiveTranslate) {
            if (ev.hasModelOutput || ev.voiceActivityStart || ev.voiceActivityEnd) {
                noteServerRx(platform::monotonicMs());
            }
            if (ev.hasInputTransObj || ev.hasOutputTransObj || ev.turnComplete ||
                ev.generationComplete || ev.outputFinished || ev.inputFinished) {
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
                    // Ignore orphan late `outputTranscription` when no input turn is open (prevents next-turn pollution).
                    bool addedOutput = false;
                    if (!ev.outputTransText.empty() && !liveTransInAccum_.empty() &&
                        !isExplicitAcousticTagOnly(ev.outputTransText)) {
                        liveTransOutAccum_ += ev.outputTransText;
                        addedOutput = true;
                    }
                    if (!liveTransInAccum_.empty() && (addedInput || addedOutput)) {
                        liveTransLastUpdateMs_ = nowMs;
                    }

                    const std::string verifiedLang = filterRealtimeDetectedLang(liveTransLastInLang_, liveTransInAccum_);
                    const bool sameLang = !verifiedLang.empty() &&
                                          bcp47MatchesTargetLanguage(verifiedLang, cfg_.targetLanguageCode);
                    const bool outputDone = ev.turnComplete || ev.outputFinished ||
                                            (ev.generationComplete && (!liveTransOutAccum_.empty() || sameLang));
                    const bool sameLangDone = ev.inputFinished && sameLang && liveTransOutAccum_.empty();

                    if ((outputDone || sameLangDone) && !liveTransInAccum_.empty()) {
                        const std::string cleanIn = sanitizeCaptionTranscript(liveTransInAccum_, /*streamingPartial=*/false);
                        const std::string cleanOut = sanitizeCaptionTranscript(liveTransOutAccum_, /*streamingPartial=*/false, /*isTranslation=*/true);
                        const std::string cleanLang = filterRealtimeDetectedLang(liveTransLastInLang_, cleanIn);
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
                            upd.detectedLanguageCode = filterRealtimeDetectedLang(liveTransLastInLang_, liveIn);
                            emit = true;
                        }
                    }
                }
                if (emit) {
                    serverTranscriptRxSeq_.fetch_add(1, std::memory_order_acq_rel);
                    if (upd.isFinal) serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
                    emitTurnUpdateLocked(upd);
                }
            }
            return;
        }

        // 2. Dedicated live transcription mode (`models/gemini-transcribe-live-1`):
        //    `usageTotalTokens` is reported per-turn; accumulate across turns on this socket!
        if (ev.usageTotalTokens > 0) {
            sessionCumTokens_.fetch_add(static_cast<uint64_t>(ev.usageTotalTokens), std::memory_order_acq_rel);
        }
        if (ev.voiceActivityStart || ev.voiceActivityEnd) {
            sawServerVadEvent_.store(true, std::memory_order_release);
            serverInActivity_.store(ev.voiceActivityStart && !ev.voiceActivityEnd, std::memory_order_release);
            if (ev.voiceActivityEnd) {
                if (ev.hasVoiceActivityOffset) {
                    lastVadEndAudioOffsetMs_.store(ev.voiceActivityOffsetMs, std::memory_order_release);
                    hasVadEndAudioOffset_.store(true, std::memory_order_release);
                }
                serverVadEndSeq_.fetch_add(1, std::memory_order_acq_rel);
                queueCv_.notify_all();
            }
            noteServerRx(platform::monotonicMs());
        }

        // Do NOT force-seal on `ACTIVITY_START`: if the server sent `ACTIVITY_END` without `inputTranscription`,
        // it may be continuing the same turn across a brief pause (or Turn 1's FINAL may still be in flight).
        // Let the next `interimInputTranscription` seal Turn 1 iff `isDisjointPostActivityUtterance` is true!
        if (ev.voiceActivityStart) {
            flushPendingActivityEndIfNeeded(/*force=*/false);
            std::lock_guard<std::mutex> plk(parseMu_);
            manualTurnHadSpeech_ = false;
        }

        std::lock_guard<std::mutex> elk(emitMu_);

        // Skip speculative interim if the same frame already carries authoritative `inputTranscription`.
        if (!ev.interimText.empty() && !ev.hasInputTransObj) {
            const uint64_t nowMs = platform::monotonicMs();
            noteServerRx(nowMs);
            const std::string clean = sanitizeCaptionTranscript(ev.interimText, /*streamingPartial=*/true);
            bool needSealPrev = false;
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                if (!clean.empty() && activityEndPendingMs_ != 0 && hadInterimInOpenTurn_ &&
                    isDisjointPostActivityUtterance(lastEmittedInterim_, clean)) {
                    needSealPrev = true;
                }
            }
            if (needSealPrev) flushPendingActivityEndLocked(/*force=*/true);

            bool emit = false;
            uint64_t curTurnId = 0;
            std::string effLang;
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                if (serverInActivity_.load(std::memory_order_acquire)) {
                    activityEndPendingMs_ = 0;
                    serverActivityEndPending_ = false;
                } else if (activityEndPendingMs_ != 0 && !clean.empty()) {
                    // Trailing post-ACTIVITY_END refinement of Turn 1: refresh timer rather than disarming!
                    activityEndPendingMs_ = nowMs;
                }
                const std::string prevVerifiedLang = filterRealtimeDetectedLang(lastInterimLangCode_, lastEmittedInterim_);
                if (!ev.inputLanguageCode.empty()) lastInterimLangCode_ = ev.inputLanguageCode;
                if (!clean.empty()) {
                    effLang = filterRealtimeDetectedLang(
                        !ev.inputLanguageCode.empty() ? ev.inputLanguageCode : lastInterimLangCode_, clean);
                    const bool newlyLearnedLang = hadInterimInOpenTurn_ && prevVerifiedLang.empty() && !effLang.empty();
                    const bool textChanged = (clean != lastEmittedInterim_);
                    const bool bigEnough = (countUtf8Codepoints(clean) >= 4u);
                    if (!bigEnough) {
                        interimStableFrames_ = 0;
                    } else if (!lastEmittedInterim_.empty() && sharesConvergedInterimAnchor(lastEmittedInterim_, clean)) {
                        ++interimStableFrames_;
                    } else {
                        interimStableFrames_ = 1u;
                    }
                    if (textChanged || newlyLearnedLang) {
                        if (geminiTurnId_ == 0) geminiTurnId_ = ++nextTurnId_;
                        curTurnId = geminiTurnId_;
                        if (textChanged) {
                            lastEmittedInterim_ = clean;
                            openTurnLastTextChangeMs_.store(nowMs, std::memory_order_release);
                            const uint8_t pSt = endsWithTerminalSentencePunct(clean) ? 2u
                                : (endsWithClauseOrSentencePunct(clean) ? 1u : 0u);
                            openTurnPunctState_.store(pSt, std::memory_order_release);
                        }
                        hadInterimInOpenTurn_ = true;
                        manualTurnHadSpeech_ = true;
                        emit = true;
                    }
                }
            }
            if (!clean.empty()) {
                serverTranscriptRxSeq_.fetch_add(1, std::memory_order_acq_rel);
                openInterimEstTokens_.store(estimateCaptionUtf8Tokens(clean), std::memory_order_release);
            }
            if (emit) {
                emitTurnUpdateLocked(CaptionTurnUpdate{
                    curTurnId, {}, clean, /*isFinal=*/false, false, {}, /*atomicTurnRow=*/true, effLang
                });
            }
        }

        // Official Live API `inputTranscription` is the authoritative whole-turn transcript
        // (an empty `text` or explicit non-speech acoustic tag means non-speech -> retract speculative interim!).
        if (ev.hasInputTransObj) {
            std::string clean = sanitizeCaptionTranscript(ev.finalText, /*streamingPartial=*/false);
            const uint64_t nowMs = platform::monotonicMs();
            bool needSealPrev = false;
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                if (!clean.empty() && serverActivityEndPending_ && activityEndPendingMs_ != 0 &&
                    hadInterimInOpenTurn_ && interimStableFrames_ >= 3u &&
                    nowMs >= activityEndPendingMs_ + 500ULL &&
                    isDisjointPostActivityUtterance(lastEmittedInterim_, clean)) {
                    needSealPrev = true;
                }
            }
            if (needSealPrev) flushPendingActivityEndLocked(/*force=*/true);

            bool hadOpenInterim = false;
            uint64_t turnId = 0;
            std::string lang = ev.inputLanguageCode;
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                if (hadInterimInOpenTurn_ && !clean.empty() && !lastEmittedInterim_.empty()) {
                    clean = stabilizeFinalAgainstConvergedInterim(lastEmittedInterim_, clean, interimStableFrames_);
                }
                if (!clean.empty() || hadInterimInOpenTurn_) {
                    turnId = (geminiTurnId_ != 0) ? geminiTurnId_ : ++nextTurnId_;
                }
                geminiTurnId_ = 0;
                interimStableFrames_ = 0;
                if (lang.empty()) lang = lastInterimLangCode_;
                lastEmittedInterim_.clear();
                lastInterimLangCode_.clear();
                hadOpenInterim = hadInterimInOpenTurn_;
                hadInterimInOpenTurn_ = false;
                if (!clean.empty()) manualTurnHadSpeech_ = true;
                serverActivityEndPending_ = false;
                activityEndPendingMs_ = 0;
            }
            lang = filterRealtimeDetectedLang(lang, clean);
            openInterimEstTokens_.store(0, std::memory_order_release);
            openTurnLastTextChangeMs_.store(0, std::memory_order_release);
            openTurnPunctState_.store(0, std::memory_order_release);
            if (!clean.empty()) {
                serverTranscriptRxSeq_.fetch_add(1, std::memory_order_acq_rel);
                manualEmptyTurnStreak_.store(0, std::memory_order_release);
            } else if (manualVadActive_.load(std::memory_order_acquire)) {
                manualEmptyTurnStreak_.fetch_add(1, std::memory_order_acq_rel);
            }
            noteServerRx(nowMs);
            serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
            queueCv_.notify_all();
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
            // `inputTranscription` has no guaranteed ordering relative to `turnComplete` / `ACTIVITY_END`:
            // arm the 1200ms deferred watchdog and emit `speakerPaused=true` (`isFinal=false`) so an
            // authoritative `inputTranscription` arriving right afterward can still replace or retract!
            noteServerRx(platform::monotonicMs());
            bool emitPauseHint = false, emptyManualTurn = false;
            std::string pausedText, lang = ev.inputLanguageCode;
            uint64_t turnId = 0;
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                if (hadInterimInOpenTurn_ && !lastEmittedInterim_.empty()) {
                    serverActivityEndPending_ = true;
                    if (activityEndPendingMs_ == 0) {
                        activityEndPendingMs_ = platform::monotonicMs();
                        turnId = geminiTurnId_;
                        pausedText = lastEmittedInterim_;
                        if (lang.empty()) lang = lastInterimLangCode_;
                        emitPauseHint = true;
                    }
                } else if (ev.voiceActivityEnd && manualVadActive_.load(std::memory_order_acquire) &&
                           !manualTurnHadSpeech_) {
                    emptyManualTurn = true;
                }
            }
            if (emptyManualTurn) {
                manualEmptyTurnStreak_.fetch_add(1, std::memory_order_acq_rel);
                queueCv_.notify_all();
            }
            lang = filterRealtimeDetectedLang(lang, pausedText);
            if (emitPauseHint) {
                emitTurnUpdateLocked(CaptionTurnUpdate{
                    turnId, {}, pausedText, /*isFinal=*/false, false, {}, /*atomicTurnRow=*/true, lang, /*speakerPaused=*/true
                });
            }
        }
        return;
    }

    // 3. OpenAI Realtime Transcription (`gpt-live-transcribe`, `gpt-4o-mini-transcribe`)
    if (cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe) {
        handleOpenAiIncomingJson(connState, jsonText);
    }
}

} // namespace hoverdict
