#include "caption/realtime_caption_session.h"
#include "caption/caption_reconciler.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <chrono>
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

bool isAuthOrBillingFatalError(const std::string& msg) {
    const std::string low = toLowerAscii(msg);
    return low.find("http 401") != std::string::npos ||
           low.find("http 402") != std::string::npos ||
           low.find("http 403") != std::string::npos ||
           low.find("api key") != std::string::npos ||
           low.find("invalid_api_key") != std::string::npos ||
           low.find("unauthorized") != std::string::npos ||
           low.find("permission") != std::string::npos ||
           low.find("quota") != std::string::npos ||
           low.find("billing") != std::string::npos;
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

void RealtimeCaptionSession::start(const RealtimeSessionConfig& cfg, RealtimeCaptionCallbacks cbs) {
    stop();
    cfg_ = cfg;
    cbs_ = std::move(cbs);
    stopRequested_.store(false, std::memory_order_release);
    paused_.store(false, std::memory_order_release);
    connected_.store(false, std::memory_order_release);
    hearingSpeech_.store(false, std::memory_order_release);
    const bool defaultManualCommit =
        (cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe) &&
        (trimAscii(cfg_.modelOverride).empty() ||
         toLowerAscii(cfg_.modelOverride).find("live-transcribe") != std::string::npos);
    useManualCommit_.store(defaultManualCommit, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(metaMu_);
        activeModelName_.clear();
        promptHint_ = trimAscii(truncateUtf8Bytes(trimAscii(cfg_.initialPromptHint), 220));
    }
    {
        std::lock_guard<std::mutex> alk(audioMu_);
        chunkAccum_.clear();
        chunkAccum_.reserve(kChunkSamples100Ms * 2);
        preRoll_.clear();
        streamAwake_ = false;
        silentChunksSinceVoice_ = 0;
        activeChunksSinceCommit_ = 0;
        voiceStreakChunks_ = 0;
        noiseFloorRms_ = 0.0020f;
    }
    {
        std::lock_guard<std::mutex> qlk(queueMu_);
        sendQueue_.clear();
        wakeRequested_ = true;
        lastAudioEnqueueMs_ = platform::monotonicMs();
    }
    {
        std::lock_guard<std::mutex> plk(parseMu_);
        fallbackAccum_.clear();
        fallbackLastUpdateMs_ = 0;
        openaiItemDeltas_.clear();
        lastEmittedInterim_.clear();
    }
    {
        std::lock_guard<std::mutex> wlk(wsEventMu_);
        setupComplete_ = false;
        peerClosed_ = false;
        peerCloseCode_ = 0;
        peerCloseReason_.clear();
        peerError_.clear();
        goAwayReceived_ = false;
        resumptionHandle_.clear();
    }

    running_.store(true, std::memory_order_release);
    worker_ = std::thread([this]() { runLoop(); });
}

void RealtimeCaptionSession::stop() {
    stopRequested_.store(true, std::memory_order_release);
    running_.store(false, std::memory_order_release);
    connected_.store(false, std::memory_order_release);
    hearingSpeech_.store(false, std::memory_order_release);
    queueCv_.notify_all();
    wsEventCv_.notify_all();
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
            const float thresh = std::clamp(noiseFloorRms_ * (streamAwake_ ? 1.75f : 2.15f), 0.0022f, 0.030f);
            const bool audible = (peak >= 140 && rms >= thresh);

            if (!audible && !streamAwake_) {
                noiseFloorRms_ = std::clamp(noiseFloorRms_ * 0.94f + rms * 0.06f, 0.0012f, 0.014f);
            }

            if (audible) {
                ++voiceStreakChunks_;
                silentChunksSinceVoice_ = 0;
                if (!streamAwake_) {
                    // Wake immediately on first clearly audible 100ms frame (prepending 300ms pre-roll).
                    streamAwake_ = true;
                    activeChunksSinceCommit_ = 0;
                    for (auto& pr : preRoll_) {
                        OutboundItem it;
                        it.kind = OutboundItem::Kind::AudioPcm16k;
                        it.pcm = std::move(pr);
                        toPush.push_back(std::move(it));
                    }
                    preRoll_.clear();
                }
                OutboundItem it;
                it.kind = OutboundItem::Kind::AudioPcm16k;
                it.pcm = std::move(chunk);
                toPush.push_back(std::move(it));
                ++activeChunksSinceCommit_;
                // Periodic commit during continuous fast speech (helps manual-commit OpenAI gpt-live-transcribe)
                if (oaiManual && activeChunksSinceCommit_ >= 65) {
                    OutboundItem fl;
                    fl.kind = OutboundItem::Kind::FlushEnd;
                    toPush.push_back(std::move(fl));
                    activeChunksSinceCommit_ = 0;
                }
            } else if (streamAwake_) {
                voiceStreakChunks_ = 0;
                ++silentChunksSinceVoice_;
                if (oaiManual) {
                    // OpenAI manual-commit (`turn_detection: null`): stream 400ms trailing room tone, commit
                    // immediately (even for 100-200ms short replies like "Yes"/"OK"/"好" since 300ms pre-roll
                    // is already buffered), and go idle WITHOUT uploading/force-committing 2.0s of pure silence!
                    OutboundItem it;
                    it.kind = OutboundItem::Kind::AudioPcm16k;
                    it.pcm = chunk;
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
                } else if (silentChunksSinceVoice_ <= 24) {
                    // Server-VAD streams (Gemini Live / OpenAI server_vad): stream trailing silence (up to 2.4s)
                    // so server-side activity detection commits naturally.
                    OutboundItem it;
                    it.kind = OutboundItem::Kind::AudioPcm16k;
                    it.pcm = std::move(chunk);
                    toPush.push_back(std::move(it));
                } else {
                    // Prolonged silence (>2.4s): send explicit stream end flush and go zero-cost idle!
                    OutboundItem fl;
                    fl.kind = OutboundItem::Kind::FlushEnd;
                    toPush.push_back(std::move(fl));
                    streamAwake_ = false;
                    activeChunksSinceCommit_ = 0;
                    preRoll_.clear();
                    preRoll_.push_back(std::move(chunk));
                }
            } else {
                voiceStreakChunks_ = 0;
                preRoll_.push_back(std::move(chunk));
                while (preRoll_.size() > kPreRollChunks) preRoll_.pop_front();
            }
        }
        nowHearing = streamAwake_ && (silentChunksSinceVoice_ <= 3);
    }

    hearingSpeech_.store(nowHearing, std::memory_order_release);

    if (!toPush.empty()) {
        std::lock_guard<std::mutex> qlk(queueMu_);
        for (auto& item : toPush) {
            while (sendQueue_.size() >= kMaxQueuedChunks) {
                // Keep real-time head fresh under network stalls; preserve FlushEnd markers.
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
        {
            std::lock_guard<std::mutex> alk(audioMu_);
            chunkAccum_.clear();
            preRoll_.clear();
            streamAwake_ = false;
            silentChunksSinceVoice_ = 0;
            activeChunksSinceCommit_ = 0;
            voiceStreakChunks_ = 0;
        }
        {
            std::lock_guard<std::mutex> qlk(queueMu_);
            sendQueue_.clear();
            wakeRequested_ = false;
        }
        {
            std::lock_guard<std::mutex> plk(parseMu_);
            fallbackAccum_.clear();
            fallbackLastUpdateMs_ = 0;
            openaiItemDeltas_.clear();
            lastEmittedInterim_.clear();
        }
        {
            std::lock_guard<std::mutex> wlk(wsEventMu_);
            resumptionHandle_.clear();
        }
        queueCv_.notify_all();
        wsEventCv_.notify_all();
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
    if (!hadAwake) return;

    {
        std::lock_guard<std::mutex> qlk(queueMu_);
        if (!tail.empty()) {
            OutboundItem it;
            it.kind = OutboundItem::Kind::AudioPcm16k;
            it.pcm = std::move(tail);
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
    const std::string clean = trimAscii(truncateUtf8Bytes(trimAscii(promptHint), 220));
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(metaMu_);
        if (promptHint_ != clean) {
            promptHint_ = clean;
            changed = true;
        }
    }
    if (!changed || !running_.load(std::memory_order_acquire) ||
        stopRequested_.load(std::memory_order_acquire) ||
        paused_.load(std::memory_order_acquire)) {
        return;
    }
    // Live in-band prompt update for OpenAI Realtime transcription sessions (zero reconnect!)
    if (cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe &&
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
        cbs_.onFinalTranscript(toCommit);
    }
}

void RealtimeCaptionSession::handleIncomingJson(const std::string& jsonText,
                                                bool isDedicatedTranscribe) {
    if (stopRequested_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) return;

    if (cfg_.kind == RealtimeStreamKind::GeminiLiveTranscribe) {
        GeminiLiveServerEvent ev;
        if (!parseGeminiLiveServerMessage(jsonText, ev)) return;

        if (ev.isSetupComplete || ev.isGoAway || !ev.resumptionHandle.empty()) {
            {
                std::lock_guard<std::mutex> wlk(wsEventMu_);
                if (ev.isSetupComplete) setupComplete_ = true;
                if (ev.isGoAway) goAwayReceived_ = true;
                if (ev.resumptionValid && !ev.resumptionHandle.empty()) {
                    resumptionHandle_ = ev.resumptionHandle;
                }
            }
            if (ev.isSetupComplete) wsEventCv_.notify_all();
            if (ev.isGoAway) {
                logInfo("RealtimeCaption: Gemini GoAway received (timeLeft=" + ev.goAwayTimeLeft + "); scheduling rollover");
            }
        }

        if (!ev.interimText.empty()) {
            const std::string clean = sanitizeCaptionTranscript(ev.interimText);
            bool emit = false;
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                if (!clean.empty() && clean != lastEmittedInterim_) {
                    lastEmittedInterim_ = clean;
                    emit = true;
                }
            }
            if (emit && cbs_.onInterimTranscript) {
                cbs_.onInterimTranscript(clean);
            }
        }

        if (!ev.finalText.empty()) {
            if (isDedicatedTranscribe) {
                const std::string clean = sanitizeCaptionTranscript(ev.finalText);
                {
                    std::lock_guard<std::mutex> plk(parseMu_);
                    lastEmittedInterim_.clear();
                }
                if (!clean.empty() && cbs_.onFinalTranscript) {
                    cbs_.onFinalTranscript(clean);
                }
            } else {
                // Native-audio fallback models (gemini-live-1 / gemini-2.5-flash-native-audio) may stream
                // incremental tokens inside `inputTranscription.text`. Accumulate and emit interim immediately!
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
                if (!finalToEmit.empty() && cbs_.onFinalTranscript) {
                    cbs_.onFinalTranscript(finalToEmit);
                } else if (!interimToEmit.empty() && cbs_.onInterimTranscript) {
                    cbs_.onInterimTranscript(interimToEmit);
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
                std::lock_guard<std::mutex> wlk(wsEventMu_);
                setupComplete_ = true;
            }
            wsEventCv_.notify_all();
            return;
        }
        if (ev.type == "error") {
            const std::string detail = ev.errorMessage.empty() ? ev.errorCode : ev.errorMessage;
            {
                std::lock_guard<std::mutex> wlk(wsEventMu_);
                if (!setupComplete_) {
                    peerError_ = detail;
                    peerClosed_ = true;
                    wsEventCv_.notify_all();
                    return;
                }
            }
            logWarn("RealtimeCaption [OpenAI]: server error: " + detail);
            return;
        }
        if (ev.type == "conversation.item.input_audio_transcription.delta") {
            if (ev.delta.empty()) return;
            std::string interim;
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                std::string& buf = openaiItemDeltas_[ev.itemId];
                buf += ev.delta;
                interim = sanitizeCaptionTranscript(buf);
                if (interim == lastEmittedInterim_) interim.clear();
                else if (!interim.empty()) lastEmittedInterim_ = interim;
            }
            if (!interim.empty() && cbs_.onInterimTranscript) {
                cbs_.onInterimTranscript(interim);
            }
            return;
        }
        if (ev.type == "conversation.item.input_audio_transcription.completed") {
            std::string finalStr;
            {
                std::lock_guard<std::mutex> plk(parseMu_);
                auto it = openaiItemDeltas_.find(ev.itemId);
                std::string raw = !ev.transcript.empty() ? ev.transcript : (it != openaiItemDeltas_.end() ? it->second : std::string{});
                if (it != openaiItemDeltas_.end()) openaiItemDeltas_.erase(it);
                if (openaiItemDeltas_.size() > 32) openaiItemDeltas_.clear();
                lastEmittedInterim_.clear();
                finalStr = sanitizeCaptionTranscript(std::move(raw));
            }
            if (!finalStr.empty() && cbs_.onFinalTranscript) {
                cbs_.onFinalTranscript(finalStr);
            }
        }
    }
}

bool RealtimeCaptionSession::connectAndSetup(platform::WebSocketClient& ws,
                                             int setupTier,
                                             const std::string& resumptionHandle,
                                             std::string& outModelName,
                                             bool& outIsDedicatedTranscribe,
                                             bool& outUseManualCommit,
                                             std::string& outError,
                                             bool& outPermanentModelReject) {
    outError.clear();
    outPermanentModelReject = false;
    outIsDedicatedTranscribe = true;
    outUseManualCommit = false;

    platform::WebSocketConnectOptions wsOpts;
    wsOpts.connectTimeoutMs = 7000;

    std::string curPromptHint;
    {
        std::lock_guard<std::mutex> mlk(metaMu_);
        curPromptHint = promptHint_;
    }

    std::string setupJson;
    if (cfg_.kind == RealtimeStreamKind::GeminiLiveTranscribe) {
        wsOpts.url = buildGeminiLiveWsUrl(cfg_.endpoint, cfg_.apiKey);
        const bool customOverride = !trimAscii(cfg_.modelOverride).empty();
        bool minimalSetup = false;
        if (setupTier == 0) {
            outModelName = customOverride ? trimAscii(cfg_.modelOverride) : "gemini-transcribe-live-1";
            outIsDedicatedTranscribe = (toLowerAscii(outModelName).find("transcribe") != std::string::npos);
            minimalSetup = false;
        } else if (setupTier == 1) {
            outModelName = customOverride ? trimAscii(cfg_.modelOverride) : "gemini-transcribe-live-1";
            outIsDedicatedTranscribe = (toLowerAscii(outModelName).find("transcribe") != std::string::npos);
            minimalSetup = true;
        } else if (setupTier == 2) {
            outModelName = "gemini-3.5-transcribe-live";
            outIsDedicatedTranscribe = true;
            minimalSetup = true;
        } else {
            outModelName = "gemini-2.5-flash-native-audio-preview-12-2025";
            outIsDedicatedTranscribe = false;
            minimalSetup = true;
        }
        setupJson = buildGeminiLiveSetupJson(outModelName, outIsDedicatedTranscribe, minimalSetup,
                                             resumptionHandle, curPromptHint);
    } else {
        wsOpts.url = buildOpenAiRealtimeWsUrl(cfg_.endpoint);
        if (!trimAscii(cfg_.apiKey).empty()) {
            wsOpts.headers.push_back("Authorization: Bearer " + trimAscii(cfg_.apiKey));
        }
        const bool customOverride = !trimAscii(cfg_.modelOverride).empty();
        if (setupTier == 0) {
            outModelName = customOverride ? trimAscii(cfg_.modelOverride) : "gpt-live-transcribe";
            outUseManualCommit = (toLowerAscii(outModelName).find("live-transcribe") != std::string::npos);
        } else {
            outModelName = "gpt-4o-mini-transcribe";
            outUseManualCommit = false;
        }
        setupJson = buildOpenAiRealtimeSetupJson(outModelName, /*useServerVad=*/!outUseManualCommit, curPromptHint);
    }

    {
        std::lock_guard<std::mutex> wlk(wsEventMu_);
        setupComplete_ = false;
        peerClosed_ = false;
        peerCloseCode_ = 0;
        peerCloseReason_.clear();
        peerError_.clear();
        goAwayReceived_ = false;
    }

    const bool dedicatedFlag = outIsDedicatedTranscribe;
    platform::WebSocketCallbacks wsCbs;
    wsCbs.onTextMessage = [this, dedicatedFlag](const std::string& txt) {
        handleIncomingJson(txt, dedicatedFlag);
    };
    wsCbs.onBinaryMessage = [this, dedicatedFlag](const uint8_t* data, size_t len) {
        if (!data || len == 0) return;
        std::string utf8(reinterpret_cast<const char*>(data), len);
        handleIncomingJson(utf8, dedicatedFlag);
    };
    wsCbs.onClosed = [this](uint16_t code, const std::string& reason) {
        {
            std::lock_guard<std::mutex> wlk(wsEventMu_);
            peerClosed_ = true;
            peerCloseCode_ = code;
            peerCloseReason_ = reason;
        }
        wsEventCv_.notify_all();
        queueCv_.notify_all();
    };
    wsCbs.onError = [this](const std::string& err) {
        {
            std::lock_guard<std::mutex> wlk(wsEventMu_);
            peerClosed_ = true;
            if (peerError_.empty()) peerError_ = err;
        }
        wsEventCv_.notify_all();
        queueCv_.notify_all();
    };

    if (!ws.connect(wsOpts, std::move(wsCbs), &stopRequested_, outError)) {
        // HTTP 400/404/405/501 upgrade rejection means endpoint doesn't support WS -> reject tier/fallback fast
        if (outError.find("HTTP 400") != std::string::npos ||
            outError.find("HTTP 404") != std::string::npos ||
            outError.find("HTTP 405") != std::string::npos ||
            outError.find("HTTP 501") != std::string::npos) {
            outPermanentModelReject = true;
        }
        return false;
    }

    if (!ws.sendText(setupJson, outError)) {
        ws.close();
        return false;
    }

    // Wait up to 5.5s for setupComplete / session.updated (or early server close/error)
    const uint64_t deadline = platform::monotonicMs() + 5500ULL;
    {
        std::unique_lock<std::mutex> wlk(wsEventMu_);
        while (!setupComplete_ && !peerClosed_ &&
               !stopRequested_.load(std::memory_order_acquire) &&
               !paused_.load(std::memory_order_acquire)) {
            const uint64_t now = platform::monotonicMs();
            if (now >= deadline) {
                outError = "Timed out waiting for live session handshake";
                break;
            }
            wsEventCv_.wait_for(wlk, std::chrono::milliseconds(std::min<uint64_t>(40, deadline - now)));
        }
        if (setupComplete_) {
            return true;
        }
        if (peerClosed_) {
            if (peerCloseCode_ == 1007 || peerCloseCode_ == 1008 || !peerError_.empty()) {
                outPermanentModelReject = true;
            }
            if (!peerError_.empty()) {
                outError = peerError_;
            } else {
                outError = "Server closed live setup (" + std::to_string(peerCloseCode_) +
                           (peerCloseReason_.empty() ? ")" : (": " + peerCloseReason_ + ")"));
            }
        }
    }

    ws.close();
    return false;
}

void RealtimeCaptionSession::runLoop() {
    const int maxTiers = (cfg_.kind == RealtimeStreamKind::GeminiLiveTranscribe) ? 4 : 2;
    int preferredTier = 0;
    bool everEstablished = false;
    int consecutiveTransportFailures = 0;
    int rapidDisconnectStreak = 0;
    Upsampler16kTo24k up24k;
    std::vector<int16_t> pcm24kBuf;

    while (!stopRequested_.load(std::memory_order_acquire)) {
        // Wait for wake signal or queued audio if paused or in idle standby after prolonged silence
        {
            std::unique_lock<std::mutex> qlk(queueMu_);
            queueCv_.wait_for(qlk, std::chrono::milliseconds(200), [&]() {
                if (stopRequested_.load(std::memory_order_acquire)) return true;
                if (paused_.load(std::memory_order_acquire)) return false;
                return wakeRequested_ || !sendQueue_.empty();
            });
            if (stopRequested_.load(std::memory_order_acquire)) break;
            if (paused_.load(std::memory_order_acquire)) continue;
            if (!wakeRequested_ && sendQueue_.empty()) continue;
            wakeRequested_ = false;
        }

        platform::WebSocketClient ws;
        std::string modelName;
        bool isDedicatedTranscribe = true;
        bool useManualCommit = false;
        std::string connectErr;
        bool connectedOk = false;
        bool fatalAuthErr = false;

        std::string savedHandle;
        {
            std::lock_guard<std::mutex> wlk(wsEventMu_);
            savedHandle = resumptionHandle_;
        }

        bool allTiersPermRejected = true;
        for (int tier = preferredTier; tier < maxTiers &&
             !stopRequested_.load(std::memory_order_acquire) &&
             !paused_.load(std::memory_order_acquire); ++tier) {
            bool permReject = false;
            std::string useHandle = (tier == preferredTier) ? savedHandle : std::string{};
            if (!useHandle.empty()) {
                if (connectAndSetup(ws, tier, useHandle, modelName, isDedicatedTranscribe, useManualCommit,
                                    connectErr, permReject)) {
                    preferredTier = tier;
                    connectedOk = true;
                    everEstablished = true;
                    consecutiveTransportFailures = 0;
                    allTiersPermRejected = false;
                    break;
                }
                if (stopRequested_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) break;
                if (isAuthOrBillingFatalError(connectErr)) {
                    fatalAuthErr = true;
                    allTiersPermRejected = false;
                    break;
                }
                // Expired/invalid sessionResumption handle must NOT permanently downgrade `preferredTier`!
                // Clear the stale handle and retry the exact same tier cleanly once.
                logInfo("RealtimeCaption: resumption handle rejected on tier " + std::to_string(tier) +
                        " (" + connectErr + "); retrying fresh setup on same tier");
                {
                    std::lock_guard<std::mutex> wlk(wsEventMu_);
                    resumptionHandle_.clear();
                }
                savedHandle.clear();
                useHandle.clear();
                permReject = false;
            }
            if (connectAndSetup(ws, tier, {}, modelName, isDedicatedTranscribe, useManualCommit,
                                connectErr, permReject)) {
                preferredTier = tier;
                connectedOk = true;
                everEstablished = true;
                consecutiveTransportFailures = 0;
                allTiersPermRejected = false;
                break;
            }
            if (stopRequested_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) break;
            logWarn("RealtimeCaption: setup tier " + std::to_string(tier) + " (" + modelName + ") failed: " + connectErr);

            if (isAuthOrBillingFatalError(connectErr)) {
                fatalAuthErr = true;
                allTiersPermRejected = false;
                break;
            }
            if (permReject) {
                std::lock_guard<std::mutex> wlk(wsEventMu_);
                resumptionHandle_.clear();
                continue;
            }
            // Non-model transport error (DNS/timeout/reset): don't burn through model tiers blindly
            allTiersPermRejected = false;
            break;
        }

        if (stopRequested_.load(std::memory_order_acquire)) {
            ws.close();
            break;
        }
        if (paused_.load(std::memory_order_acquire)) {
            ws.close();
            continue;
        }

        if (!connectedOk) {
            ws.close();
            if (fatalAuthErr) {
                if (cbs_.onStatus) cbs_.onStatus(connectErr, true);
                break;
            }
            ++consecutiveTransportFailures;
            if (!everEstablished && (allTiersPermRejected || consecutiveTransportFailures >= 2)) {
                logWarn("RealtimeCaption: falling back to pipelined REST (" + connectErr + ")");
                if (cbs_.onFatalFallbackToRest) cbs_.onFatalFallbackToRest(connectErr);
                break;
            }
            if (cbs_.onStatus) cbs_.onStatus(connectErr, true);
            const uint64_t waitEnd = platform::monotonicMs() + static_cast<uint64_t>(std::min(4000, 600 * consecutiveTransportFailures));
            while (!stopRequested_.load(std::memory_order_acquire) &&
                   !paused_.load(std::memory_order_acquire) &&
                   platform::monotonicMs() < waitEnd) {
                platform::sleepMs(25);
            }
            continue;
        }

        {
            std::lock_guard<std::mutex> mlk(metaMu_);
            activeModelName_ = modelName;
        }
        useManualCommit_.store(useManualCommit, std::memory_order_release);
        connected_.store(true, std::memory_order_release);
        up24k.reset();
        const uint64_t sessionStartMs = platform::monotonicMs();
        uint64_t lastActivityMs = sessionStartMs;
        bool plannedRolloverOrSleep = false;
        logInfo("RealtimeCaption: connected [" + modelName + "]");

        // Active full-duplex streaming pump: drains 100ms audio chunks immediately onto WebSocket!
        while (!stopRequested_.load(std::memory_order_acquire) && !paused_.load(std::memory_order_acquire)) {
            bool needReconnect = false;
            bool needIdleSleep = false;
            {
                std::lock_guard<std::mutex> wlk(wsEventMu_);
                if (peerClosed_) {
                    needReconnect = true;
                } else if (goAwayReceived_ && !hearingSpeech_.load(std::memory_order_acquire)) {
                    needReconnect = true;
                    plannedRolloverOrSleep = true;
                }
            }

            const uint64_t now = platform::monotonicMs();
            // Proactive 8.5-minute rollover before Gemini's 10-minute connection cap (at a brief silence gap)
            if (!needReconnect &&
                cfg_.kind == RealtimeStreamKind::GeminiLiveTranscribe &&
                now - sessionStartMs >= 510000ULL &&
                (!hearingSpeech_.load(std::memory_order_acquire) || now - sessionStartMs >= 555000ULL)) {
                logInfo("RealtimeCaption: proactive 8.5m session rollover");
                needReconnect = true;
                plannedRolloverOrSleep = true;
            }

            // Sleep idle socket cleanly after 55 seconds of pure silence (avoids server 120s idle timeout & saves cost)
            if (!needReconnect && !hearingSpeech_.load(std::memory_order_acquire) &&
                now - lastActivityMs >= 55000ULL) {
                std::lock_guard<std::mutex> qlk(queueMu_);
                if (sendQueue_.empty()) {
                    needIdleSleep = true;
                    plannedRolloverOrSleep = true;
                }
            }

            if (!isDedicatedTranscribe) {
                flushFallbackAccumIfNeeded(/*force=*/false);
            }

            if (needReconnect || needIdleSleep) break;

            OutboundItem item;
            bool hasItem = false;
            {
                std::unique_lock<std::mutex> qlk(queueMu_);
                if (sendQueue_.empty()) {
                    queueCv_.wait_for(qlk, std::chrono::milliseconds(40), [&]() {
                        if (stopRequested_.load(std::memory_order_acquire) ||
                            paused_.load(std::memory_order_acquire) ||
                            !sendQueue_.empty()) return true;
                        std::lock_guard<std::mutex> wlk(wsEventMu_);
                        return peerClosed_ || goAwayReceived_;
                    });
                }
                if (!sendQueue_.empty()) {
                    item = std::move(sendQueue_.front());
                    sendQueue_.pop_front();
                    hasItem = true;
                }
            }
            if (!hasItem) continue;

            std::string frameJson;
            if (item.kind == OutboundItem::Kind::AudioPcm16k) {
                if (item.pcm.empty()) continue;
                if (cfg_.kind == RealtimeStreamKind::GeminiLiveTranscribe) {
                    frameJson = buildGeminiLiveAudioChunkJson(item.pcm.data(), item.pcm.size());
                } else {
                    up24k.process(item.pcm.data(), item.pcm.size(), pcm24kBuf);
                    if (pcm24kBuf.empty()) continue;
                    frameJson = buildOpenAiRealtimeAudioAppendJson(pcm24kBuf.data(), pcm24kBuf.size());
                }
            } else if (item.kind == OutboundItem::Kind::UpdatePrompt) {
                if (cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe) {
                    frameJson = buildOpenAiRealtimeSetupJson(modelName, /*useServerVad=*/!useManualCommit, item.promptHint);
                } else {
                    continue;
                }
            } else {
                if (cfg_.kind == RealtimeStreamKind::GeminiLiveTranscribe) {
                    frameJson = buildGeminiLiveAudioStreamEndJson();
                } else {
                    up24k.flushTail(pcm24kBuf);
                    if (!pcm24kBuf.empty()) {
                        std::string tailErr;
                        const std::string tailJson = buildOpenAiRealtimeAudioAppendJson(pcm24kBuf.data(), pcm24kBuf.size());
                        if (!ws.sendText(tailJson, tailErr)) {
                            logWarn("RealtimeCaption: send failed (" + tailErr + "); reconnecting");
                            break;
                        }
                    }
                    if (useManualCommit) {
                        frameJson = buildOpenAiRealtimeAudioCommitJson();
                    } else {
                        continue; // Server VAD manages commits automatically
                    }
                }
            }

            std::string sendErr;
            if (!ws.sendText(frameJson, sendErr)) {
                logWarn("RealtimeCaption: send failed (" + sendErr + "); reconnecting");
                break;
            }
            lastActivityMs = platform::monotonicMs();
        }

        const bool isPaused = paused_.load(std::memory_order_acquire);
        if (!isPaused) flushFallbackAccumIfNeeded(/*force=*/true);
        connected_.store(false, std::memory_order_release);
        ws.close();
        if (cbs_.onSessionBoundary && !stopRequested_.load(std::memory_order_acquire) && !isPaused) {
            cbs_.onSessionBoundary();
        }

        if (stopRequested_.load(std::memory_order_acquire)) break;
        if (paused_.load(std::memory_order_acquire)) continue;

        const uint64_t liveDurMs = platform::monotonicMs() - sessionStartMs;
        if (!plannedRolloverOrSleep && liveDurMs < 4000ULL) {
            ++rapidDisconnectStreak;
            const uint64_t backoffMs = static_cast<uint64_t>(
                std::min(3000, 300 * (1 << std::min(rapidDisconnectStreak - 1, 3))));
            const uint64_t waitEnd = platform::monotonicMs() + backoffMs;
            while (!stopRequested_.load(std::memory_order_acquire) &&
                   !paused_.load(std::memory_order_acquire) &&
                   platform::monotonicMs() < waitEnd) {
                platform::sleepMs(25);
            }
        } else {
            rapidDisconnectStreak = 0;
        }

        // If closed due to unexpected disconnect while audio is still active, wake immediately to reconnect!
        {
            std::lock_guard<std::mutex> qlk(queueMu_);
            std::lock_guard<std::mutex> wlk(wsEventMu_);
            if (!paused_.load(std::memory_order_acquire) &&
                (peerClosed_ || goAwayReceived_ || !sendQueue_.empty() || hearingSpeech_.load(std::memory_order_acquire))) {
                wakeRequested_ = true;
            }
        }
    }

    connected_.store(false, std::memory_order_release);
    running_.store(false, std::memory_order_release);
}

} // namespace hoverdict
