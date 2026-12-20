#include "caption/realtime_caption_session.h"
#include "caption/caption_reconciler.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cmath>

namespace hoverdict {

namespace {

bool endsWithTerminalSentencePunct(const std::string& s) {
    std::string t = trimAscii(s);
    while (!t.empty() && (t.back() == '"' || t.back() == '\'' || t.back() == ')')) {
        t.pop_back();
    }
    if (t.empty()) return false;
    const char c = t.back();
    if (c == '.' || c == '?' || c == '!') return true;
    static constexpr const char* kCjk[] = { "\xE3\x80\x82", "\xEF\xBC\x9F", "\xEF\xBC\x81" };
    for (const char* p : kCjk) {
        const size_t n = std::char_traits<char>::length(p);
        if (t.size() >= n && t.compare(t.size() - n, n, p) == 0) return true;
    }
    return false;
}

std::string sanitizeSessionPromptHint(const std::string& raw, RealtimeStreamKind kind) {
    const size_t maxBytes = (kind == RealtimeStreamKind::GeminiLiveTranscribe) ? 1800u : 220u;
    std::string clean = trimAscii(raw);
    if (clean.size() <= maxBytes) return clean;
    clean = trimAscii(truncateUtf8Bytes(clean, maxBytes));
    // Snap back to the last complete delimiter so a Chinese/multi-byte term is never chopped mid-word.
    const size_t lastComma = clean.rfind(',');
    const size_t lastSemi = clean.rfind(';');
    size_t cut = std::string::npos;
    if (lastComma != std::string::npos) cut = lastComma;
    if (lastSemi != std::string::npos && (cut == std::string::npos || lastSemi > cut)) cut = lastSemi;
    if (cut != std::string::npos && cut >= 4u) {
        clean = trimAscii(clean.substr(0, cut));
    }
    return clean;
}

std::vector<std::string> normalizeSessionLanguageCodes(const std::vector<std::string>& raw) {
    std::vector<std::string> out;
    for (const auto& s : raw) {
        if (out.size() >= 3u) break;
        const std::string t = trimAscii(s);
        if (t.size() < 2u || t.size() > 16u) continue;
        bool dup = false;
        for (const auto& existing : out) {
            if (toLowerAscii(existing) == toLowerAscii(t)) { dup = true; break; }
        }
        if (!dup) out.push_back(t);
    }
    return out;
}

} // namespace

RealtimeCaptionSession::RealtimeCaptionSession() = default;

RealtimeCaptionSession::~RealtimeCaptionSession() {
    stop();
}

std::string RealtimeCaptionSession::activeModelName() const {
    std::lock_guard<std::mutex> lk(metaMu_);
    return activeModelName_;
}

void RealtimeCaptionSession::resetPerConnectionParserState() {
    std::lock_guard<std::mutex> plk(parseMu_);
    fallbackAccum_.clear();
    fallbackLastUpdateMs_ = 0;
    openaiItemDeltas_.clear();
    lastEmittedInterim_.clear();
}

void RealtimeCaptionSession::start(const RealtimeSessionConfig& cfg, RealtimeCaptionCallbacks cbs) {
    stop();
    cfg_ = cfg;
    cbs_ = std::move(cbs);
    stopRequested_.store(false, std::memory_order_release);
    paused_.store(false, std::memory_order_release);
    connected_.store(false, std::memory_order_release);
    hearingSpeech_.store(false, std::memory_order_release);
    silentAudioChunks_.store(99u, std::memory_order_release);
    serverFinalSeq_.store(0, std::memory_order_release);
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
        languageCodes_ = normalizeSessionLanguageCodes(cfg_.initialLanguageCodes);
    }
    promptHintSeq_.store(0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> alk(audioMu_);
        chunkAccum_.clear();
        chunkAccum_.reserve(kChunkSamples100Ms * 2);
        preRoll_.clear();
        streamAwake_ = false;
        silentChunksSinceVoice_ = 0;
        activeChunksSinceCommit_ = 0;
        noiseFloorRms_ = 0.0015f;
    }
    {
        std::lock_guard<std::mutex> qlk(queueMu_);
        sendQueue_.clear();
        wakeRequested_ = true;
        lastAudioEnqueueMs_ = platform::monotonicMs();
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
    running_.store(false, std::memory_order_release);
    connected_.store(false, std::memory_order_release);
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
        ac->wakeLoop.store(true, std::memory_order_release);
        ac->cv.notify_all();
    }
    if (sc) {
        sc->routingActive.store(false, std::memory_order_release);
        sc->wakeLoop.store(true, std::memory_order_release);
        sc->cv.notify_all();
    }
    queueCv_.notify_all();
    if (worker_.joinable()) {
        if (worker_.get_id() != std::this_thread::get_id()) {
            worker_.join();
        }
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
    const bool isGemini = (cfg_.kind == RealtimeStreamKind::GeminiLiveTranscribe);
    const bool oaiManual = (cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe) &&
                           useManualCommit_.load(std::memory_order_acquire);

    {
        std::lock_guard<std::mutex> alk(audioMu_);
        chunkAccum_.insert(chunkAccum_.end(), samples, samples + count);

        while (chunkAccum_.size() >= kChunkSamples100Ms) {
            std::vector<int16_t> chunk(chunkAccum_.begin(),
                                       chunkAccum_.begin() + static_cast<std::ptrdiff_t>(kChunkSamples100Ms));
            chunkAccum_.erase(chunkAccum_.begin(),
                              chunkAccum_.begin() + static_cast<std::ptrdiff_t>(kChunkSamples100Ms));

            int32_t peak = 0;
            double sumSq = 0.0;
            for (int16_t s : chunk) {
                const int32_t a = (s == -32768) ? 32767 : (s < 0 ? -s : s);
                if (a > peak) peak = a;
                const double f = static_cast<double>(s) / 32768.0;
                sumSq += f * f;
            }
            const float rms = static_cast<float>(std::sqrt(sumSq / static_cast<double>(chunk.size())));
            const float thresh = std::clamp(noiseFloorRms_ * (streamAwake_ ? 1.65f : 2.0f), 0.0018f, 0.016f);
            const bool audible = (peak >= 90 && rms >= thresh);

            if (!audible && !streamAwake_) {
                noiseFloorRms_ = std::clamp(noiseFloorRms_ * 0.94f + rms * 0.06f, 0.0008f, 0.008f);
            } else if (streamAwake_ && rms < noiseFloorRms_ * 1.15f) {
                noiseFloorRms_ = std::clamp(noiseFloorRms_ * 0.96f + rms * 0.04f, 0.0008f, 0.008f);
            }

            if (audible) {
                silentChunksSinceVoice_ = 0;
                if (!streamAwake_) {
                    // Wake immediately on first audible 100ms frame (prepending 500ms pre-roll).
                    streamAwake_ = true;
                    activeChunksSinceCommit_ = 0;
                    for (auto& pr : preRoll_) {
                        OutboundItem it;
                        it.kind = OutboundItem::Kind::AudioPcm16k;
                        it.pcm = std::move(pr);
                        it.isAudible = true;
                        toPush.push_back(std::move(it));
                    }
                    preRoll_.clear();
                }
                OutboundItem it;
                it.kind = OutboundItem::Kind::AudioPcm16k;
                it.pcm = std::move(chunk);
                it.isAudible = true;
                toPush.push_back(std::move(it));
                ++activeChunksSinceCommit_;

                if (oaiManual && activeChunksSinceCommit_ >= 65) {
                    OutboundItem fl;
                    fl.kind = OutboundItem::Kind::FlushEnd;
                    toPush.push_back(std::move(fl));
                    activeChunksSinceCommit_ = 0;
                }
            } else if (streamAwake_) {
                ++silentChunksSinceVoice_;
                if (oaiManual) {
                    // OpenAI manual-commit (`turn_detection: null`): 400ms trailing room tone -> commit & idle.
                    OutboundItem it;
                    it.kind = OutboundItem::Kind::AudioPcm16k;
                    it.pcm = chunk;
                    it.isAudible = false;
                    toPush.push_back(std::move(it));
                    if (silentChunksSinceVoice_ >= 4) {
                        if (activeChunksSinceCommit_ >= 1) {
                            OutboundItem fl;
                            fl.kind = OutboundItem::Kind::FlushEnd;
                            toPush.push_back(std::move(fl));
                            activeChunksSinceCommit_ = 0;
                        }
                        streamAwake_ = false;
                        preRoll_.clear();
                        preRoll_.push_back(std::move(chunk));
                    }
                } else {
                    // Server-VAD streams: Gemini default VAD finalizes naturally at ~800ms silence; keeping
                    // 3.5s quiet room tone before sending `audioStreamEnd: true` preserves acoustic/VAD
                    // continuity across natural Chinese thinking pauses without premature stream resets.
                    const uint32_t maxTrailSilent = isGemini ? 35u : 24u;
                    if (silentChunksSinceVoice_ <= maxTrailSilent) {
                        OutboundItem it;
                        it.kind = OutboundItem::Kind::AudioPcm16k;
                        it.pcm = std::move(chunk);
                        it.isAudible = false;
                        toPush.push_back(std::move(it));
                    } else {
                        OutboundItem fl;
                        fl.kind = OutboundItem::Kind::FlushEnd;
                        toPush.push_back(std::move(fl));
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
        nowHearing = streamAwake_ && (silentChunksSinceVoice_ <= 3);
        curSilentChunks = streamAwake_ ? silentChunksSinceVoice_ : 99u;
    }

    hearingSpeech_.store(nowHearing, std::memory_order_release);
    silentAudioChunks_.store(curSilentChunks, std::memory_order_release);

    if (!toPush.empty()) {
        std::lock_guard<std::mutex> qlk(queueMu_);
        for (auto& item : toPush) {
            while (sendQueue_.size() >= kMaxQueuedChunks) {
                if (sendQueue_.front().kind == OutboundItem::Kind::FlushEnd && sendQueue_.size() > 1) {
                    sendQueue_.erase(sendQueue_.begin() + 1);
                } else {
                    sendQueue_.pop_front();
                }
            }
            sendQueue_.push_back(std::move(item));
        }
        lastAudioEnqueueMs_ = platform::monotonicMs();
        wakeRequested_ = true;
    }
    if (!toPush.empty()) {
        queueCv_.notify_one();
    }
}

void RealtimeCaptionSession::setPaused(bool paused) {
    const bool prev = paused_.exchange(paused, std::memory_order_acq_rel);
    if (prev == paused) return;
    if (paused) {
        hearingSpeech_.store(false, std::memory_order_release);
        silentAudioChunks_.store(99u, std::memory_order_release);
        {
            std::lock_guard<std::mutex> alk(audioMu_);
            chunkAccum_.clear();
            preRoll_.clear();
            streamAwake_ = false;
            silentChunksSinceVoice_ = 0;
            activeChunksSinceCommit_ = 0;
        }
        {
            std::lock_guard<std::mutex> qlk(queueMu_);
            sendQueue_.clear();
            wakeRequested_ = false;
        }
        resetPerConnectionParserState();
        std::shared_ptr<WsConnState> ac, sc;
        {
            std::lock_guard<std::mutex> clk(connMu_);
            savedResumptionHandle_.clear();
            ac = activeConn_;
            sc = standbyConn_;
        }
        if (ac) {
            ac->routingActive.store(false, std::memory_order_release);
            ac->wakeLoop.store(true, std::memory_order_release);
            ac->cv.notify_all();
        }
        if (sc) {
            sc->routingActive.store(false, std::memory_order_release);
            sc->wakeLoop.store(true, std::memory_order_release);
            sc->cv.notify_all();
        }
        queueCv_.notify_all();
    } else {
        {
            std::lock_guard<std::mutex> qlk(queueMu_);
            wakeRequested_ = true;
            lastAudioEnqueueMs_ = platform::monotonicMs();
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
        preRoll_.clear();
    }
    hearingSpeech_.store(false, std::memory_order_release);
    silentAudioChunks_.store(99u, std::memory_order_release);
    if (!hadAwake) return;

    {
        std::lock_guard<std::mutex> qlk(queueMu_);
        if (!tail.empty()) {
            OutboundItem it;
            it.kind = OutboundItem::Kind::AudioPcm16k;
            it.pcm = std::move(tail);
            it.isAudible = true;
            sendQueue_.push_back(std::move(it));
        }
        OutboundItem fl;
        fl.kind = OutboundItem::Kind::FlushEnd;
        sendQueue_.push_back(std::move(fl));
        lastAudioEnqueueMs_ = platform::monotonicMs();
    }
    queueCv_.notify_one();
}

void RealtimeCaptionSession::updatePromptHint(const std::string& promptHint) {
    std::vector<std::string> keepLangs;
    {
        std::lock_guard<std::mutex> lk(metaMu_);
        keepLangs = languageCodes_;
    }
    updateSessionContext(promptHint, keepLangs);
}

void RealtimeCaptionSession::updateSessionContext(const std::string& promptHint,
                                                  const std::vector<std::string>& languageCodes) {
    const std::string clean = sanitizeSessionPromptHint(promptHint, cfg_.kind);
    const std::vector<std::string> cleanLangs = normalizeSessionLanguageCodes(languageCodes);
    bool promptChanged = false;
    bool langChanged = false;
    {
        std::lock_guard<std::mutex> lk(metaMu_);
        if (promptHint_ != clean) {
            promptHint_ = clean;
            promptChanged = true;
        }
        if (languageCodes_ != cleanLangs) {
            languageCodes_ = cleanLangs;
            langChanged = true;
        }
    }
    if (!promptChanged && !langChanged) return;
    promptHintSeq_.fetch_add(1, std::memory_order_acq_rel);
    if (!running_.load(std::memory_order_acquire) ||
        stopRequested_.load(std::memory_order_acquire) ||
        paused_.load(std::memory_order_acquire)) {
        return;
    }
    if (cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe &&
        promptChanged &&
        connected_.load(std::memory_order_acquire)) {
        {
            std::lock_guard<std::mutex> qlk(queueMu_);
            sendQueue_.erase(std::remove_if(sendQueue_.begin(), sendQueue_.end(), [](const OutboundItem& it) {
                return it.kind == OutboundItem::Kind::UpdatePrompt;
            }), sendQueue_.end());
            OutboundItem up;
            up.kind = OutboundItem::Kind::UpdatePrompt;
            up.promptHint = clean;
            sendQueue_.push_back(std::move(up));
        }
        queueCv_.notify_one();
    } else if (cfg_.kind == RealtimeStreamKind::GeminiLiveTranscribe &&
               connected_.load(std::memory_order_acquire)) {
        // Wake the active Gemini Live loop so it can pre-warm a fresh socket with updated
        // `languageCodes` / `customVocabulary` and swap seamlessly at the next clean speech pause.
        queueCv_.notify_one();
    }
}

void RealtimeCaptionSession::flushFallbackAccumIfNeeded(bool force) {
    std::string toCommit;
    {
        std::lock_guard<std::mutex> plk(parseMu_);
        if (fallbackAccum_.empty()) return;
        const uint64_t now = platform::monotonicMs();
        const bool idleElapsed = (fallbackLastUpdateMs_ > 0 && now >= fallbackLastUpdateMs_ + 750ULL);
        const bool punctDone = endsWithTerminalSentencePunct(fallbackAccum_);
        if (!force && !idleElapsed && !punctDone) return;
        toCommit = sanitizeCaptionTranscript(std::move(fallbackAccum_));
        fallbackAccum_.clear();
        fallbackLastUpdateMs_ = 0;
        lastEmittedInterim_.clear();
    }
    if (!toCommit.empty() && cbs_.onFinalTranscript && !stopRequested_.load(std::memory_order_acquire)) {
        serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
        cbs_.onFinalTranscript(toCommit);
    }
}

void RealtimeCaptionSession::handleIncomingJson(const std::shared_ptr<WsConnState>& connState,
                                                const std::string& jsonText,
                                                bool isDedicatedTranscribe) {
    if (!connState || stopRequested_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) return;

    if (cfg_.kind == RealtimeStreamKind::GeminiLiveTranscribe) {
        GeminiLiveServerEvent ev;
        if (!parseGeminiLiveServerMessage(jsonText, ev)) return;

        if (ev.isSetupComplete || ev.isGoAway || !ev.resumptionHandle.empty()) {
            {
                std::lock_guard<std::mutex> wlk(connState->mu);
                if (ev.isSetupComplete) connState->setupComplete = true;
                if (ev.isGoAway) {
                    connState->goAwayReceived = true;
                    connState->wakeLoop.store(true, std::memory_order_release);
                }
                if (ev.resumptionValid && !ev.resumptionHandle.empty()) {
                    connState->resumptionHandle = ev.resumptionHandle;
                }
            }
            if (ev.isSetupComplete) connState->cv.notify_all();
            if (ev.isGoAway) {
                queueCv_.notify_all();
                logInfo("RealtimeCaption: Gemini GoAway received (timeLeft=" + ev.goAwayTimeLeft + "); scheduling rollover");
            }
        }

        if (!connState->routingActive.load(std::memory_order_acquire)) return;

        if (!ev.interimText.empty()) {
            const std::string clean = sanitizeCaptionTranscript(ev.interimText, /*streamingPartial=*/true);
            bool emit = false;
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                if (!clean.empty() && clean != lastEmittedInterim_) {
                    lastEmittedInterim_ = clean;
                    emit = true;
                }
            }
            if (emit) {
                lastServerRxMs_.store(platform::monotonicMs(), std::memory_order_release);
                if (cbs_.onInterimTranscript) cbs_.onInterimTranscript(clean);
            }
        }

        if (!ev.finalText.empty()) {
            if (isDedicatedTranscribe) {
                const std::string clean = sanitizeCaptionTranscript(ev.finalText);
                {
                    std::lock_guard<std::mutex> plk(parseMu_);
                    lastEmittedInterim_.clear();
                }
                if (!clean.empty()) {
                    lastServerRxMs_.store(platform::monotonicMs(), std::memory_order_release);
                    serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
                    if (cbs_.onFinalTranscript) cbs_.onFinalTranscript(clean);
                }
            } else {
                std::string interimToEmit;
                std::string finalToEmit;
                {
                    std::lock_guard<std::mutex> plk(parseMu_);
                    if (fallbackAccum_.empty()) {
                        fallbackAccum_ = ev.finalText;
                    } else if (ev.finalText.size() > fallbackAccum_.size() &&
                               ev.finalText.compare(0, fallbackAccum_.size(), fallbackAccum_) == 0) {
                        fallbackAccum_ = ev.finalText;
                    } else {
                        fallbackAccum_ += ev.finalText;
                    }
                    fallbackLastUpdateMs_ = platform::monotonicMs();
                    const std::string clean = sanitizeCaptionTranscript(fallbackAccum_);
                    if (ev.inputFinished || ev.turnComplete || endsWithTerminalSentencePunct(clean)) {
                        finalToEmit = clean;
                        fallbackAccum_.clear();
                        fallbackLastUpdateMs_ = 0;
                        lastEmittedInterim_.clear();
                    } else if (!clean.empty() && clean != lastEmittedInterim_) {
                        lastEmittedInterim_ = clean;
                        interimToEmit = clean;
                    }
                }
                if (!finalToEmit.empty()) {
                    lastServerRxMs_.store(platform::monotonicMs(), std::memory_order_release);
                    serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
                    if (cbs_.onFinalTranscript) cbs_.onFinalTranscript(finalToEmit);
                } else if (!interimToEmit.empty()) {
                    lastServerRxMs_.store(platform::monotonicMs(), std::memory_order_release);
                    if (cbs_.onInterimTranscript) cbs_.onInterimTranscript(interimToEmit);
                }
            }
        } else if (!isDedicatedTranscribe && (ev.turnComplete || ev.hasModelOutput)) {
            flushFallbackAccumIfNeeded(/*force=*/true);
        }
        return;
    }

    if (cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe) {
        OpenAiRealtimeServerEvent ev;
        if (!parseOpenAiRealtimeServerMessage(jsonText, ev)) return;

        if (ev.type == "session.updated" || ev.type == "transcription_session.updated") {
            {
                std::lock_guard<std::mutex> wlk(connState->mu);
                connState->setupComplete = true;
            }
            connState->cv.notify_all();
            return;
        }
        if (ev.type == "error") {
            const std::string detail = ev.errorMessage.empty() ? ev.errorCode : ev.errorMessage;
            {
                std::lock_guard<std::mutex> wlk(connState->mu);
                if (!connState->setupComplete) {
                    connState->peerError = detail;
                    connState->peerClosed = true;
                    connState->wakeLoop.store(true, std::memory_order_release);
                    connState->cv.notify_all();
                    return;
                }
            }
            logWarn("RealtimeCaption [OpenAI]: server error: " + detail);
            return;
        }

        if (!connState->routingActive.load(std::memory_order_acquire)) return;

        if (ev.type == "conversation.item.input_audio_transcription.delta") {
            if (ev.delta.empty()) return;
            std::string rawAccum;
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                std::string& buf = openaiItemDeltas_[ev.itemId];
                buf += ev.delta;
                rawAccum = buf;
            }
            std::string interim = sanitizeCaptionTranscript(rawAccum, /*streamingPartial=*/true);
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                if (interim == lastEmittedInterim_) interim.clear();
                else if (!interim.empty()) lastEmittedInterim_ = interim;
            }
            if (!interim.empty()) {
                lastServerRxMs_.store(platform::monotonicMs(), std::memory_order_release);
                if (cbs_.onInterimTranscript) cbs_.onInterimTranscript(interim);
            }
            return;
        }
        if (ev.type == "conversation.item.input_audio_transcription.completed") {
            std::string raw;
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                auto it = openaiItemDeltas_.find(ev.itemId);
                raw = !ev.transcript.empty() ? ev.transcript : (it != openaiItemDeltas_.end() ? it->second : std::string{});
                if (it != openaiItemDeltas_.end()) openaiItemDeltas_.erase(it);
                if (openaiItemDeltas_.size() > 32) openaiItemDeltas_.clear();
                lastEmittedInterim_.clear();
            }
            const std::string finalStr = sanitizeCaptionTranscript(std::move(raw));
            if (!finalStr.empty()) {
                lastServerRxMs_.store(platform::monotonicMs(), std::memory_order_release);
                serverFinalSeq_.fetch_add(1, std::memory_order_acq_rel);
                if (cbs_.onFinalTranscript) cbs_.onFinalTranscript(finalStr);
            }
        }
    }
}

} // namespace hoverdict
