#include "caption/realtime_caption_session.h"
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
                resumptionHandle, curPromptHint, curGlossaryHint);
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
        queueCv_.notify_all();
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

    const uint64_t deadline = platform::monotonicMs() + 5500ULL;
    {
        std::unique_lock<std::mutex> wlk(connState->mu);
        while (!connState->setupComplete && !connState->peerClosed &&
               !stopRequested_.load(std::memory_order_acquire) &&
               !paused_.load(std::memory_order_acquire)) {
            const uint64_t now = platform::monotonicMs();
            if (now >= deadline) { outError = "Timed out waiting for live session handshake"; break; }
            connState->cv.wait_for(wlk, std::chrono::milliseconds(std::min<uint64_t>(40, deadline - now)));
        }
        if (connState->setupComplete) return true;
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

void RealtimeCaptionSession::runLoop() {
    // Clean minimal tier table:
    // - GeminiLiveTranscribe: Tier 0 (full: default VERBATIM + customVocabulary) -> Tier 1 (minimal: languageCodes: [])
    // - GeminiLiveTranslate:  Tier 0 (full) -> Tier 1 (minimal) -> Tier 2 (transcribe full) -> Tier 3 (transcribe minimal)
    // - OpenAiRealtime:       Tier 0 (gpt-live-transcribe) -> Tier 1 (gpt-4o-mini-transcribe)
    const int maxTiers = (cfg_.kind == RealtimeStreamKind::GeminiLiveTranslate) ? 4 : 2;
    // Empirically, `gemini-transcribe-live-1` interim decoding collapses above ~4,000 cumulative session
    // tokens (~140s audio+text) even in clean Auto-VAD; pre-warm at 2,300 (~85s) & hard-cut at 3,100 (~115s).
    const uint64_t softFreshRolloverTokens = (cfg_.freshRolloverSoftTokens > 0) ? cfg_.freshRolloverSoftTokens : 2300ULL;
    const uint64_t hardFreshRolloverTokens = std::max(softFreshRolloverTokens + 4ULL,
        (cfg_.freshRolloverHardTokens > 0) ? cfg_.freshRolloverHardTokens : 3100ULL);
    const bool customStallCfg = (cfg_.stallWatchdogMs > 0);
    const uint64_t stallWatchdogMs = customStallCfg ? cfg_.stallWatchdogMs : 10500ULL;
    const uint64_t stallPokeMs = std::max<uint64_t>(200ULL, (stallWatchdogMs * 2ULL) / 3ULL);
    const uint64_t vocabRefreshMinAgeMs = (cfg_.vocabRefreshMinAgeMs > 0) ? cfg_.vocabRefreshMinAgeMs : 45000ULL;
    const uint32_t ctxSwapMinSilentChunks = (cfg_.vocabRefreshMinAgeMs > 0 && cfg_.vocabRefreshMinAgeMs < 5000ULL) ? 4u : 8u;
    const uint64_t vocabInitialDelayMs = std::min<uint64_t>(vocabRefreshMinAgeMs, 400ULL);

    int preferredTier = 0, consecutiveTransportFailures = 0, rapidDisconnectStreak = 0;
    bool useManualActivity = false, everEstablished = false, everGotAutoVadTranscript = false;
    uint64_t manualFailoverCooldownUntilMs = 0;
    Upsampler16kTo24k up24k;
    std::vector<int16_t> pcm24kBuf;

    struct StandbyWarm {
        std::unique_ptr<platform::WebSocketClient> ws;
        std::shared_ptr<WsConnState> connState;
        std::string modelName, appliedPromptHint, appliedGlossaryHint;
        std::vector<std::string> appliedLanguageCodes;
        uint64_t appliedPromptSeq = 0, readyAtMs = 0;
        int appliedTier = 0;
        GeminiLiveWireMode wireMode = GeminiLiveWireMode::DedicatedTranscribe;
        bool appliedManualActivity = false, useManualCommit = false, started = false, ok = false;
        std::atomic<bool> finished{ false }, wakeOnce{ false };
        std::thread thr;

        ~StandbyWarm() { if (thr.joinable()) thr.join(); if (ws) ws->close(); }
        void clearMeta() {
            appliedPromptHint.clear(); appliedGlossaryHint.clear(); appliedLanguageCodes.clear();
            appliedPromptSeq = readyAtMs = 0; appliedTier = 0;
            appliedManualActivity = started = ok = false;
            finished.store(false, std::memory_order_release);
            wakeOnce.store(false, std::memory_order_release);
        }
        void reset(std::mutex& connMu, std::shared_ptr<WsConnState>& sharedStandby) {
            if (thr.joinable()) thr.join();
            { std::lock_guard<std::mutex> lk(connMu); if (sharedStandby == connState) sharedStandby.reset(); }
            if (ws) { ws->close(); ws.reset(); }
            connState.reset();
            clearMeta();
        }
    };

    auto stripLeadingFlushEnd = [&]() {
        std::lock_guard<std::mutex> qlk(queueMu_);
        while (!sendQueue_.empty() && sendQueue_.front().kind == OutboundItem::Kind::FlushEnd) sendQueue_.pop_front();
    };

    auto stripStalePostTurnSilenceOnPromotion = [&](bool targetManualVad) {
        bool hasQueuedAudible = false;
        {
            std::lock_guard<std::mutex> qlk(queueMu_);
            while (!sendQueue_.empty() && (sendQueue_.front().kind == OutboundItem::Kind::FlushEnd ||
                   (sendQueue_.front().kind == OutboundItem::Kind::AudioPcm16k && !sendQueue_.front().isAudible))) {
                sendQueue_.pop_front();
            }
            for (const auto& it : sendQueue_) {
                if (it.kind == OutboundItem::Kind::AudioPcm16k && it.isAudible) { hasQueuedAudible = true; break; }
            }
            // Give neural auto-VAD a clean 100ms 0->speech onset edge when promoting mid-utterance.
            if (!targetManualVad && isGeminiRealtimeKind(cfg_.kind) && !sendQueue_.empty() &&
                sendQueue_.front().kind == OutboundItem::Kind::AudioPcm16k && sendQueue_.front().isAudible) {
                sendQueue_.push_front(OutboundItem{
                    OutboundItem::Kind::AudioPcm16k, std::vector<int16_t>(kChunkSamples100Ms, 0), {}, false, false });
            }
        }
        {
            std::lock_guard<std::mutex> alk(audioMu_);
            if (targetManualVad) { activeChunksSinceCommit_ = bgmDipChunks_ = 0; recentTurnTail_.clear(); }
            if (!hasQueuedAudible && streamAwake_ && silentChunksSinceVoice_ >= 3u) {
                streamAwake_ = false;
                silentChunksSinceVoice_ = activeChunksSinceCommit_ = bgmDipChunks_ = 0;
            }
        }
    };

    while (!stopRequested_.load(std::memory_order_acquire)) {
        {
            std::unique_lock<std::mutex> qlk(queueMu_);
            queueCv_.wait_for(qlk, std::chrono::milliseconds(200), [&]() {
                if (stopRequested_.load(std::memory_order_acquire)) return true;
                if (paused_.load(std::memory_order_acquire)) return false;
                return wakeRequested_ || !sendQueue_.empty();
            });
            if (stopRequested_.load(std::memory_order_acquire)) break;
            if (paused_.load(std::memory_order_acquire)) { useManualActivity = false; continue; }
            if (!wakeRequested_ && sendQueue_.empty()) continue;
            wakeRequested_ = false;
        }

        auto activeWs = std::make_unique<platform::WebSocketClient>();
        auto activeState = std::make_shared<WsConnState>();
        activeState->routingActive.store(true, std::memory_order_release);
        { std::lock_guard<std::mutex> clk(connMu_); activeConn_ = activeState; }

        std::string modelName, connectErr;
        GeminiLiveWireMode wireMode = GeminiLiveWireMode::DedicatedTranscribe;
        bool useManualCommit = false, connectedOk = false, fatalAuthErr = false;

        std::string savedHandle;
        { std::lock_guard<std::mutex> clk(connMu_); savedHandle = savedResumptionHandle_; }
        uint64_t activePromptSeq = promptHintSeq_.load(std::memory_order_acquire);
        std::string activePromptHint, activeGlossaryHint;
        std::vector<std::string> activeLanguageCodes;
        {
            std::lock_guard<std::mutex> mlk(metaMu_);
            activePromptHint = promptHint_; activeGlossaryHint = glossaryHint_; activeLanguageCodes = languageCodes_;
        }

        bool allTiersPermRejected = true;
        for (int tier = preferredTier; tier < maxTiers &&
             !stopRequested_.load(std::memory_order_acquire) &&
             !paused_.load(std::memory_order_acquire); ++tier) {
            bool permReject = false;
            const bool canUseHandle = (cfg_.kind == RealtimeStreamKind::GeminiLiveTranslate && tier <= 1 && tier == preferredTier);
            if (canUseHandle && !savedHandle.empty()) {
                if (connectAndSetup(*activeWs, activeState, tier, savedHandle, useManualActivity, modelName,
                                    wireMode, useManualCommit, connectErr, permReject)) {
                    preferredTier = tier; connectedOk = true; everEstablished = true;
                    consecutiveTransportFailures = 0; allTiersPermRejected = false;
                    break;
                }
                if (stopRequested_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) break;
                if (isRealtimeAuthOrBillingFatalError(connectErr)) { fatalAuthErr = true; allTiersPermRejected = false; break; }
                logInfo("RealtimeCaption: resumption handle rejected on tier " + std::to_string(tier) +
                        " (" + connectErr + "); retrying fresh setup");
                { std::lock_guard<std::mutex> clk(connMu_); savedResumptionHandle_.clear(); }
                savedHandle.clear();
                permReject = false;
            }
            if (connectAndSetup(*activeWs, activeState, tier, {}, useManualActivity, modelName,
                                wireMode, useManualCommit, connectErr, permReject)) {
                preferredTier = tier; connectedOk = true; everEstablished = true;
                consecutiveTransportFailures = 0; allTiersPermRejected = false;
                break;
            }
            if (stopRequested_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) break;
            logWarn("RealtimeCaption: setup tier " + std::to_string(tier) + " (" + modelName + ") failed: " + connectErr);
            if (isRealtimeAuthOrBillingFatalError(connectErr)) { fatalAuthErr = true; allTiersPermRejected = false; break; }
            if (permReject) {
                std::lock_guard<std::mutex> clk(connMu_);
                savedResumptionHandle_.clear();
                continue;
            }
            allTiersPermRejected = false;
            break;
        }

        if (stopRequested_.load(std::memory_order_acquire)) { activeWs->close(); break; }
        if (paused_.load(std::memory_order_acquire)) { activeWs->close(); continue; }

        if (!connectedOk) {
            activeWs->close();
            if (fatalAuthErr) { if (cbs_.onStatus) cbs_.onStatus(connectErr, true); break; }
            ++consecutiveTransportFailures;
            if (!everEstablished && (allTiersPermRejected || consecutiveTransportFailures >= 2)) {
                logWarn("RealtimeCaption: falling back to pipelined REST (" + connectErr + ")");
                if (cbs_.onFatalFallbackToRest) cbs_.onFatalFallbackToRest(connectErr);
                break;
            }
            if (cbs_.onStatus) cbs_.onStatus(connectErr, true);
            const uint64_t backoffMs = static_cast<uint64_t>(std::min(4000, 600 * consecutiveTransportFailures));
            std::unique_lock<std::mutex> qlk(queueMu_);
            queueCv_.wait_for(qlk, std::chrono::milliseconds(backoffMs), [&]() {
                return stopRequested_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire);
            });
            continue;
        }

        { std::lock_guard<std::mutex> mlk(metaMu_); activeModelName_ = modelName; }
        useManualCommit_.store(useManualCommit, std::memory_order_release);
        connected_.store(true, std::memory_order_release);
        resetPerConnectionParserState();
        stripLeadingFlushEnd();
        up24k.reset();

        uint64_t sessionStartMs = platform::monotonicMs();
        uint64_t lastActivityMs = sessionStartMs;
        uint64_t totalAudioSentMs = 0;
        uint64_t setupVocabTokens = (wireMode == GeminiLiveWireMode::DedicatedTranscribe && preferredTier == 0)
            ? estimateCaptionUtf8Tokens(activePromptHint) : 0ULL;
        // Accurate cumulative token estimate: max(summed per-turn server `usageTotalTokens`, streamed audio + vocab + open interim).
        auto computeSessionTokens = [&]() -> uint64_t {
            const uint64_t serverCum = sessionCumTokens_.load(std::memory_order_acquire);
            const uint64_t audioEst = setupVocabTokens + (totalAudioSentMs / kGeminiLiveAudioMsPerToken) +
                                      openInterimEstTokens_.load(std::memory_order_acquire);
            return std::max(serverCum, audioEst);
        };
        uint64_t activeAudioSinceServerRxMs = 0, quietPostVadAudioMs = 0, audibleSinceTranscriptMs = 0, manualTurnAudioMs = 0;
        uint32_t autoVadQuietGapChunks = 0;
        uint64_t manualCloseSentMs = 0, manualCloseAckMs = 0, manualCloseVadSeq = 0, manualCloseFinalSeq = 0;
        uint64_t seenServerRxMs = lastServerRxMs_.load(std::memory_order_acquire);
        uint64_t seenTranscriptSeq = serverTranscriptRxSeq_.load(std::memory_order_acquire);
        uint64_t lastAudibleFinalSeq = serverFinalSeq_.load(std::memory_order_acquire);
        bool activeManualActivity = useManualActivity && (wireMode == GeminiLiveWireMode::DedicatedTranscribe);
        manualVadActive_.store(activeManualActivity, std::memory_order_release);
        bool needAutoVadSilencePrimer = !activeManualActivity && isGeminiRealtimeKind(cfg_.kind) &&
                                        (wireMode == GeminiLiveWireMode::DedicatedTranscribe);
        std::deque<OutboundItem> uncommittedReplayBuf;
        static constexpr size_t kMaxAutoVadReplayChunks = 56; // 5.6s rescues opening narration across BGM auto->manual failover
        bool manualActivityOpen = false, hasUncommittedAudio = false, stallPokeSent = false;
        bool plannedRolloverOrSleep = false, idleSleepExit = false, clearHandleOnExit = false;
        size_t oaiUncommittedSamples16k = 0;
        uint64_t nextStandbyRetryMs = 0;
        StandbyWarm standby;
        auto markManualTurnClosed = [&]() {
            manualActivityOpen = false;
            manualTurnAudioMs = 0;
            manualCloseSentMs = platform::monotonicMs();
            manualCloseAckMs = 0;
            manualCloseVadSeq = serverVadEndSeq_.load(std::memory_order_acquire);
            manualCloseFinalSeq = serverFinalSeq_.load(std::memory_order_acquire);
        };

        auto drainGeminiUncommittedBeforeClose = [&](uint64_t maxWaitMs) {
            if (!hasUncommittedAudio || !isGeminiRealtimeKind(cfg_.kind) ||
                (activeManualActivity && !manualActivityOpen)) return;
            const uint64_t preSeq = serverFinalSeq_.load(std::memory_order_acquire);
            const uint64_t preRx = lastServerRxMs_.load(std::memory_order_acquire);
            std::string flushErr;
            const bool useActEnd = activeManualActivity && wireMode == GeminiLiveWireMode::DedicatedTranscribe;
            if (activeWs->sendText(useActEnd ? buildGeminiLiveActivityEndJson() : buildGeminiLiveAudioStreamEndJson(), flushErr)) {
                if (useActEnd) { manualActivityOpen = false; manualTurnAudioMs = 0; }
                const uint64_t waitEnd = platform::monotonicMs() + maxWaitMs;
                while (!stopRequested_.load(std::memory_order_acquire) &&
                       !paused_.load(std::memory_order_acquire) &&
                       !activeState->wakeLoop.load(std::memory_order_acquire) &&
                       serverFinalSeq_.load(std::memory_order_acquire) == preSeq &&
                       platform::monotonicMs() < waitEnd) {
                    if (wireMode == GeminiLiveWireMode::LiveTranslate) {
                        const uint64_t curRxNow = lastServerRxMs_.load(std::memory_order_acquire);
                        if (curRxNow > preRx && platform::monotonicMs() >= curRxNow + 300ULL) break;
                    }
                    platform::sleepMs(20);
                }
            }
        };

        logInfo("RealtimeCaption: connected [" + modelName + "]" + (activeManualActivity ? " [manual-vad]" : ""));

        auto startStandbyPrewarm = [&](bool targetManualVad, bool useResumptionHandle) {
            if (standby.started || stopRequested_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) return;
            standby.started = true; standby.ok = false;
            standby.finished.store(false, std::memory_order_release);
            standby.wakeOnce.store(false, std::memory_order_release);
            standby.ws = std::make_unique<platform::WebSocketClient>();
            standby.connState = std::make_shared<WsConnState>();
            standby.connState->routingActive.store(false, std::memory_order_release);
            std::string resumeHandle;
            {
                std::lock_guard<std::mutex> clk(connMu_);
                standbyConn_ = standby.connState;
                if (useResumptionHandle && cfg_.kind == RealtimeStreamKind::GeminiLiveTranslate && preferredTier <= 1) {
                    resumeHandle = savedResumptionHandle_;
                }
            }
            const int tierSnap = preferredTier;
            standby.appliedTier = tierSnap;
            standby.appliedManualActivity = targetManualVad;
            standby.appliedPromptSeq = promptHintSeq_.load(std::memory_order_acquire);
            {
                std::lock_guard<std::mutex> mlk(metaMu_);
                standby.appliedPromptHint = promptHint_; standby.appliedGlossaryHint = glossaryHint_;
                standby.appliedLanguageCodes = languageCodes_;
            }
            standby.thr = std::thread([this, &standby, tierSnap, targetManualVad, resumeHandle]() {
                std::string err;
                bool perm = false, ok = false;
                if (!resumeHandle.empty()) {
                    ok = connectAndSetup(*standby.ws, standby.connState, tierSnap, resumeHandle, targetManualVad,
                                         standby.modelName, standby.wireMode, standby.useManualCommit, err, perm);
                    if (!ok && !stopRequested_.load(std::memory_order_acquire) && !paused_.load(std::memory_order_acquire)) {
                        logInfo("RealtimeCaption: standby resumption handle rejected on tier " +
                                std::to_string(tierSnap) + " (" + err + "); retrying fresh setup on same tier");
                        { std::lock_guard<std::mutex> clk(connMu_); savedResumptionHandle_.clear(); }
                        perm = false;
                    }
                }
                if (!ok && !stopRequested_.load(std::memory_order_acquire) && !paused_.load(std::memory_order_acquire)) {
                    ok = connectAndSetup(*standby.ws, standby.connState, tierSnap, {}, targetManualVad,
                                         standby.modelName, standby.wireMode, standby.useManualCommit, err, perm);
                }
                if (!ok && perm && tierSnap == 0 && isGeminiRealtimeKind(cfg_.kind) &&
                    !stopRequested_.load(std::memory_order_acquire) && !paused_.load(std::memory_order_acquire)) {
                    std::string err2; bool perm2 = false;
                    ok = connectAndSetup(*standby.ws, standby.connState, 1, {}, targetManualVad,
                                         standby.modelName, standby.wireMode, standby.useManualCommit, err2, perm2);
                    if (ok) {
                        standby.appliedTier = 1;
                        standby.appliedPromptHint.clear(); standby.appliedGlossaryHint.clear(); standby.appliedLanguageCodes.clear();
                    }
                }
                standby.ok = ok;
                if (ok) standby.readyAtMs = platform::monotonicMs();
                standby.finished.store(true, std::memory_order_release);
                standby.wakeOnce.store(true, std::memory_order_release);
                queueCv_.notify_all();
            });
        };

        auto promoteReadyStandby = [&](bool flushOldBeforeSwap, const std::string& reasonTag) -> bool {
            if (!standby.started || !standby.finished.load(std::memory_order_acquire)) return false;
            if (standby.thr.joinable()) standby.thr.join();
            bool standbyAlive = standby.ok && standby.ws && standby.connState;
            if (standbyAlive) {
                std::lock_guard<std::mutex> slk(standby.connState->mu);
                if (standby.connState->peerClosed) standbyAlive = false;
            }
            if (!standbyAlive) { standby.reset(connMu_, standbyConn_); return false; }

            if (flushOldBeforeSwap) {
                const uint64_t maxWait = (reasonTag == "goaway" && !hearingSpeech_.load(std::memory_order_acquire))
                    ? 400ULL : ((wireMode == GeminiLiveWireMode::LiveTranslate) ? 900ULL : 1500ULL);
                drainGeminiUncommittedBeforeClose(maxWait);
            }

            // CRITICAL: Close `activeWs` (joining WS recv thread) BEFORE flushing accumulators,
            // resetting parser state, or firing `onSessionBoundary()` so no recv callback races!
            activeState->routingActive.store(false, std::memory_order_release);
            activeWs->close();
            if (!paused_.load(std::memory_order_acquire)) {
                if (wireMode == GeminiLiveWireMode::LiveTranslate) flushLiveTranslateAccumIfNeeded(/*force=*/true);
                else flushPendingActivityEndIfNeeded(/*force=*/true);
            }
            if (cbs_.onSessionBoundary && !stopRequested_.load(std::memory_order_acquire) &&
                !paused_.load(std::memory_order_acquire)) {
                cbs_.onSessionBoundary();
            }

            const uint64_t oldAudioSec = totalAudioSentMs / 1000ULL;
            const uint64_t oldTok = computeSessionTokens();
            activeWs = std::move(standby.ws);
            activeState = std::move(standby.connState);
            modelName = standby.modelName; preferredTier = standby.appliedTier;
            activePromptHint = standby.appliedPromptHint; activeGlossaryHint = standby.appliedGlossaryHint;
            activeLanguageCodes = standby.appliedLanguageCodes; activePromptSeq = standby.appliedPromptSeq;
            wireMode = standby.wireMode; useManualCommit = standby.useManualCommit;
            activeManualActivity = standby.appliedManualActivity && (wireMode == GeminiLiveWireMode::DedicatedTranscribe);
            useManualActivity = activeManualActivity;
            manualVadActive_.store(activeManualActivity, std::memory_order_release);
            manualActivityOpen = false;
            manualTurnAudioMs = manualCloseSentMs = manualCloseAckMs = 0;
            setupVocabTokens = (wireMode == GeminiLiveWireMode::DedicatedTranscribe && preferredTier == 0)
                ? estimateCaptionUtf8Tokens(activePromptHint) : 0ULL;
            standby.clearMeta();
            {
                std::lock_guard<std::mutex> clk(connMu_);
                activeConn_ = activeState;
                standbyConn_.reset();
                savedResumptionHandle_.clear();
            }
            { std::lock_guard<std::mutex> mlk(metaMu_); activeModelName_ = modelName; }
            resetPerConnectionParserState();
            stripStalePostTurnSilenceOnPromotion(activeManualActivity);
            activeState->routingActive.store(true, std::memory_order_release);

            const uint64_t nowSwap = platform::monotonicMs();
            sessionStartMs = lastActivityMs = nowSwap;
            totalAudioSentMs = activeAudioSinceServerRxMs = quietPostVadAudioMs = audibleSinceTranscriptMs = 0;
            autoVadQuietGapChunks = 0;
            seenServerRxMs = lastServerRxMs_.load(std::memory_order_acquire);
            seenTranscriptSeq = serverTranscriptRxSeq_.load(std::memory_order_acquire);
            lastAudibleFinalSeq = serverFinalSeq_.load(std::memory_order_acquire);
            needAutoVadSilencePrimer = !activeManualActivity && isGeminiRealtimeKind(cfg_.kind) &&
                                       (wireMode == GeminiLiveWireMode::DedicatedTranscribe);
            uncommittedReplayBuf.clear();
            hasUncommittedAudio = stallPokeSent = false;
            nextStandbyRetryMs = 0;
            logInfo("RealtimeCaption: seamless fresh rollover [" + modelName + "]" +
                    (activeManualActivity ? " [manual-vad]" : "") + " (" + reasonTag +
                    ", tokens=" + std::to_string(oldTok) + ", streamedAudio=" + std::to_string(oldAudioSec) + "s)");
            if (cbs_.onWireTrace) cbs_.onWireTrace("PROMOTE", reasonTag + " manual=" + std::to_string(activeManualActivity ? 1 : 0) + " oldTok=" + std::to_string(oldTok) + " oldSec=" + std::to_string(oldAudioSec));
            return true;
        };

        while (!stopRequested_.load(std::memory_order_acquire) &&
               !paused_.load(std::memory_order_acquire) &&
               activeState->routingActive.load(std::memory_order_acquire)) {
            const uint64_t curRx = lastServerRxMs_.load(std::memory_order_acquire);
            if (curRx != seenServerRxMs) {
                seenServerRxMs = curRx;
                activeAudioSinceServerRxMs = quietPostVadAudioMs = 0;
                stallPokeSent = false;
            }
            const uint64_t curTransSeq = serverTranscriptRxSeq_.load(std::memory_order_acquire);
            if (curTransSeq != seenTranscriptSeq) {
                seenTranscriptSeq = curTransSeq;
                audibleSinceTranscriptMs = 0;
                uncommittedReplayBuf.clear();
                stallPokeSent = false;
                if (!activeManualActivity) {
                    everGotAutoVadTranscript = true;
                    manualFailoverCooldownUntilMs = 0;
                }
            }
            if (serverFinalSeq_.load(std::memory_order_acquire) != lastAudibleFinalSeq) hasUncommittedAudio = false;

            bool peerClosed = false, goAway = false;
            {
                std::lock_guard<std::mutex> wlk(activeState->mu);
                peerClosed = activeState->peerClosed;
                goAway = activeState->goAwayReceived;
                if (activeState->resumptionCleared) {
                    std::lock_guard<std::mutex> clk(connMu_);
                    savedResumptionHandle_.clear();
                    activeState->resumptionCleared = false;
                } else if (!activeState->resumptionHandle.empty()) {
                    std::lock_guard<std::mutex> clk(connMu_);
                    savedResumptionHandle_ = activeState->resumptionHandle;
                }
            }

            const uint64_t now = platform::monotonicMs();
            bool needReconnect = peerClosed, needIdleSleep = false, wantManualFailoverPrewarm = false;

            // Guarded continuous-BGM deaf-Auto-VAD failover & wedged-turn watchdog:
            // - >= 600ms of true non-audible quiet (`!item.isAudible`) resets deaf-Auto-VAD counters so intermittent
            //   room clicks/sighs never poke `audioStreamEnd` or switch into `[manual-vad]`.
            // - Cold-start continuous BGM + voiced commentary (>= 3.6s) fails over promptly and replays 5.6s so
            //   opening low-volume speech is never lost; once Auto-VAD has already proven active on this stream,
            //   require >= 11.5s continuous audio before probing `[manual-vad]` so short musical interludes stay Auto-VAD.
            if (!needReconnect && isGeminiRealtimeKind(cfg_.kind)) {
                const bool isAutoDed = !activeManualActivity && (wireMode == GeminiLiveWireMode::DedicatedTranscribe);
                const bool failoverCooling = isAutoDed && !customStallCfg && (now < manualFailoverCooldownUntilMs);
                const bool coldZeroText = isAutoDed && (seenTranscriptSeq == 0) && !everGotAutoVadTranscript;
                const uint64_t effStallMs = activeManualActivity ? std::max<uint64_t>(stallWatchdogMs * 3ULL, 30000ULL)
                    : ((!customStallCfg && isAutoDed) ? (coldZeroText ? 3600ULL : 11500ULL) : stallWatchdogMs);
                const uint64_t effPokeMs = activeManualActivity ? ((effStallMs * 2ULL) / 3ULL)
                    : ((!customStallCfg && isAutoDed) ? (coldZeroText ? 2000ULL : 7500ULL) : stallPokeMs);
                const uint64_t postVadStallMs = (!customStallCfg && isAutoDed)
                    ? (coldZeroText ? 3600ULL : 11500ULL) : (stallWatchdogMs * 2ULL);
                const uint64_t postVadPokeMs = (postVadStallMs * 2ULL) / 3ULL;
                const uint64_t textBlindLimitMs = coldZeroText
                    ? (customStallCfg ? (stallWatchdogMs * 2ULL) : 3600ULL) : (postVadStallMs + 600ULL);
                const uint64_t textBlindPokeMs  = (!customStallCfg && coldZeroText) ? 2000ULL : postVadPokeMs;
                const bool wantPoke = !failoverCooling && (
                                      (activeAudioSinceServerRxMs >= effPokeMs) ||
                                      (!activeManualActivity && quietPostVadAudioMs >= postVadPokeMs) ||
                                      (isAutoDed && audibleSinceTranscriptMs >= textBlindPokeMs));
                wantManualFailoverPrewarm = wantPoke && isAutoDed;
                if (wantManualFailoverPrewarm && !standby.started && now >= nextStandbyRetryMs) {
                    startStandbyPrewarm(/*targetManualVad=*/true, /*useResumptionHandle=*/false);
                }
                if (wantPoke && !stallPokeSent) {
                    std::string pokeErr;
                    const bool useManualEnd = activeManualActivity && wireMode == GeminiLiveWireMode::DedicatedTranscribe;
                    if (!useManualEnd || manualActivityOpen) {
                        const std::string pokeFrame = useManualEnd ? buildGeminiLiveActivityEndJson() : buildGeminiLiveAudioStreamEndJson();
                        if (activeWs->sendText(pokeFrame, pokeErr)) {
                            if (cbs_.onWireTrace) cbs_.onWireTrace("TX_POKE", pokeFrame);
                            if (wireMode == GeminiLiveWireMode::DedicatedTranscribe) noteClientActivityBoundary(/*isStart=*/false);
                            if (useManualEnd) markManualTurnClosed();
                            stallPokeSent = true;
                            logInfo(std::string("RealtimeCaption: nudging quiet server turn with ") +
                                    (useManualEnd ? "activityEnd" : "audioStreamEnd") + " after " +
                                    std::to_string(std::max({ activeAudioSinceServerRxMs, quietPostVadAudioMs, audibleSinceTranscriptMs })) + "ms audio");
                        }
                    }
                }
                const bool hitStall = !failoverCooling && (
                                      (activeAudioSinceServerRxMs >= effStallMs) ||
                                      (!activeManualActivity && quietPostVadAudioMs >= postVadStallMs) ||
                                      (isAutoDed && audibleSinceTranscriptMs >= textBlindLimitMs));
                if (hitStall) {
                    const uint64_t silentMs = std::max({ activeAudioSinceServerRxMs, quietPostVadAudioMs, audibleSinceTranscriptMs });
                    const bool upgradeToManual = isAutoDed;
                    if (upgradeToManual) useManualActivity = true;
                    logWarn(upgradeToManual
                        ? ("RealtimeCaption: server auto-VAD quiet across continuous BGM (" + std::to_string(silentMs) + "ms); switching to manual activity mode")
                        : ("RealtimeCaption: server transcription stall (" + std::to_string(silentMs) + "ms active audio); resetting fresh session"));
                    std::deque<OutboundItem> rescueAudio;
                    if (upgradeToManual && !uncommittedReplayBuf.empty()) rescueAudio = std::move(uncommittedReplayBuf);
                    auto prependRescueAudio = [&]() {
                        if (rescueAudio.empty()) return;
                        std::lock_guard<std::mutex> qlk(queueMu_);
                        while (!sendQueue_.empty() && sendQueue_.front().kind == OutboundItem::Kind::FlushEnd) sendQueue_.pop_front();
                        for (auto it = rescueAudio.rbegin(); it != rescueAudio.rend(); ++it) sendQueue_.push_front(std::move(*it));
                        rescueAudio.clear();
                    };
                    if (standby.started && standby.appliedManualActivity == useManualActivity &&
                        !standby.finished.load(std::memory_order_acquire) && standby.thr.joinable()) {
                        standby.thr.join();
                    }
                    if (standby.appliedManualActivity == useManualActivity &&
                        promoteReadyStandby(/*flushOldBeforeSwap=*/false, upgradeToManual ? "manual-vad-failover" : "stall-recovery")) {
                        prependRescueAudio();
                        continue;
                    }
                    prependRescueAudio();
                    needReconnect = plannedRolloverOrSleep = clearHandleOnExit = true;
                }
            }

            // Unified pre-warmed seamless rollover for Gemini Live:
            // triggers on token budget (DedicatedTranscribe), GoAway, wall-clock ceiling, context update,
            // or automatic recovery from `[manual-vad]` back to neural Auto-VAD once BGM clears or yields >= 2 empty turns.
            if (!needReconnect && isGeminiRealtimeKind(cfg_.kind)) {
                const uint64_t sessionTokens = computeSessionTokens();
                const uint64_t softWallMs = (wireMode == GeminiLiveWireMode::LiveTranslate) ? 3000000ULL : 105000ULL;
                const uint64_t hardWallMs = (wireMode == GeminiLiveWireMode::LiveTranslate) ? 3240000ULL : 128000ULL;
                const bool needTokenRollover =
                    (wireMode == GeminiLiveWireMode::DedicatedTranscribe) && (sessionTokens >= softFreshRolloverTokens);
                const bool needWallOrGoAway = goAway || (now >= sessionStartMs + softWallMs);
                const bool mustRollover = needTokenRollover || needWallOrGoAway;

                auto shouldRevertManualToAutoVad = [&]() -> bool {
                    if (!activeManualActivity) return false;
                    const uint32_t emptyStreak = manualEmptyTurnStreak_.load(std::memory_order_acquire);
                    if (emptyStreak >= 2u && !hearingSpeech_.load(std::memory_order_acquire)) return true;
                    // Pure-music probe guard: if manual-vad failover produced 0 speech on its first closed turn,
                    // Auto-VAD was right to stay quiet — keep pre-warming & revert as soon as standby is ready!
                    if (emptyStreak >= 1u && seenTranscriptSeq == 0) return true;
                    std::lock_guard<std::mutex> alk(audioMu_);
                    return !streamAwake_ && silentChunksSinceVoice_ >= 15u && noiseFloorRms_ < 0.0025f;
                };
                const bool needAutoVadRevert = shouldRevertManualToAutoVad();
                const bool emptyProbeRevert = needAutoVadRevert && seenTranscriptSeq == 0 &&
                                              manualEmptyTurnStreak_.load(std::memory_order_acquire) >= 1u;

                bool needContextRefresh = false, majorCtxShift = false;
                if (!mustRollover && preferredTier == 0 &&
                    promptHintSeq_.load(std::memory_order_acquire) != activePromptSeq) {
                    std::string latestHint, latestGlossary;
                    std::vector<std::string> latestLangs;
                    {
                        std::lock_guard<std::mutex> mlk(metaMu_);
                        latestHint = promptHint_; latestGlossary = glossaryHint_; latestLangs = languageCodes_;
                    }
                    const bool hintDiff = !latestHint.empty() && latestHint != activePromptHint;
                    const bool glossDiff = (wireMode == GeminiLiveWireMode::LiveTranslate) &&
                                           !latestGlossary.empty() && latestGlossary != activeGlossaryHint;
                    const bool langDiff = (latestLangs != activeLanguageCodes);
                    if (hintDiff || glossDiff || langDiff) {
                        const uint64_t ageMs = (now >= sessionStartMs) ? (now - sessionStartMs) : 0;
                        const bool firstDiscovery = (hintDiff && activePromptHint.empty()) ||
                                                    (glossDiff && activeGlossaryHint.empty()) ||
                                                    (langDiff && activeLanguageCodes.empty() && !latestLangs.empty());
                        majorCtxShift = langDiff ||
                                        (hintDiff && isSignificantRealtimeVocabUpdate(activePromptHint, latestHint)) ||
                                        (glossDiff && isSignificantRealtimeVocabUpdate(activeGlossaryHint, latestGlossary));
                        needContextRefresh = (firstDiscovery && ageMs >= vocabInitialDelayMs) ||
                                             (majorCtxShift && ageMs >= vocabRefreshMinAgeMs);
                    }
                }

                if (mustRollover || needContextRefresh || needAutoVadRevert) {
                    const bool standbyManual = activeManualActivity && !needAutoVadRevert;
                    if (standby.started && standby.finished.load(std::memory_order_acquire) &&
                        standby.appliedManualActivity != standbyManual) {
                        standby.reset(connMu_, standbyConn_);
                    }
                    if (!standby.started && now >= nextStandbyRetryMs) {
                        startStandbyPrewarm(standbyManual, /*useResumptionHandle=*/goAway);
                    } else if (standby.started && standby.finished.load(std::memory_order_acquire)) {
                        standby.wakeOnce.store(false, std::memory_order_release);
                        if (standby.ok) {
                            const bool staleCtxStandby = !mustRollover && !needAutoVadRevert &&
                                                         standby.readyAtMs > 0 && (now >= standby.readyAtMs + 25000ULL);
                            if (staleCtxStandby) { standby.reset(connMu_, standbyConn_); nextStandbyRetryMs = now + 8000ULL; }
                            else {
                                const bool audioQuiet = !hearingSpeech_.load(std::memory_order_acquire);
                                const uint32_t quietChunks = silentAudioChunks_.load(std::memory_order_acquire);
                                const bool turnOpen = hasActiveUnfinalizedTurn(wireMode) ||
                                    (!activeManualActivity && serverInActivity_.load(std::memory_order_acquire));
                                const bool cleanSpot = goAway ? (audioQuiet || (!turnOpen && !hasUncommittedAudio))
                                    : ((mustRollover || needAutoVadRevert) ? (!turnOpen && (!hasUncommittedAudio || audioQuiet || !manualActivityOpen || emptyProbeRevert))
                                        : ((!turnOpen && (!hasUncommittedAudio || (audioQuiet && quietChunks >= ctxSwapMinSilentChunks))) ||
                                           (audioQuiet && quietChunks >= 30u)));
                                const uint64_t readyGraceMs = goAway ? 4000ULL : 25000ULL;
                                const bool hardCeiling = (needTokenRollover && sessionTokens >= hardFreshRolloverTokens) ||
                                                         (now >= sessionStartMs + hardWallMs) ||
                                                         (mustRollover && standby.readyAtMs > 0 && now >= standby.readyAtMs + readyGraceMs);
                                if (cleanSpot || hardCeiling) {
                                    const char* tag = goAway ? "goaway"
                                        : (needTokenRollover ? "fresh-window"
                                            : (needWallOrGoAway ? "wall-clock"
                                                : (needAutoVadRevert ? "auto-vad-revert" : "context-refresh")));
                                    if (promoteReadyStandby(/*flushOldBeforeSwap=*/true, tag)) {
                                        if (emptyProbeRevert) manualFailoverCooldownUntilMs = platform::monotonicMs() + 15000ULL;
                                        continue;
                                    }
                                    nextStandbyRetryMs = now + 6000ULL;
                                }
                            }
                        } else { standby.reset(connMu_, standbyConn_); nextStandbyRetryMs = now + 8000ULL; }
                    }
                } else if (standby.started && standby.finished.load(std::memory_order_acquire) &&
                           !(wantManualFailoverPrewarm && standby.appliedManualActivity && !activeManualActivity)) {
                    standby.reset(connMu_, standbyConn_);
                }

                // Fallback cold rollover ONLY if standby failed or hard ceiling breached without standby ready.
                const bool standbyDoneFailed = standby.finished.load(std::memory_order_acquire) && !standby.ok;
                const bool breachHard = (needTokenRollover && sessionTokens >= hardFreshRolloverTokens &&
                                         (!standby.started || standbyDoneFailed || sessionTokens >= hardFreshRolloverTokens + 150ULL)) ||
                                        (now >= sessionStartMs + hardWallMs) ||
                                        (goAway && !hearingSpeech_.load(std::memory_order_acquire) && standbyDoneFailed);
                if (breachHard) {
                    logInfo("RealtimeCaption: proactive rollover at hard ceiling (tokens=" + std::to_string(sessionTokens) + ")");
                    if (needAutoVadRevert) useManualActivity = false;
                    needReconnect = plannedRolloverOrSleep = clearHandleOnExit = true;
                }
            }

            // Commit open `[manual-vad]` turn if audio ingress stops delivering packets for >= 900ms.
            if (!needReconnect && activeManualActivity && manualActivityOpen && now >= lastActivityMs + 900ULL) {
                bool qEmpty = false;
                { std::lock_guard<std::mutex> qlk(queueMu_); qEmpty = sendQueue_.empty(); }
                if (qEmpty) {
                    std::string endErr;
                    if (activeWs->sendText(buildGeminiLiveActivityEndJson(), endErr)) {
                        if (cbs_.onWireTrace) cbs_.onWireTrace("TX_IDLE_END", "activityEnd_900ms");
                        noteClientActivityBoundary(/*isStart=*/false);
                        markManualTurnClosed(); lastActivityMs = now;
                    }
                }
            }

            // Sleep idle socket cleanly after 55 seconds of pure silence (well inside 120s server inactivity timeout)
            if (!needReconnect && !hearingSpeech_.load(std::memory_order_acquire) && now >= lastActivityMs + 55000ULL) {
                std::lock_guard<std::mutex> qlk(queueMu_);
                if (sendQueue_.empty()) {
                    needIdleSleep = idleSleepExit = plannedRolloverOrSleep = clearHandleOnExit = true;
                    useManualActivity = false;
                }
            }

            if (wireMode == GeminiLiveWireMode::LiveTranslate) flushLiveTranslateAccumIfNeeded(/*force=*/false);
            else if (isGeminiRealtimeKind(cfg_.kind)) flushPendingActivityEndIfNeeded(/*force=*/false);
            else flushOpenAiPendingItems(/*force=*/false);

            if (needReconnect || needIdleSleep) break;

            OutboundItem item;
            bool hasItem = false;
            {
                std::unique_lock<std::mutex> qlk(queueMu_);
                if (sendQueue_.empty()) {
                    const int waitMs = (!hearingSpeech_.load(std::memory_order_acquire) &&
                                        wireMode == GeminiLiveWireMode::DedicatedTranscribe) ? 150 : 40;
                    queueCv_.wait_for(qlk, std::chrono::milliseconds(waitMs), [&]() {
                        return stopRequested_.load(std::memory_order_acquire) ||
                               paused_.load(std::memory_order_acquire) ||
                               !sendQueue_.empty() ||
                               activeState->wakeLoop.load(std::memory_order_acquire) ||
                               standby.wakeOnce.load(std::memory_order_acquire);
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
                if (isGeminiRealtimeKind(cfg_.kind)) {
                    if (needAutoVadSilencePrimer) {
                        needAutoVadSilencePrimer = false;
                        if (item.isAudible) {
                            const std::vector<int16_t> zeroPrimer(kChunkSamples100Ms, 0);
                            std::string primerErr;
                            if (!activeWs->sendText(buildGeminiLiveAudioChunkJson(zeroPrimer.data(), zeroPrimer.size()), primerErr)) {
                                logWarn("RealtimeCaption: primer send failed (" + primerErr + "); reconnecting");
                                break;
                            }
                        }
                    }
                    if (activeManualActivity && wireMode == GeminiLiveWireMode::DedicatedTranscribe && !manualActivityOpen) {
                        if (manualCloseSentMs > 0) {
                            const uint64_t nowSend = platform::monotonicMs();
                            const bool gotFinal = (serverFinalSeq_.load(std::memory_order_acquire) != manualCloseFinalSeq);
                            const bool gotVadEnd = (serverVadEndSeq_.load(std::memory_order_acquire) != manualCloseVadSeq);
                            if (manualCloseAckMs == 0 && (gotFinal || gotVadEnd)) manualCloseAckMs = nowSend;
                            const bool fastMock = (cfg_.stallWatchdogMs > 0 && cfg_.stallWatchdogMs < 2000ULL);
                            const uint64_t maxAckWait = fastMock ? 140ULL : 750ULL;
                            const bool waitingFinal = gotVadEnd && !gotFinal && hasActiveUnfinalizedTurn(wireMode);
                            const uint64_t ackPad = fastMock ? 30ULL : (gotFinal ? 45ULL : (waitingFinal ? 350ULL : 75ULL));
                            const uint64_t settleUntil = (manualCloseAckMs > 0)
                                ? std::min(manualCloseAckMs + ackPad, manualCloseSentMs + maxAckWait + 60ULL)
                                : (manualCloseSentMs + maxAckWait);
                            if (nowSend < settleUntil) {
                                { std::lock_guard<std::mutex> qlk(queueMu_); sendQueue_.push_front(std::move(item)); }
                                platform::sleepMs(15);
                                continue;
                            }
                            manualCloseSentMs = manualCloseAckMs = 0;
                        }
                        noteClientActivityBoundary(/*isStart=*/true);
                        std::string actErr;
                        if (!activeWs->sendText(buildGeminiLiveActivityStartJson(), actErr)) {
                            logWarn("RealtimeCaption: activityStart send failed (" + actErr + "); reconnecting");
                            break;
                        }
                        if (cbs_.onWireTrace) cbs_.onWireTrace("TX_CTRL", "{\"realtimeInput\":{\"activityStart\":{}}}");
                        manualActivityOpen = true;
                        manualTurnAudioMs = 0;
                    }
                    frameJson = buildGeminiLiveAudioChunkJson(item.pcm.data(), item.pcm.size());
                } else {
                    up24k.process(item.pcm.data(), item.pcm.size(), pcm24kBuf);
                    if (pcm24kBuf.empty()) continue;
                    oaiUncommittedSamples16k += item.pcm.size();
                    frameJson = buildOpenAiRealtimeAudioAppendJson(pcm24kBuf.data(), pcm24kBuf.size());
                }
            } else if (item.kind == OutboundItem::Kind::UpdatePrompt) {
                if (cfg_.kind == RealtimeStreamKind::OpenAiRealtimeTranscribe) {
                    frameJson = buildOpenAiRealtimeSetupJson(modelName, /*useServerVad=*/!useManualCommit, item.promptHint);
                } else continue;
            } else {
                if (isGeminiRealtimeKind(cfg_.kind)) {
                    if (activeManualActivity && wireMode == GeminiLiveWireMode::DedicatedTranscribe) {
                        if (!manualActivityOpen) continue;
                        frameJson = buildGeminiLiveActivityEndJson();
                        markManualTurnClosed();
                    } else {
                        frameJson = buildGeminiLiveAudioStreamEndJson();
                    }
                } else {
                    const bool needCommit = (useManualCommit && oaiUncommittedSamples16k > 0) ||
                                            (!useManualCommit && oaiServerInSpeech_.load(std::memory_order_acquire) &&
                                             oaiUncommittedSamples16k > 0);
                    if (!needCommit) { up24k.reset(); oaiUncommittedSamples16k = 0; continue; }
                    auto sendOaiBuf = [&]() {
                        if (pcm24kBuf.empty()) return true;
                        std::string err;
                        if (activeWs->sendText(buildOpenAiRealtimeAudioAppendJson(pcm24kBuf.data(), pcm24kBuf.size()), err)) return true;
                        logWarn("RealtimeCaption: send failed (" + err + "); reconnecting");
                        return false;
                    };
                    if (oaiUncommittedSamples16k < kChunkSamples100Ms) {
                        std::vector<int16_t> pad(kChunkSamples100Ms - oaiUncommittedSamples16k, 0);
                        up24k.process(pad.data(), pad.size(), pcm24kBuf);
                        if (!sendOaiBuf()) break;
                    }
                    up24k.flushTail(pcm24kBuf);
                    if (!sendOaiBuf()) break;
                    oaiUncommittedSamples16k = 0;
                    oaiServerInSpeech_.store(false, std::memory_order_release);
                    frameJson = buildOpenAiRealtimeAudioCommitJson();
                }
            }

            std::string sendErr;
            if (!activeWs->sendText(frameJson, sendErr)) {
                logWarn("RealtimeCaption: send failed (" + sendErr + "); reconnecting");
                break;
            }
            if (cbs_.onWireTrace && item.kind != OutboundItem::Kind::AudioPcm16k) cbs_.onWireTrace("TX_CTRL", frameJson);
            if (item.kind == OutboundItem::Kind::FlushEnd &&
                isGeminiRealtimeKind(cfg_.kind) &&
                wireMode == GeminiLiveWireMode::DedicatedTranscribe) {
                noteClientActivityBoundary(/*isStart=*/false);
            }
            lastActivityMs = platform::monotonicMs();
            if (item.kind == OutboundItem::Kind::AudioPcm16k) {
                const uint64_t chunkMs = std::max<uint64_t>(20ULL, (item.pcm.size() * 1000ULL) / kCaptionSampleRate);
                totalAudioSentMs += chunkMs;
                if (activeManualActivity && manualActivityOpen) {
                    manualTurnAudioMs += chunkMs;
                    if (manualTurnAudioMs >= 22000ULL) {
                        std::string endErr;
                        if (activeWs->sendText(buildGeminiLiveActivityEndJson(), endErr)) {
                            if (cbs_.onWireTrace) cbs_.onWireTrace("TX_MAX22S_END", "activityEnd_22s");
                            noteClientActivityBoundary(/*isStart=*/false);
                            markManualTurnClosed();
                        }
                    }
                }
                if (!activeManualActivity && wireMode == GeminiLiveWireMode::DedicatedTranscribe &&
                    isGeminiRealtimeKind(cfg_.kind)) {
                    const bool inOpenServerTurn = serverInActivity_.load(std::memory_order_acquire) ||
                                                  hasActiveUnfinalizedTurn(wireMode);
                    if (!inOpenServerTurn && !item.isAudible) {
                        if (++autoVadQuietGapChunks >= 6u) {
                            activeAudioSinceServerRxMs = quietPostVadAudioMs = audibleSinceTranscriptMs = 0;
                            stallPokeSent = false;
                            uncommittedReplayBuf.clear();
                        }
                    } else {
                        autoVadQuietGapChunks = 0;
                    }
                    if (!uncommittedReplayBuf.empty() || item.isAudible) {
                        uncommittedReplayBuf.push_back(OutboundItem{
                            OutboundItem::Kind::AudioPcm16k, item.pcm, {}, item.isAudible, item.hasVoice
                        });
                        while (uncommittedReplayBuf.size() > kMaxAutoVadReplayChunks) uncommittedReplayBuf.pop_front();
                    }
                }
                if (item.isAudible && (activeManualActivity || item.hasVoice)) {
                    const bool serverQuietBetweenTurns = !activeManualActivity &&
                        (wireMode == GeminiLiveWireMode::DedicatedTranscribe) &&
                        sawServerVadEvent_.load(std::memory_order_acquire) &&
                        !serverInActivity_.load(std::memory_order_acquire);
                    if (!serverQuietBetweenTurns) activeAudioSinceServerRxMs += chunkMs;
                    else quietPostVadAudioMs += chunkMs;
                    audibleSinceTranscriptMs += chunkMs;
                    hasUncommittedAudio = true;
                    lastAudibleFinalSeq = serverFinalSeq_.load(std::memory_order_acquire);
                }
            }
        }

        bool wasPeerClosed = false;
        { std::lock_guard<std::mutex> wlk(activeState->mu); wasPeerClosed = activeState->peerClosed; }
        if (plannedRolloverOrSleep && !idleSleepExit && !wasPeerClosed &&
            !stopRequested_.load(std::memory_order_acquire) &&
            !paused_.load(std::memory_order_acquire)) {
            drainGeminiUncommittedBeforeClose((wireMode == GeminiLiveWireMode::LiveTranslate) ? 900ULL : 1200ULL);
        }

        // CRITICAL close ordering: join standby & active WS recv thread FIRST before flushing/resetting!
        standby.reset(connMu_, standbyConn_);
        activeState->routingActive.store(false, std::memory_order_release);
        manualVadActive_.store(false, std::memory_order_release);
        connected_.store(false, std::memory_order_release);
        activeWs->close();

        const bool isPaused = paused_.load(std::memory_order_acquire);
        if (!isPaused) {
            if (wireMode == GeminiLiveWireMode::LiveTranslate) flushLiveTranslateAccumIfNeeded(/*force=*/true);
            else if (isGeminiRealtimeKind(cfg_.kind)) flushPendingActivityEndIfNeeded(/*force=*/true);
            else flushOpenAiPendingItems(/*force=*/true);
        }
        resetPerConnectionParserState();
        {
            std::lock_guard<std::mutex> clk(connMu_);
            if (activeConn_ == activeState) activeConn_.reset();
            if (clearHandleOnExit) savedResumptionHandle_.clear();
        }
        if (cbs_.onSessionBoundary && !stopRequested_.load(std::memory_order_acquire) && !isPaused) {
            cbs_.onSessionBoundary();
        }

        if (stopRequested_.load(std::memory_order_acquire)) break;
        if (paused_.load(std::memory_order_acquire)) continue;

        const uint64_t liveDurMs = platform::monotonicMs() - sessionStartMs;
        if (!plannedRolloverOrSleep && liveDurMs < 4000ULL) {
            ++rapidDisconnectStreak;
            const uint64_t backoffMs = static_cast<uint64_t>(std::min(3000, 300 * (1 << std::min(rapidDisconnectStreak - 1, 3))));
            std::unique_lock<std::mutex> qlk(queueMu_);
            queueCv_.wait_for(qlk, std::chrono::milliseconds(backoffMs), [&]() {
                return stopRequested_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire);
            });
        } else rapidDisconnectStreak = 0;

        {
            std::lock_guard<std::mutex> qlk(queueMu_);
            bool shouldWake = !sendQueue_.empty() || hearingSpeech_.load(std::memory_order_acquire);
            if (!shouldWake && !idleSleepExit) {
                shouldWake = clearHandleOnExit;
                if (!shouldWake) {
                    std::lock_guard<std::mutex> wlk(activeState->mu);
                    shouldWake = activeState->peerClosed || activeState->goAwayReceived;
                }
            }
            if (!paused_.load(std::memory_order_acquire) && shouldWake) wakeRequested_ = true;
        }
    }

    manualVadActive_.store(false, std::memory_order_release);
    connected_.store(false, std::memory_order_release);
    running_.store(false, std::memory_order_release);
}

} // namespace hoverdict
