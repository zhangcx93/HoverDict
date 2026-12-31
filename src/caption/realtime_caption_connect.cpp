#include "caption/realtime_caption_session.h"
#include "common/cancel_signal.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <chrono>

namespace hoverdict {

bool RealtimeCaptionSession::connectAndSetup(platform::WebSocketClient& ws,
                                             const std::shared_ptr<WsConnState>& connState,
                                             int setupTier,
                                             const std::string& resumptionHandle,
                                             bool manualActivityDetection,
                                             std::string& outModelName,
                                             GeminiLiveWireMode& outWireMode,
                                             bool& outUseManualCommit,
                                             std::string& outError,
                                             bool& outPermanentModelReject) {
    outError.clear();
    outPermanentModelReject = false;
    outWireMode = GeminiLiveWireMode::DedicatedTranscribe;
    outUseManualCommit = false;
    if (!connState) { outError = "Internal connection state unavailable"; return false; }

    platform::WebSocketConnectOptions wsOpts;
    wsOpts.connectTimeoutMs = 7000;

    std::string curPromptHint, curGlossaryHint;
    std::vector<std::string> curLanguageCodes;
    {
        std::lock_guard<std::mutex> mlk(metaMu_);
        curPromptHint = promptHint_; curGlossaryHint = glossaryHint_; curLanguageCodes = languageCodes_;
    }

    std::string setupJson;
    if (cfg_.kind == RealtimeStreamKind::GeminiLiveTranslate) {
        wsOpts.url = buildGeminiLiveWsUrl(cfg_.endpoint, cfg_.apiKey);
        const bool customOverride = !trimAscii(cfg_.modelOverride).empty();
        if (setupTier == 0 || setupTier == 1) {
            outModelName = customOverride ? trimAscii(cfg_.modelOverride) : "gemini-4-live-translate";
            outWireMode = GeminiLiveWireMode::LiveTranslate;
            setupJson = buildGeminiLiveTranslateSetupJson(
                outModelName, cfg_.targetLanguageCode, /*minimalSetup=*/(setupTier == 1),
                resumptionHandle, curPromptHint, curGlossaryHint, curLanguageCodes);
        } else {
            outModelName = "gemini-transcribe-live-1";
            outWireMode = GeminiLiveWireMode::DedicatedTranscribe;
            setupJson = buildGeminiLiveSetupJson(
                outModelName, /*isDedicatedTranscribe=*/true, /*minimalSetup=*/(setupTier >= 3),
                {}, curPromptHint, curLanguageCodes, manualActivityDetection);
        }
    } else if (cfg_.kind == RealtimeStreamKind::GeminiLiveTranscribe) {
        wsOpts.url = buildGeminiLiveWsUrl(cfg_.endpoint, cfg_.apiKey);
        const bool customOverride = !trimAscii(cfg_.modelOverride).empty();
        outModelName = customOverride ? trimAscii(cfg_.modelOverride) : "gemini-transcribe-live-1";
        outWireMode = GeminiLiveWireMode::DedicatedTranscribe;
        setupJson = buildGeminiLiveSetupJson(
            outModelName, /*isDedicatedTranscribe=*/true, /*minimalSetup=*/(setupTier >= 1),
            {}, curPromptHint, curLanguageCodes, manualActivityDetection);
    } else if (cfg_.kind == RealtimeStreamKind::BailianLiveTranslate) {
        if (!trimAscii(cfg_.apiKey).empty()) {
            wsOpts.headers.push_back("Authorization: Bearer " + trimAscii(cfg_.apiKey));
        }
        const bool customOverride = !trimAscii(cfg_.modelOverride).empty();
        if (setupTier == 0 || setupTier == 1) {
            outModelName = customOverride ? trimAscii(cfg_.modelOverride) : "qwen3.8-livetranslate-flash-realtime";
            outWireMode = GeminiLiveWireMode::LiveTranslate;
            connState->bailianInferenceTask = false;
            wsOpts.url = buildBailianRealtimeWsUrl(cfg_.endpoint, outModelName);
            setupJson = buildBailianLiveTranslateSetupJson(
                outModelName, cfg_.targetLanguageCode, /*minimalSetup=*/(setupTier == 1), curGlossaryHint);
        } else {
            outModelName = "qwen-audio-3.1-asr-flash-streaming";
            outWireMode = GeminiLiveWireMode::DedicatedTranscribe;
            connState->bailianInferenceTask = true;
            connState->bailianTaskId = makeBailianInferenceTaskId();
            wsOpts.url = buildBailianRealtimeWsUrl(cfg_.endpoint, outModelName);
            setupJson = buildBailianInferenceRunTaskJson(
                outModelName, connState->bailianTaskId, /*minimalSetup=*/(setupTier >= 3),
                curPromptHint, curLanguageCodes);
        }
    } else if (cfg_.kind == RealtimeStreamKind::BailianRealtimeTranscribe) {
        if (!trimAscii(cfg_.apiKey).empty()) {
            wsOpts.headers.push_back("Authorization: Bearer " + trimAscii(cfg_.apiKey));
        }
        const bool customOverride = !trimAscii(cfg_.modelOverride).empty();
        outModelName = customOverride ? trimAscii(cfg_.modelOverride) : "qwen-audio-3.1-asr-flash-streaming";
        outWireMode = GeminiLiveWireMode::DedicatedTranscribe;
        const bool useInferenceTask = isBailianInferenceWsAsrModel(outModelName);
        connState->bailianInferenceTask = useInferenceTask;
        wsOpts.url = buildBailianRealtimeWsUrl(cfg_.endpoint, outModelName);
        if (useInferenceTask) {
            connState->bailianTaskId = makeBailianInferenceTaskId();
            setupJson = buildBailianInferenceRunTaskJson(
                outModelName, connState->bailianTaskId, /*minimalSetup=*/(setupTier >= 1),
                curPromptHint, curLanguageCodes);
        } else {
            outUseManualCommit = manualActivityDetection;
            setupJson = buildBailianAsrRealtimeSetupJson(
                outModelName, /*useServerVad=*/!outUseManualCommit, /*minimalSetup=*/(setupTier >= 1),
                curPromptHint, curLanguageCodes);
        }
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
        std::lock_guard<std::mutex> wlk(connState->mu);
        connState->setupComplete = connState->peerClosed = connState->goAwayReceived = connState->resumptionCleared = false;
        connState->peerCloseCode = 0;
        connState->peerCloseReason.clear();
        connState->peerError.clear();
        connState->bailianTrailingQuietSamples16k = 0;
        connState->bailianUnflushedAudibleSamples16k = 0;
        connState->wakeLoop.store(false, std::memory_order_release);
    }

    const GeminiLiveWireMode wireModeFlag = outWireMode;
    platform::WebSocketCallbacks wsCbs;
    wsCbs.onTextMessage = [this, connState, wireModeFlag](const std::string& txt) {
        handleIncomingJson(connState, txt, wireModeFlag);
    };
    wsCbs.onBinaryMessage = [this, connState, wireModeFlag](const uint8_t* data, size_t len) {
        if (data && len > 0) handleIncomingJson(connState, std::string(reinterpret_cast<const char*>(data), len), wireModeFlag);
    };
    auto notifyPeerClosed = [this, connState](uint16_t code, const std::string& reason, const std::string& err) {
        {
            std::lock_guard<std::mutex> wlk(connState->mu);
            connState->peerClosed = true;
            if (err.empty()) { connState->peerCloseCode = code; connState->peerCloseReason = reason; }
            else if (connState->peerError.empty()) connState->peerError = err;
            connState->wakeLoop.store(true, std::memory_order_release);
        }
        connState->cv.notify_all();
        notifyLoopWake();
    };
    wsCbs.onClosed = [notifyPeerClosed](uint16_t code, const std::string& reason) { notifyPeerClosed(code, reason, {}); };
    wsCbs.onError = [notifyPeerClosed](const std::string& err) { notifyPeerClosed(0, {}, err); };

    if (!ws.connect(wsOpts, std::move(wsCbs), &connectCancel_, outError)) {
        for (const char* code : { "HTTP 400", "HTTP 403", "HTTP 404", "HTTP 405", "HTTP 501" }) {
            if (outError.find(code) != std::string::npos) { outPermanentModelReject = true; break; }
        }
        return false;
    }
    if (!ws.sendText(setupJson, outError)) { ws.close(); return false; }
    if (cbs_.onWireTrace) cbs_.onWireTrace("TX_SETUP", setupJson);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5500);
    {
        std::unique_lock<std::mutex> wlk(connState->mu);
        connState->cv.wait_until(wlk, deadline, [&]() {
            return connState->setupComplete || connState->peerClosed ||
                   connState->wakeLoop.load(std::memory_order_acquire) ||
                   stopRequested_.load(std::memory_order_acquire) ||
                   paused_.load(std::memory_order_acquire);
        });
        if (connState->setupComplete) return true;
        if (!connState->peerClosed &&
            !stopRequested_.load(std::memory_order_acquire) &&
            !paused_.load(std::memory_order_acquire)) {
            outError = "Timed out waiting for live session handshake";
        }
        if (connState->peerClosed) {
            if (connState->peerCloseCode == 1007 || connState->peerCloseCode == 1008 || !connState->peerError.empty()) {
                outPermanentModelReject = true;
            }
            outError = !connState->peerError.empty()
                ? connState->peerError
                : ("Server closed live setup (" + std::to_string(connState->peerCloseCode) +
                   (connState->peerCloseReason.empty() ? ")" : (": " + connState->peerCloseReason + ")")));
        }
    }
    ws.close();
    return false;
}

void RealtimeCaptionSession::setPaused(bool paused) {
    const bool prev = paused_.exchange(paused, std::memory_order_acq_rel);
    if (prev == paused) return;
    if (paused) {
        signalCancel(connectCancel_);
        manualVadActive_.store(false, std::memory_order_release);
        hearingSpeech_.store(false, std::memory_order_release);
        silentAudioChunks_.store(99u, std::memory_order_release);
        {
            std::lock_guard<std::mutex> alk(audioMu_);
            chunkAccum_.clear();
            preRoll_.clear();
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
        if (!ac) {
            discardOpenTurn();
            if (cbs_.onSessionBoundary && !stopRequested_.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> elk(emitMu_);
                cbs_.onSessionBoundary();
            }
        }
        notifyLoopWake();
    } else {
        {
            std::lock_guard<std::mutex> qlk(queueMu_);
            wakeRequested_ = true;
            innerWake_ = true;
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
    }
    openTurnLastTextChangeMs_.store(0, std::memory_order_release);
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

bool RealtimeCaptionSession::evaluateContextRefreshNeed(
    bool isLiveTrans,
    bool nearFreshRollover,
    uint64_t sessionStartMs,
    uint64_t vocabRefreshMinAgeMs,
    uint64_t nowMs,
    uint64_t& ioActivePromptSeq,
    std::string& ioActivePromptHint,
    std::string& ioActiveGlossaryHint,
    const std::vector<std::string>& activeLanguageCodes,
    uint64_t& outLatestPromptSeq,
    std::string& outLatestHintSnap,
    std::vector<std::string>& outLatestLangsSnap) {
    outLatestHintSnap.clear();
    outLatestLangsSnap.clear();
    outLatestPromptSeq = promptHintSeq_.load(std::memory_order_acquire);
    if (outLatestPromptSeq == ioActivePromptSeq) return false;

    std::string latestGlossary;
    {
        std::lock_guard<std::mutex> mlk(metaMu_);
        outLatestHintSnap = promptHint_;
        latestGlossary = glossaryHint_;
        outLatestLangsSnap = languageCodes_;
    }
    const bool hintDiff = !outLatestHintSnap.empty() && outLatestHintSnap != ioActivePromptHint;
    const bool glossDiff = isLiveTrans && !latestGlossary.empty() && latestGlossary != ioActiveGlossaryHint;
    const bool langDiff = (outLatestLangsSnap != activeLanguageCodes);
    if (!hintDiff && !glossDiff && !langDiff) {
        if (outLatestHintSnap.empty()) ioActivePromptHint.clear();
        if (isLiveTrans && latestGlossary.empty()) ioActiveGlossaryHint.clear();
        ioActivePromptSeq = outLatestPromptSeq;
        return false;
    }
    const bool firstDiscovery = (hintDiff && ioActivePromptHint.empty()) ||
                                (glossDiff && ioActiveGlossaryHint.empty()) ||
                                (langDiff && activeLanguageCodes.empty() && !outLatestLangsSnap.empty());
    const bool majorCtxShift = langDiff ||
                               (hintDiff && isSignificantRealtimeVocabUpdate(ioActivePromptHint, outLatestHintSnap)) ||
                               (glossDiff && isSignificantRealtimeVocabUpdate(ioActiveGlossaryHint, latestGlossary));
    if ((!firstDiscovery && !majorCtxShift) || nearFreshRollover) {
        ioActivePromptSeq = outLatestPromptSeq;
        return false;
    }
    return nowMs >= sessionStartMs + vocabRefreshMinAgeMs;
}

void RealtimeCaptionSession::drainBailianInferenceBeforeClose(
    platform::WebSocketClient& ws,
    const std::shared_ptr<WsConnState>& connState,
    GeminiLiveWireMode wireMode,
    uint64_t maxWaitMs) {
    if (!connState || !connState->bailianInferenceTask) return;
    std::string taskId;
    bool needWait = false;
    {
        std::lock_guard<std::mutex> wlk(connState->mu);
        if (connState->peerClosed || connState->bailianTaskId.empty()) return;
        taskId = std::move(connState->bailianTaskId);
        connState->bailianTaskId.clear();
        needWait = (maxWaitMs > 0) && (connState->bailianUnflushedAudibleSamples16k > 0);
    }
    if (maxWaitMs > 0 && !needWait) needWait = hasActiveUnfinalizedTurn(wireMode);
    const uint64_t preFinal = serverFinalSeq_.load(std::memory_order_acquire);
    std::string finErr;
    if (!ws.sendText(buildBailianInferenceFinishTaskJson(taskId), finErr)) return;
    if (!needWait) return;
    const uint64_t deadline = platform::monotonicMs() + maxWaitMs;
    while (!stopRequested_.load(std::memory_order_acquire) &&
           !paused_.load(std::memory_order_acquire) &&
           serverFinalSeq_.load(std::memory_order_acquire) == preFinal &&
           platform::monotonicMs() < deadline) {
        {
            std::lock_guard<std::mutex> wlk(connState->mu);
            if (connState->peerClosed) break;
        }
        platform::sleepMs(15);
    }
}

} // namespace hoverdict
