#include "caption/realtime_caption_session.h"
#include "common/cancel_signal.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <chrono>

namespace hoverdict {

void RealtimeCaptionSession::runLoop() {
    const int maxTiers = (cfg_.kind == RealtimeStreamKind::GeminiLiveTranslate ||
                          cfg_.kind == RealtimeStreamKind::BailianLiveTranslate) ? 4 : 2;
    const uint64_t idleSleepLimitMs = 55000ULL;
    const uint64_t softFreshRolloverTokens = (cfg_.freshRolloverSoftTokens > 0) ? cfg_.freshRolloverSoftTokens : 2400ULL;
    const uint64_t prewarmFreshRolloverTokens = (softFreshRolloverTokens >= 250ULL)
        ? ((softFreshRolloverTokens * 5ULL) / 6ULL) : softFreshRolloverTokens;
    const uint64_t hardFreshRolloverTokens = std::max(softFreshRolloverTokens + 4ULL,
        (cfg_.freshRolloverHardTokens > 0) ? cfg_.freshRolloverHardTokens : 3800ULL);
    const bool customStallCfg = (cfg_.stallWatchdogMs > 0);
    const uint64_t stallWatchdogMs = customStallCfg ? cfg_.stallWatchdogMs : 10500ULL;
    const uint64_t stallPokeMs = std::max<uint64_t>(200ULL, (stallWatchdogMs * 2ULL) / 3ULL);
    const bool explicitFastVocabCfg = (cfg_.vocabRefreshMinAgeMs > 0 && cfg_.vocabRefreshMinAgeMs < 45000ULL);
    const uint64_t vocabRefreshMinAgeMs = (cfg_.vocabRefreshMinAgeMs > 0) ? cfg_.vocabRefreshMinAgeMs : 45000ULL;
    const uint32_t ctxSwapMinSilentChunks = (cfg_.vocabRefreshMinAgeMs > 0 && cfg_.vocabRefreshMinAgeMs < 5000ULL) ? 4u : 8u;

    int preferredTier = 0, consecutiveTransportFailures = 0, rapidDisconnectStreak = 0;
    bool useManualActivity = false, everEstablished = false, everGotAutoVadTranscript = false;
    uint64_t manualFailoverCooldownUntilMs = 0;
    uint32_t consecutiveEmptyProbes = 0;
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

    auto stripStalePostTurnSilenceOnPromotion = [&](bool targetManualVad) {
        bool hasQueuedAudible = false;
        {
            std::lock_guard<std::mutex> qlk(queueMu_);
            while (!sendQueue_.empty() && (sendQueue_.front().kind == OutboundItem::Kind::FlushEnd ||
                   (sendQueue_.front().kind == OutboundItem::Kind::AudioPcm16k &&
                    !sendQueue_.front().isAudible && !sendQueue_.front().isPreRoll))) sendQueue_.pop_front();
            for (const auto& it : sendQueue_)
                if (it.kind == OutboundItem::Kind::AudioPcm16k && it.isAudible) { hasQueuedAudible = true; break; }
        }
        std::lock_guard<std::mutex> alk(audioMu_);
        if (targetManualVad) activeChunksSinceCommit_ = bgmDipChunks_ = 0;
        if (!hasQueuedAudible && streamAwake_ && silentChunksSinceVoice_ >= 3u) {
            streamAwake_ = false; silentChunksSinceVoice_ = activeChunksSinceCommit_ = bgmDipChunks_ = 0;
        }
    };
    auto prependQueuedAudio = [&](std::deque<OutboundItem>& replay) {
        if (replay.empty()) return;
        std::lock_guard<std::mutex> qlk(queueMu_);
        while (!sendQueue_.empty() && sendQueue_.front().kind == OutboundItem::Kind::FlushEnd) sendQueue_.pop_front();
        for (auto it = replay.rbegin(); it != replay.rend(); ++it) sendQueue_.push_front(std::move(*it));
        replay.clear();
    };
    auto connectTierWithOptionalHandle = [&](platform::WebSocketClient& ws, const std::shared_ptr<WsConnState>& state,
                                             int tier, const std::string& handle, bool manualVad, std::string& outMdl,
                                             GeminiLiveWireMode& outMode, bool& outManCommit, std::string& outErr, bool& outPermReject) {
        outPermReject = false;
        if (!handle.empty()) {
            if (connectAndSetup(ws, state, tier, handle, manualVad, outMdl, outMode, outManCommit, outErr, outPermReject)) return true;
            if (stopRequested_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire) ||
                isRealtimeAuthOrBillingFatalError(outErr)) return false;
            logInfo("RealtimeCaption: resumption handle rejected on tier " + std::to_string(tier) + " (" + outErr + "); retrying fresh setup");
            { std::lock_guard<std::mutex> clk(connMu_); savedResumptionHandle_.clear(); }
            outPermReject = false;
        }
        return connectAndSetup(ws, state, tier, {}, manualVad, outMdl, outMode, outManCommit, outErr, outPermReject);
    };
    auto flushConnectionTurns = [&](GeminiLiveWireMode mode) {
        if (mode == GeminiLiveWireMode::LiveTranslate) flushLiveTranslateAccumIfNeeded(true);
        else if (isGeminiRealtimeKind(cfg_.kind)) flushPendingActivityEndIfNeeded(true);
        else flushOpenAiPendingItems(true);
    };
    enum class ExitReason : uint8_t {
        None = 0, PeerDisconnect, SendFailed, PlannedRollover, StallReconnect, IdleSleep
    };

    while (!stopRequested_.load(std::memory_order_acquire)) {
        {
            std::unique_lock<std::mutex> qlk(queueMu_);
            queueCv_.wait(qlk, [&]() {
                if (stopRequested_.load(std::memory_order_acquire)) return true;
                if (paused_.load(std::memory_order_acquire)) return false;
                return wakeRequested_ || !sendQueue_.empty();
            });
            if (stopRequested_.load(std::memory_order_acquire)) break;
            if (paused_.load(std::memory_order_acquire)) { useManualActivity = false; continue; }
            if (!wakeRequested_ && sendQueue_.empty()) continue;
            wakeRequested_ = false;
            innerWake_ = false;
        }
        connectCancel_.store(false, std::memory_order_release);
        if (stopRequested_.load(std::memory_order_acquire)) break;
        if (paused_.load(std::memory_order_acquire)) {
            signalCancel(connectCancel_);
            useManualActivity = false;
            continue;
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
            const std::string tryHandle =
                (cfg_.kind == RealtimeStreamKind::GeminiLiveTranslate && tier <= 1 && tier == preferredTier)
                ? savedHandle : std::string{};
            if (connectTierWithOptionalHandle(*activeWs, activeState, tier, tryHandle, useManualActivity,
                                              modelName, wireMode, useManualCommit, connectErr, permReject)) {
                preferredTier = tier; connectedOk = everEstablished = true;
                consecutiveTransportFailures = 0; allTiersPermRejected = false;
                break;
            }
            if (stopRequested_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) break;
            logWarn("RealtimeCaption: setup tier " + std::to_string(tier) + " (" + modelName + ") failed: " + connectErr);
            if (isRealtimeAuthOrBillingFatalError(connectErr)) { fatalAuthErr = true; allTiersPermRejected = false; break; }
            if (permReject) {
                { std::lock_guard<std::mutex> clk(connMu_); savedResumptionHandle_.clear(); }
                savedHandle.clear();
                continue;
            }
            allTiersPermRejected = false;
            break;
        }

        if (stopRequested_.load(std::memory_order_acquire)) { activeWs->close(); break; }
        if (paused_.load(std::memory_order_acquire)) {
            activeState->routingActive.store(false, std::memory_order_release);
            activeWs->close();
            { std::lock_guard<std::mutex> clk(connMu_); if (activeConn_ == activeState) activeConn_.reset(); }
            resetPerConnectionParserState();
            useManualActivity = false;
            continue;
        }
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
        bool activeManualActivity = useManualActivity && (wireMode == GeminiLiveWireMode::DedicatedTranscribe);
        up24k.reset();

        uint64_t sessionStartMs = 0, lastActivityMs = 0, totalAudioSentMs = 0, setupVocabTokens = 0;
        uint64_t activeAudioSinceServerRxMs = 0, quietPostVadAudioMs = 0, audibleSinceTranscriptMs = 0, manualTurnAudioMs = 0;
        uint64_t unfinalizedVoicedAudioMs = 0, nextStandbyRetryMs = 0;
        uint32_t autoVadQuietGapChunks = 0;
        uint64_t manualCloseSentMs = 0, manualCloseAckMs = 0, manualCloseVadSeq = 0, manualCloseFinalSeq = 0;
        uint64_t seenServerRxSeq = 0, seenTranscriptSeq = 0, seenTrueFinalSeq = 0, seenDiscardSeq = 0, lastAudibleFinalSeq = 0;
        bool hadTranscriptSinceTrueFinal = false;
        bool manualActivityOpen = false, hasUncommittedAudio = false, stallPokeSent = false;
        ExitReason exitReason = ExitReason::None;
        size_t oaiUncommittedSamples16k = 0;
        std::deque<OutboundItem> uncommittedReplayBuf;
        static constexpr size_t kMaxAutoVadReplayChunks = 56;
        struct SentAudioChunk { uint64_t endAudioMs = 0; OutboundItem item; };
        std::deque<SentAudioChunk> sentAudioTail;
        static constexpr size_t kMaxSentTailChunks = 24;

        auto recordSentAudioMs = [&](uint64_t addMs) {
            totalAudioSentMs += addMs;
            totalAudioSentMs_.store(totalAudioSentMs, std::memory_order_release);
        };
        auto computeSessionTokens = [&]() -> uint64_t {
            const uint64_t serverCum = sessionCumTokens_.load(std::memory_order_acquire);
            const uint64_t openIntTok = openInterimEstTokens_.load(std::memory_order_acquire);
            if (serverCum == 0) return setupVocabTokens + (totalAudioSentMs / kGeminiLiveAudioMsPerToken) + openIntTok;
            const uint64_t anchorMs = audioSentAtLastUsageMs_.load(std::memory_order_acquire);
            const uint64_t unfinalizedMs = (totalAudioSentMs > anchorMs) ? (totalAudioSentMs - anchorMs) : 0ULL;
            return serverCum + (unfinalizedMs / kGeminiLiveAudioMsPerToken) + openIntTok;
        };
        auto initActiveSocketMetrics = [&]() {
            manualVadActive_.store(activeManualActivity, std::memory_order_release);
            resetPerConnectionParserState();
            sessionStartMs = lastActivityMs = platform::monotonicMs();
            totalAudioSentMs = activeAudioSinceServerRxMs = quietPostVadAudioMs = 0;
            audibleSinceTranscriptMs = unfinalizedVoicedAudioMs = manualTurnAudioMs = 0;
            manualCloseSentMs = manualCloseAckMs = nextStandbyRetryMs = 0;
            autoVadQuietGapChunks = 0;
            manualActivityOpen = hasUncommittedAudio = stallPokeSent = hadTranscriptSinceTrueFinal = false;
            setupVocabTokens = (wireMode == GeminiLiveWireMode::DedicatedTranscribe && preferredTier == 0)
                ? estimateCaptionUtf8Tokens(activePromptHint) : 0ULL;
            seenServerRxSeq = serverRxSeq_.load(std::memory_order_acquire);
            seenTranscriptSeq = serverTranscriptRxSeq_.load(std::memory_order_acquire);
            seenTrueFinalSeq = serverTrueFinalSeq_.load(std::memory_order_acquire);
            seenDiscardSeq = turnDiscardedSeq_.load(std::memory_order_acquire);
            lastAudibleFinalSeq = serverFinalSeq_.load(std::memory_order_acquire);
            uncommittedReplayBuf.clear();
            sentAudioTail.clear();
        };
        connected_.store(true, std::memory_order_release);
        initActiveSocketMetrics();
        stripStalePostTurnSilenceOnPromotion(activeManualActivity);

        auto countTrailingQuietChunks = [&]() -> size_t {
            size_t q = 0;
            for (auto it = sentAudioTail.rbegin(); it != sentAudioTail.rend() && !it->item.hasVoice; ++it) ++q;
            return q;
        };
        auto collectPostVadEndReplay = [&](uint64_t endOffMs) -> std::deque<OutboundItem> {
            std::deque<OutboundItem> out;
            if (sentAudioTail.empty() || totalAudioSentMs + 160ULL < endOffMs || totalAudioSentMs > endOffMs + 1500ULL) return out;
            size_t firstPostIdx = sentAudioTail.size();
            bool anyPostVoiced = false;
            for (size_t i = 0; i < sentAudioTail.size(); ++i) {
                if (sentAudioTail[i].endAudioMs > endOffMs) {
                    if (firstPostIdx == sentAudioTail.size()) firstPostIdx = i;
                    if (sentAudioTail[i].item.isAudible && sentAudioTail[i].item.hasVoice) anyPostVoiced = true;
                }
            }
            size_t startIdx = firstPostIdx;
            const bool boundaryVoiced = (firstPostIdx == sentAudioTail.size()) ||
                (sentAudioTail[firstPostIdx].item.isAudible && sentAudioTail[firstPostIdx].item.hasVoice);
            if (boundaryVoiced && firstPostIdx > 0) {
                size_t cand = firstPostIdx; bool confirmedPause = false;
                while (cand > 0) {
                    const auto& prev = sentAudioTail[cand - 1u];
                    if (!prev.item.isAudible || !prev.item.hasVoice) { confirmedPause = true; break; }
                    if (prev.endAudioMs + 220ULL < endOffMs) break;
                    --cand;
                }
                if (confirmedPause && cand < firstPostIdx) { startIdx = cand; anyPostVoiced = true; }
            }
            if (!anyPostVoiced || startIdx >= sentAudioTail.size()) return out;
            size_t valleyStart = startIdx, prevVoicedIdx = startIdx;
            while (prevVoicedIdx > 0 && !sentAudioTail[prevVoicedIdx - 1u].item.hasVoice) --prevVoicedIdx;
            const uint64_t safeAfterMs = (prevVoicedIdx > 0) ? (sentAudioTail[prevVoicedIdx - 1u].endAudioMs + 150ULL) : 0ULL;
            while (valleyStart > prevVoicedIdx && (startIdx - valleyStart) < 3u &&
                   sentAudioTail[valleyStart - 1u].endAudioMs > safeAfterMs) --valleyStart;
            for (size_t i = valleyStart; i < sentAudioTail.size(); ++i) out.push_back(sentAudioTail[i].item);
            return out;
        };
        StandbyWarm standby;
        auto markManualTurnClosed = [&]() {
            manualActivityOpen = false; manualTurnAudioMs = 0; manualCloseAckMs = 0;
            manualCloseSentMs = platform::monotonicMs();
            manualCloseVadSeq = serverVadEndSeq_.load(std::memory_order_acquire);
            manualCloseFinalSeq = serverFinalSeq_.load(std::memory_order_acquire);
        };

        auto sendManualActivityEnd = [&](const char* traceTag, const char* tracePayload) -> bool {
            std::string endErr;
            const std::string body = buildGeminiLiveActivityEndJson();
            if (!activeWs->sendText(body, endErr)) return false;
            if (cbs_.onWireTrace) cbs_.onWireTrace(traceTag, tracePayload ? tracePayload : body.c_str());
            noteClientActivityBoundary(false);
            markManualTurnClosed();
            return true;
        };
        auto drainGeminiUncommittedBeforeClose = [&](uint64_t maxWaitMs) {
            if ((!hasUncommittedAudio && !hasActiveUnfinalizedTurn(wireMode)) || !isGeminiRealtimeKind(cfg_.kind) ||
                (activeManualActivity && !manualActivityOpen)) return;
            const uint64_t preSeq = serverFinalSeq_.load(std::memory_order_acquire);
            const uint64_t preVadSeq = serverVadEndSeq_.load(std::memory_order_acquire);
            const uint64_t preRx = lastServerRxMs_.load(std::memory_order_acquire);
            std::string flushErr;
            const bool useActEnd = activeManualActivity && wireMode == GeminiLiveWireMode::DedicatedTranscribe;
            if (activeWs->sendText(useActEnd ? buildGeminiLiveActivityEndJson() : buildGeminiLiveAudioStreamEndJson(), flushErr)) {
                if (useActEnd) { manualActivityOpen = false; manualTurnAudioMs = 0; }
                const uint64_t waitEnd = platform::monotonicMs() + maxWaitMs;
                while (!stopRequested_.load(std::memory_order_acquire) && !paused_.load(std::memory_order_acquire) &&
                       !activeState->wakeLoop.load(std::memory_order_acquire) &&
                       serverFinalSeq_.load(std::memory_order_acquire) == preSeq && platform::monotonicMs() < waitEnd) {
                    if (wireMode == GeminiLiveWireMode::LiveTranslate) {
                        const uint64_t curRxNow = lastServerRxMs_.load(std::memory_order_acquire);
                        if (curRxNow > preRx && platform::monotonicMs() >= curRxNow + 300ULL) break;
                    }
                    platform::sleepMs(20);
                }
                if (!useActEnd && wireMode == GeminiLiveWireMode::DedicatedTranscribe &&
                    serverFinalSeq_.load(std::memory_order_acquire) != preSeq) {
                    const uint64_t vadWaitEnd = platform::monotonicMs() + 80ULL;
                    while (serverVadEndSeq_.load(std::memory_order_acquire) == preVadSeq && platform::monotonicMs() < vadWaitEnd) platform::sleepMs(15);
                    if (serverVadEndSeq_.load(std::memory_order_acquire) == preVadSeq) {
                        hasVadEndAudioOffset_.store(false, std::memory_order_release);
                        hasVadEndSnapshot_.store(false, std::memory_order_release);
                    }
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
            standby.thr = std::thread([this, &standby, &connectTierWithOptionalHandle, tierSnap, targetManualVad, resumeHandle]() {
                std::string err;
                bool perm = false;
                bool ok = connectTierWithOptionalHandle(*standby.ws, standby.connState, tierSnap, resumeHandle, targetManualVad,
                                                        standby.modelName, standby.wireMode, standby.useManualCommit, err, perm);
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
                notifyLoopWake();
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

            const bool oldAutoDed = !activeManualActivity && (wireMode == GeminiLiveWireMode::DedicatedTranscribe);
            const bool isRmsPauseRollover = (reasonTag == "rms-pause-rollover");
            std::deque<OutboundItem> rmsValleyReplay;
            if (isRmsPauseRollover && oldAutoDed && !standby.appliedManualActivity) {
                const size_t q = std::min<size_t>(3u, countTrailingQuietChunks());
                for (size_t i = sentAudioTail.size() - q; i < sentAudioTail.size(); ++i) rmsValleyReplay.push_back(sentAudioTail[i].item);
            }
            const bool snapValid = hasVadEndSnapshot_.load(std::memory_order_acquire) &&
                totalAudioSentMs <= lastVadEndSnapshotMs_.load(std::memory_order_acquire) + 1500ULL;
            const bool canSkipDrainBeforeSwap = oldAutoDed && !standby.appliedManualActivity &&
                reasonTag != "manual-vad-failover" && !isRmsPauseRollover && !hasActiveUnfinalizedTurn(wireMode) &&
                !serverInActivity_.load(std::memory_order_acquire) && snapValid;
            if (flushOldBeforeSwap && !canSkipDrainBeforeSwap) {
                if (activeState->bailianInferenceTask) drainBailianInferenceBeforeClose(*activeWs, activeState, wireMode, 450ULL);
                else drainGeminiUncommittedBeforeClose((reasonTag == "goaway" && !hearingSpeech_.load(std::memory_order_acquire))
                    ? 400ULL : ((wireMode == GeminiLiveWireMode::LiveTranslate) ? 900ULL : 1500ULL));
            } else if (activeState->bailianInferenceTask) drainBailianInferenceBeforeClose(*activeWs, activeState, wireMode, 0ULL);

            activeState->routingActive.store(false, std::memory_order_release);
            activeWs->close();
            std::deque<OutboundItem> postOffsetReplay;
            if (!rmsValleyReplay.empty()) postOffsetReplay = std::move(rmsValleyReplay);
            else if (oldAutoDed && !standby.appliedManualActivity && reasonTag != "manual-vad-failover" &&
                     hasVadEndSnapshot_.load(std::memory_order_acquire) &&
                     totalAudioSentMs <= lastVadEndSnapshotMs_.load(std::memory_order_acquire) + 1500ULL) {
                postOffsetReplay = collectPostVadEndReplay(lastVadEndSnapshotMs_.load(std::memory_order_acquire));
            }
            sentAudioTail.clear();
            const bool hadOpenTurnBeforeSwap = hasActiveUnfinalizedTurn(wireMode);
            if (!paused_.load(std::memory_order_acquire)) flushConnectionTurns(wireMode);
            if (hadOpenTurnBeforeSwap && cbs_.onSessionBoundary && !stopRequested_.load(std::memory_order_acquire) &&
                !paused_.load(std::memory_order_acquire)) cbs_.onSessionBoundary();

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
            standby.clearMeta();
            {
                std::lock_guard<std::mutex> clk(connMu_);
                activeConn_ = activeState;
                standbyConn_.reset();
                savedResumptionHandle_.clear();
            }
            { std::lock_guard<std::mutex> mlk(metaMu_); activeModelName_ = modelName; }
            initActiveSocketMetrics();
            const size_t replayCount = postOffsetReplay.size();
            if (!postOffsetReplay.empty()) prependQueuedAudio(postOffsetReplay);
            else stripStalePostTurnSilenceOnPromotion(activeManualActivity);
            activeState->routingActive.store(true, std::memory_order_release);

            logInfo("RealtimeCaption: seamless fresh rollover [" + modelName + "]" +
                    (activeManualActivity ? " [manual-vad]" : "") + " (" + reasonTag +
                    ", tokens=" + std::to_string(oldTok) + ", streamedAudio=" + std::to_string(oldAudioSec) + "s" +
                    (replayCount > 0 ? (", replayChunks=" + std::to_string(replayCount)) : "") + ")");
            if (cbs_.onWireTrace) cbs_.onWireTrace("PROMOTE", reasonTag + " manual=" + std::to_string(activeManualActivity ? 1 : 0) + " oldTok=" + std::to_string(oldTok) + " oldSec=" + std::to_string(oldAudioSec) + " replay=" + std::to_string(replayCount));
            return true;
        };

        while (!stopRequested_.load(std::memory_order_acquire) &&
               !paused_.load(std::memory_order_acquire) &&
               activeState->routingActive.load(std::memory_order_acquire)) {
            const uint64_t curRxSeq = serverRxSeq_.load(std::memory_order_acquire);
            if (curRxSeq != seenServerRxSeq) {
                seenServerRxSeq = curRxSeq;
                activeAudioSinceServerRxMs = quietPostVadAudioMs = 0;
                const bool isAutoDed = !activeManualActivity && (wireMode == GeminiLiveWireMode::DedicatedTranscribe);
                const uint64_t postVadStallMs = (!customStallCfg && isAutoDed) ? 11500ULL : (stallWatchdogMs * 2ULL);
                if (!isAutoDed || audibleSinceTranscriptMs < (postVadStallMs * 2ULL) / 3ULL) {
                    stallPokeSent = false;
                }
            }
            const uint64_t curDiscardSeq = turnDiscardedSeq_.load(std::memory_order_acquire);
            const uint64_t curTrueFinalSeq = serverTrueFinalSeq_.load(std::memory_order_acquire);
            const bool gotNewTrueFinal = (curTrueFinalSeq != seenTrueFinalSeq);
            if (curDiscardSeq != seenDiscardSeq || gotNewTrueFinal) {
                seenDiscardSeq = curDiscardSeq;
                seenTrueFinalSeq = curTrueFinalSeq;
                unfinalizedVoicedAudioMs = 0;
                hadTranscriptSinceTrueFinal = false;
            }
            const uint64_t curTransSeq = serverTranscriptRxSeq_.load(std::memory_order_acquire);
            if (curTransSeq != seenTranscriptSeq) {
                seenTranscriptSeq = curTransSeq;
                if (!gotNewTrueFinal) hadTranscriptSinceTrueFinal = true;
                audibleSinceTranscriptMs = 0;
                uncommittedReplayBuf.clear();
                stallPokeSent = false;
                consecutiveEmptyProbes = 0;
                if (!activeManualActivity) {
                    everGotAutoVadTranscript = true;
                    manualFailoverCooldownUntilMs = 0;
                }
            }
            if (serverFinalSeq_.load(std::memory_order_acquire) != lastAudibleFinalSeq) {
                lastAudibleFinalSeq = serverFinalSeq_.load(std::memory_order_acquire);
                const bool postOffsetVoiced = !activeManualActivity &&
                    (wireMode == GeminiLiveWireMode::DedicatedTranscribe) &&
                    hasVadEndAudioOffset_.load(std::memory_order_acquire) &&
                    !collectPostVadEndReplay(lastVadEndAudioOffsetMs_.load(std::memory_order_acquire)).empty();
                if (!postOffsetVoiced && !hasActiveUnfinalizedTurn(wireMode)) hasUncommittedAudio = false;
            }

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
            if (peerClosed) exitReason = ExitReason::PeerDisconnect;

            if (exitReason == ExitReason::None && isGeminiRealtimeKind(cfg_.kind)) {
                const bool isAutoDed = !activeManualActivity && (wireMode == GeminiLiveWireMode::DedicatedTranscribe);
                const bool inServerSpeech = isAutoDed && serverInActivity_.load(std::memory_order_acquire);
                const bool bridgedTurnActive = isAutoDed && !customStallCfg && hadTranscriptSinceTrueFinal;
                const bool failoverCooling = isAutoDed && !customStallCfg && (now < manualFailoverCooldownUntilMs);
                const bool allowDeafAutoVadFailover = isAutoDed && (customStallCfg || !everGotAutoVadTranscript);
                const uint64_t effStallMs = activeManualActivity ? std::max<uint64_t>(stallWatchdogMs * 3ULL, 30000ULL)
                    : ((!customStallCfg && isAutoDed) ? 11500ULL : stallWatchdogMs);
                const uint64_t effPokeMs = activeManualActivity ? ((effStallMs * 2ULL) / 3ULL)
                    : ((!customStallCfg && isAutoDed) ? 7500ULL : stallPokeMs);
                const uint64_t postVadStallMs = (!customStallCfg && isAutoDed) ? 11500ULL : (stallWatchdogMs * 2ULL);
                const uint64_t postVadPokeMs = (postVadStallMs * 2ULL) / 3ULL;
                const uint64_t textBlindLimitMs = postVadStallMs + 600ULL;

                const bool nonAutoPoke = !isAutoDed &&
                    ((activeAudioSinceServerRxMs >= effPokeMs) || (!activeManualActivity && quietPostVadAudioMs >= postVadPokeMs));
                const bool autoDeafPoke = allowDeafAutoVadFailover && !failoverCooling && !bridgedTurnActive &&
                    ((activeAudioSinceServerRxMs >= effPokeMs) ||
                     (!inServerSpeech && (quietPostVadAudioMs >= postVadPokeMs || audibleSinceTranscriptMs >= postVadPokeMs)));
                const bool wantManualFailoverPrewarm = autoDeafPoke;
                if (wantManualFailoverPrewarm) {
                    if (standby.started && !standby.appliedManualActivity) standby.reset(connMu_, standbyConn_);
                    if (!standby.started && now >= nextStandbyRetryMs) startStandbyPrewarm(true, false);
                }
                if ((nonAutoPoke || autoDeafPoke) && !stallPokeSent) {
                    const bool useManualEnd = activeManualActivity && wireMode == GeminiLiveWireMode::DedicatedTranscribe;
                    if (!useManualEnd || manualActivityOpen) {
                        std::string pokeErr;
                        const std::string pokeFrame = buildGeminiLiveAudioStreamEndJson();
                        const bool sentOk = useManualEnd ? sendManualActivityEnd("TX_POKE", nullptr)
                                                         : activeWs->sendText(pokeFrame, pokeErr);
                        if (sentOk) {
                            if (!useManualEnd) {
                                if (cbs_.onWireTrace) cbs_.onWireTrace("TX_POKE", pokeFrame);
                                if (wireMode == GeminiLiveWireMode::DedicatedTranscribe) noteClientActivityBoundary(false);
                            }
                            stallPokeSent = true;
                            logInfo(std::string("RealtimeCaption: nudging quiet server turn with ") +
                                    (useManualEnd ? "activityEnd" : "audioStreamEnd") + " after " +
                                    std::to_string(std::max({ activeAudioSinceServerRxMs, quietPostVadAudioMs, audibleSinceTranscriptMs })) + "ms audio");
                        }
                    }
                }
                const bool nonAutoStall = !isAutoDed &&
                    ((activeAudioSinceServerRxMs >= effStallMs) || (!activeManualActivity && quietPostVadAudioMs >= postVadStallMs));
                const bool autoDeafStall = allowDeafAutoVadFailover && !failoverCooling && !bridgedTurnActive &&
                    ((activeAudioSinceServerRxMs >= effStallMs) ||
                     (!inServerSpeech && (quietPostVadAudioMs >= postVadStallMs || audibleSinceTranscriptMs >= textBlindLimitMs)));
                const bool autoWedgedInSpeech = isAutoDed && !allowDeafAutoVadFailover && !bridgedTurnActive &&
                                                inServerSpeech && (activeAudioSinceServerRxMs >= 20000ULL);
                if (nonAutoStall || autoDeafStall || autoWedgedInSpeech) {
                    const uint64_t silentMs = std::max({ activeAudioSinceServerRxMs, quietPostVadAudioMs, audibleSinceTranscriptMs });
                    const bool upgradeToManual = autoDeafStall;
                    if (upgradeToManual) useManualActivity = true;
                    logWarn(upgradeToManual
                        ? ("RealtimeCaption: server auto-VAD quiet across continuous BGM (" + std::to_string(silentMs) + "ms); switching to manual activity mode")
                        : ("RealtimeCaption: server transcription stall (" + std::to_string(silentMs) + "ms active audio); resetting fresh session"));
                    std::deque<OutboundItem> rescueAudio;
                    if (upgradeToManual && !uncommittedReplayBuf.empty()) rescueAudio = std::move(uncommittedReplayBuf);
                    if (standby.started && standby.appliedManualActivity == useManualActivity &&
                        !standby.finished.load(std::memory_order_acquire) && standby.thr.joinable()) {
                        standby.thr.join();
                    }
                    if (standby.appliedManualActivity == useManualActivity &&
                        promoteReadyStandby(false, upgradeToManual ? "manual-vad-failover" : "stall-recovery")) {
                        prependQueuedAudio(rescueAudio);
                        continue;
                    }
                    prependQueuedAudio(rescueAudio);
                    exitReason = ExitReason::StallReconnect;
                }

                if (exitReason == ExitReason::None) {
                    const uint64_t sessionTokens = computeSessionTokens();
                    const bool isLiveTrans = (wireMode == GeminiLiveWireMode::LiveTranslate);
                    static constexpr uint64_t kLiveTransSoftWallMs = 3000000ULL;
                    static constexpr uint64_t kLiveTransHardWallMs = 3240000ULL;
                    const bool turnOpenNow = hasActiveUnfinalizedTurn(wireMode) || inServerSpeech || hadTranscriptSinceTrueFinal;
                    const uint64_t frozenOpenTurnMs = turnOpenNow ? audibleSinceTranscriptMs : 0ULL;

                    const uint32_t aeNoFin = spokenAeWithoutFinalStreak_.load(std::memory_order_acquire);
                    const bool gotFinOnSock = everGotTrueFinalOnSocket_.load(std::memory_order_acquire);
                    const bool needZombiePrewarm = isAutoDed && !customStallCfg && ((!gotFinOnSock && aeNoFin >= 1u) || aeNoFin >= 2u);
                    const bool needZombieRollover = isAutoDed && !customStallCfg && ((!gotFinOnSock && aeNoFin >= 2u) || aeNoFin >= 3u);
                    const bool needTokenPrewarm = (wireMode == GeminiLiveWireMode::DedicatedTranscribe) && (sessionTokens >= prewarmFreshRolloverTokens);
                    const bool needTokenRollover = (wireMode == GeminiLiveWireMode::DedicatedTranscribe) && (sessionTokens >= softFreshRolloverTokens);
                    const bool needBridgePrewarm = isAutoDed && !customStallCfg && (frozenOpenTurnMs >= 20000ULL);
                    const bool needTurnBridgeRollover = isAutoDed && !customStallCfg && (frozenOpenTurnMs >= 24000ULL);
                    const bool needWallOrGoAway = goAway || (isLiveTrans && now >= sessionStartMs + kLiveTransSoftWallMs);
                    const bool mustRollover = needTokenRollover || needZombieRollover || needTurnBridgeRollover || needWallOrGoAway;

                    const uint32_t emptyStreak = manualEmptyTurnStreak_.load(std::memory_order_acquire);
                    bool needAutoVadRevert = activeManualActivity && (emptyStreak >= 2u || (emptyStreak >= 1u && seenTranscriptSeq == 0));
                    if (activeManualActivity && !needAutoVadRevert) {
                        std::lock_guard<std::mutex> alk(audioMu_);
                        needAutoVadRevert = !streamAwake_ && silentChunksSinceVoice_ >= 15u && noiseFloorRms_ < 0.0025f;
                    }
                    const bool emptyProbeRevert = needAutoVadRevert && seenTranscriptSeq == 0 && emptyStreak >= 1u;

                    bool needContextRefresh = false;
                    std::string latestHintSnap;
                    std::vector<std::string> latestLangsSnap;
                    uint64_t latestPromptSeq = activePromptSeq;
                    if (!mustRollover && preferredTier == 0) {
                        const bool nearFreshRollover = !explicitFastVocabCfg &&
                            (wireMode == GeminiLiveWireMode::DedicatedTranscribe) &&
                            (sessionTokens * 10ULL >= softFreshRolloverTokens * 6ULL);
                        needContextRefresh = evaluateContextRefreshNeed(
                            isLiveTrans, nearFreshRollover, sessionStartMs, vocabRefreshMinAgeMs, now,
                            activePromptSeq, activePromptHint, activeGlossaryHint, activeLanguageCodes,
                            latestPromptSeq, latestHintSnap, latestLangsSnap);
                    }

                    const bool wantStandby = mustRollover || needTokenPrewarm || needZombiePrewarm || needBridgePrewarm || needContextRefresh || needAutoVadRevert;
                    if (!wantManualFailoverPrewarm && wantStandby) {
                        const bool standbyManual = activeManualActivity && !needAutoVadRevert;
                        if (standby.started && standby.finished.load(std::memory_order_acquire)) {
                            const bool modeMismatch = (standby.appliedManualActivity != standbyManual);
                            const bool idleExpired = standby.ok && (standby.readyAtMs > 0 && now >= standby.readyAtMs + 40000ULL);
                            const bool outdatedCtxOnly = standby.ok && !mustRollover && !needAutoVadRevert && needContextRefresh &&
                                                         (standby.appliedPromptSeq != latestPromptSeq) &&
                                                         ((standby.appliedLanguageCodes != latestLangsSnap) ||
                                                          isSignificantRealtimeVocabUpdate(standby.appliedPromptHint, latestHintSnap));
                            if (modeMismatch || idleExpired || outdatedCtxOnly) {
                                standby.reset(connMu_, standbyConn_);
                                if (!modeMismatch) nextStandbyRetryMs = (mustRollover || needAutoVadRevert) ? (now + 400ULL) : (now + 2000ULL);
                            }
                        }
                        if (!standby.started && now >= nextStandbyRetryMs) {
                            startStandbyPrewarm(standbyManual, goAway);
                        } else if ((mustRollover || needContextRefresh || needAutoVadRevert) &&
                                   standby.started && standby.finished.load(std::memory_order_acquire)) {
                            standby.wakeOnce.store(false, std::memory_order_release);
                            if (standby.ok) {
                                const bool audioQuiet = !hearingSpeech_.load(std::memory_order_acquire);
                                const uint32_t quietChunks = silentAudioChunks_.load(std::memory_order_acquire);
                                const bool serverSpeaking = !activeManualActivity && serverInActivity_.load(std::memory_order_acquire);
                                const bool turnOpen = hasActiveUnfinalizedTurn(wireMode) || serverSpeaking;
                                const uint64_t vadEndOffMs = lastVadEndSnapshotMs_.load(std::memory_order_acquire);
                                const bool freshVadEnd = isAutoDed &&
                                    hasVadEndSnapshot_.load(std::memory_order_acquire) && (totalAudioSentMs <= vadEndOffMs + 1500ULL);
                                const bool autoBoundaryReady = !turnOpen && (!hasUncommittedAudio || freshVadEnd);
                                const bool tailAtUnvoicedPause = sentAudioTail.empty() || !sentAudioTail.back().item.hasVoice;
                                const size_t quietTailChunks = countTrailingQuietChunks();
                                const bool rmsPauseRolloverReady = isAutoDed && needTokenRollover && turnOpen &&
                                    softFreshRolloverTokens >= 1000ULL &&
                                    sessionTokens >= softFreshRolloverTokens + 200ULL &&
                                    quietTailChunks >= (sessionTokens >= 3200ULL ? 3u : 4u);
                                const bool autoUnfinalizedPauseReady = isAutoDed && !serverSpeaking &&
                                    (audioQuiet || (freshVadEnd && tailAtUnvoicedPause && collectPostVadEndReplay(vadEndOffMs).empty()));
                                const bool bridgePauseReady = needTurnBridgeRollover && !serverSpeaking &&
                                    (audioQuiet || tailAtUnvoicedPause || (freshVadEnd && collectPostVadEndReplay(vadEndOffMs).empty()));
                                const bool cleanSpot = goAway
                                    ? (audioQuiet || autoBoundaryReady || autoUnfinalizedPauseReady)
                                    : ((mustRollover || needAutoVadRevert)
                                        ? (autoBoundaryReady || rmsPauseRolloverReady || bridgePauseReady ||
                                           (needZombieRollover && !serverSpeaking) ||
                                           (mustRollover && autoUnfinalizedPauseReady) ||
                                           (!turnOpen && (audioQuiet || (activeManualActivity && !manualActivityOpen))) || emptyProbeRevert)
                                        : (!turnOpen && (!hasUncommittedAudio || (audioQuiet && quietChunks >= ctxSwapMinSilentChunks))));
                                const bool hardCeiling = (needTokenRollover && sessionTokens >= hardFreshRolloverTokens) ||
                                                         (needTurnBridgeRollover && frozenOpenTurnMs >= 32000ULL) ||
                                                         (isLiveTrans && now >= sessionStartMs + kLiveTransHardWallMs) ||
                                                         (goAway && standby.readyAtMs > 0 && now >= standby.readyAtMs + 4000ULL);
                                if (cleanSpot || hardCeiling) {
                                    const char* tag = goAway ? "goaway"
                                        : (needZombieRollover ? "finalizer-recovery"
                                            : (rmsPauseRolloverReady && !autoBoundaryReady ? "rms-pause-rollover"
                                                : (needTokenRollover ? "fresh-window"
                                                    : (needTurnBridgeRollover ? "turn-bridge-rollover"
                                                        : (needWallOrGoAway ? "wall-clock"
                                                            : (needAutoVadRevert ? "auto-vad-revert" : "context-refresh"))))));
                                    if (promoteReadyStandby(!emptyProbeRevert && !needZombieRollover, tag)) {
                                        if (emptyProbeRevert) {
                                            ++consecutiveEmptyProbes;
                                            const uint64_t cdMs = (consecutiveEmptyProbes == 1u) ? 15000ULL
                                                : ((consecutiveEmptyProbes == 2u) ? 45000ULL : 90000ULL);
                                            manualFailoverCooldownUntilMs = platform::monotonicMs() + cdMs;
                                        }
                                        continue;
                                    }
                                    nextStandbyRetryMs = now + 6000ULL;
                                }
                            } else {
                                standby.reset(connMu_, standbyConn_);
                                nextStandbyRetryMs = now + 8000ULL;
                            }
                        }
                    } else if (standby.started && standby.finished.load(std::memory_order_acquire) &&
                               !(wantManualFailoverPrewarm && standby.appliedManualActivity && !activeManualActivity)) {
                        standby.reset(connMu_, standbyConn_);
                    }

                    const bool standbyDoneFailed = standby.finished.load(std::memory_order_acquire) && !standby.ok;
                    const bool breachHard = (needTokenRollover && sessionTokens >= hardFreshRolloverTokens &&
                                             (!standby.started || standbyDoneFailed || sessionTokens >= hardFreshRolloverTokens + 150ULL)) ||
                                            (needTurnBridgeRollover && frozenOpenTurnMs >= 34000ULL &&
                                             (!standby.started || standbyDoneFailed || frozenOpenTurnMs >= 38000ULL)) ||
                                            (isLiveTrans && now >= sessionStartMs + kLiveTransHardWallMs) ||
                                            (goAway && !hearingSpeech_.load(std::memory_order_acquire) && standbyDoneFailed);
                    if (breachHard) {
                        logInfo("RealtimeCaption: proactive rollover at hard ceiling (tokens=" + std::to_string(sessionTokens) + ")");
                        if (needAutoVadRevert) useManualActivity = false;
                        exitReason = ExitReason::PlannedRollover;
                    }
                }
            }

            if (exitReason == ExitReason::None && isBailianRealtimeKind(cfg_.kind) && activeAudioSinceServerRxMs >= 20000ULL) {
                logWarn("RealtimeCaption [Bailian]: server silent across " + std::to_string(activeAudioSinceServerRxMs) + "ms active audio; reconnecting");
                exitReason = ExitReason::StallReconnect;
            }
            const bool bailianRolloverCtx = (cfg_.kind == RealtimeStreamKind::BailianLiveTranslate);
            if (exitReason == ExitReason::None && bailianRolloverCtx) {
                std::string latestHintSnap; std::vector<std::string> latestLangsSnap; uint64_t latestPromptSeq = activePromptSeq;
                const bool needCtx = (preferredTier == 0) && evaluateContextRefreshNeed(
                    wireMode == GeminiLiveWireMode::LiveTranslate, false, sessionStartMs, vocabRefreshMinAgeMs, now,
                    activePromptSeq, activePromptHint, activeGlossaryHint, activeLanguageCodes,
                    latestPromptSeq, latestHintSnap, latestLangsSnap);
                if (needCtx) {
                    const bool cleanPause = !hasActiveUnfinalizedTurn(wireMode) && !oaiServerInSpeech_.load(std::memory_order_acquire) &&
                        (!hasUncommittedAudio || (!hearingSpeech_.load(std::memory_order_acquire) &&
                                                  silentAudioChunks_.load(std::memory_order_acquire) >= ctxSwapMinSilentChunks));
                    if (standby.started && standby.finished.load(std::memory_order_acquire)) {
                        const bool staleCtx = standby.ok && standby.appliedPromptSeq != latestPromptSeq &&
                            (standby.appliedLanguageCodes != latestLangsSnap ||
                             isSignificantRealtimeVocabUpdate(standby.appliedPromptHint, latestHintSnap));
                        if ((standby.ok && standby.readyAtMs > 0 && now >= standby.readyAtMs + 10000ULL) || staleCtx) {
                            standby.reset(connMu_, standbyConn_); nextStandbyRetryMs = now + 2000ULL;
                        }
                    }
                    if (!standby.started && cleanPause && now >= nextStandbyRetryMs) startStandbyPrewarm(false, false);
                    else if (standby.started && standby.finished.load(std::memory_order_acquire)) {
                        standby.wakeOnce.store(false, std::memory_order_release);
                        if (standby.ok && cleanPause) {
                            if (promoteReadyStandby(true, "context-refresh")) continue;
                            nextStandbyRetryMs = now + 6000ULL;
                        } else if (!standby.ok) { standby.reset(connMu_, standbyConn_); nextStandbyRetryMs = now + 8000ULL; }
                    }
                } else if (standby.started && standby.finished.load(std::memory_order_acquire)) standby.reset(connMu_, standbyConn_);
            }

            if (exitReason == ExitReason::None && activeManualActivity && manualActivityOpen && now >= lastActivityMs + 900ULL) {
                bool qEmpty = false;
                { std::lock_guard<std::mutex> qlk(queueMu_); qEmpty = sendQueue_.empty(); }
                if (qEmpty && sendManualActivityEnd("TX_IDLE_END", "activityEnd_900ms")) lastActivityMs = now;
            }

            if (exitReason == ExitReason::None && !hearingSpeech_.load(std::memory_order_acquire) &&
                now >= lastActivityMs + idleSleepLimitMs) {
                std::lock_guard<std::mutex> qlk(queueMu_);
                if (sendQueue_.empty()) { exitReason = ExitReason::IdleSleep; useManualActivity = false; }
            }

            if (wireMode == GeminiLiveWireMode::LiveTranslate) flushLiveTranslateAccumIfNeeded(false);
            else if (!isGeminiRealtimeKind(cfg_.kind)) flushOpenAiPendingItems(false);

            if (exitReason != ExitReason::None) break;

            OutboundItem item;
            bool hasItem = false;
            const uint64_t protoDeadlineMs = nextProtocolFlushDeadlineMs(wireMode);
            const uint64_t waitNowMs = platform::monotonicMs();
            uint64_t nextDeadlineMs = UINT64_MAX;
            auto armDeadline = [&](uint64_t candMs) {
                if (candMs != 0 && candMs < nextDeadlineMs) nextDeadlineMs = candMs;
            };
            if (protoDeadlineMs != 0) armDeadline(protoDeadlineMs);
            if (!hearingSpeech_.load(std::memory_order_acquire)) armDeadline(lastActivityMs + idleSleepLimitMs);
            if (activeManualActivity && manualActivityOpen) armDeadline(lastActivityMs + 900ULL);
            if (isGeminiRealtimeKind(cfg_.kind) || bailianRolloverCtx) {
                if (!standby.started && nextStandbyRetryMs > waitNowMs) armDeadline(nextStandbyRetryMs);
                if (standby.started && standby.finished.load(std::memory_order_acquire) &&
                    standby.ok && standby.readyAtMs > 0) {
                    armDeadline(standby.readyAtMs + (bailianRolloverCtx ? 10000ULL : 40000ULL));
                    if (goAway) armDeadline(standby.readyAtMs + 4000ULL);
                }
                if (preferredTier == 0 && promptHintSeq_.load(std::memory_order_acquire) != activePromptSeq &&
                    waitNowMs < sessionStartMs + vocabRefreshMinAgeMs) {
                    armDeadline(sessionStartMs + vocabRefreshMinAgeMs);
                }
                if (isGeminiRealtimeKind(cfg_.kind) && wireMode == GeminiLiveWireMode::LiveTranslate) {
                    const uint64_t softWall = sessionStartMs + 3000000ULL;
                    const uint64_t hardWall = sessionStartMs + 3240000ULL;
                    armDeadline(waitNowMs < softWall ? softWall : hardWall);
                }
            }
            {
                std::unique_lock<std::mutex> qlk(queueMu_);
                if (sendQueue_.empty()) {
                    auto pred = [&]() {
                        return stopRequested_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire) ||
                               !sendQueue_.empty() || innerWake_ ||
                               activeState->wakeLoop.load(std::memory_order_acquire) ||
                               standby.wakeOnce.load(std::memory_order_acquire);
                    };
                    if (nextDeadlineMs == UINT64_MAX) queueCv_.wait(qlk, pred);
                    else if (nextDeadlineMs > waitNowMs) {
                        const uint64_t waitSpanMs = std::min<uint64_t>(nextDeadlineMs - waitNowMs, 60000ULL);
                        queueCv_.wait_until(qlk, std::chrono::steady_clock::now() + std::chrono::milliseconds(waitSpanMs), pred);
                    }
                }
                innerWake_ = false;
                activeState->wakeLoop.store(false, std::memory_order_release);
                if (!sendQueue_.empty()) { item = std::move(sendQueue_.front()); sendQueue_.pop_front(); hasItem = true; }
            }
            if (!hasItem) continue;

            if (isBailianRealtimeKind(cfg_.kind)) {
                if (!sendBailianOutboundItem(*activeWs, activeState, item, wireMode, modelName,
                                             useManualCommit, oaiUncommittedSamples16k)) {
                    exitReason = ExitReason::SendFailed;
                    break;
                }
            } else {
                std::string frameJson;
                if (item.kind == OutboundItem::Kind::AudioPcm16k) {
                    if (item.pcm.empty()) continue;
                    if (isGeminiRealtimeKind(cfg_.kind)) {
                        if (activeManualActivity && wireMode == GeminiLiveWireMode::DedicatedTranscribe && !manualActivityOpen) {
                            if (manualCloseSentMs > 0) {
                                const uint64_t nowSend = platform::monotonicMs();
                                const bool gotFinal = (serverFinalSeq_.load(std::memory_order_acquire) != manualCloseFinalSeq);
                                const bool gotVadEnd = (serverVadEndSeq_.load(std::memory_order_acquire) != manualCloseVadSeq);
                                if (manualCloseAckMs == 0 && (gotFinal || gotVadEnd)) manualCloseAckMs = nowSend;
                                const bool fastMock = (cfg_.stallWatchdogMs > 0 && cfg_.stallWatchdogMs < 2000ULL);
                                const bool waitingFinal = gotVadEnd && !gotFinal && hasActiveUnfinalizedTurn(wireMode);
                                const uint64_t maxAckWait = fastMock ? 140ULL : (waitingFinal ? 460ULL : 420ULL);
                                const uint64_t ackPad = fastMock ? 30ULL : (gotFinal ? 45ULL : (waitingFinal ? 180ULL : 75ULL));
                                const uint64_t settleUntil = (manualCloseAckMs > 0)
                                    ? std::min(manualCloseAckMs + ackPad, manualCloseSentMs + maxAckWait + 60ULL)
                                    : (manualCloseSentMs + maxAckWait);
                                if (nowSend < settleUntil) {
                                    const uint64_t settleMs = std::min<uint64_t>(settleUntil - nowSend, 460ULL);
                                    std::unique_lock<std::mutex> qlk(queueMu_);
                                    sendQueue_.push_front(std::move(item));
                                    innerWake_ = false;
                                    queueCv_.wait_until(
                                        qlk, std::chrono::steady_clock::now() + std::chrono::milliseconds(settleMs), [&]() {
                                            return stopRequested_.load(std::memory_order_acquire) ||
                                                   paused_.load(std::memory_order_acquire) ||
                                                   serverFinalSeq_.load(std::memory_order_acquire) != manualCloseFinalSeq ||
                                                   serverVadEndSeq_.load(std::memory_order_acquire) != manualCloseVadSeq;
                                        });
                                    innerWake_ = false;
                                    continue;
                                }
                                manualCloseSentMs = manualCloseAckMs = 0;
                            }
                            noteClientActivityBoundary(true);
                            std::string actErr;
                            if (!activeWs->sendText(buildGeminiLiveActivityStartJson(), actErr)) {
                                logWarn("RealtimeCaption: activityStart send failed (" + actErr + "); reconnecting");
                                exitReason = ExitReason::SendFailed;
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
                        frameJson = buildOpenAiRealtimeSetupJson(modelName, !useManualCommit, item.promptHint);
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
                        auto sendRawAppend = [&](const int16_t* s, size_t n) {
                            if (!s || n == 0) return true;
                            std::string err;
                            if (activeWs->sendText(buildOpenAiRealtimeAudioAppendJson(s, n), err)) return true;
                            logWarn("RealtimeCaption: send failed (" + err + "); reconnecting");
                            exitReason = ExitReason::SendFailed;
                            return false;
                        };
                        if (oaiUncommittedSamples16k < kChunkSamples100Ms) {
                            std::vector<int16_t> pad(kChunkSamples100Ms - oaiUncommittedSamples16k, 0);
                            up24k.process(pad.data(), pad.size(), pcm24kBuf);
                            if (!sendRawAppend(pcm24kBuf.data(), pcm24kBuf.size())) break;
                        }
                        up24k.flushTail(pcm24kBuf);
                        if (!sendRawAppend(pcm24kBuf.data(), pcm24kBuf.size())) break;
                        oaiUncommittedSamples16k = 0;
                        oaiServerInSpeech_.store(false, std::memory_order_release);
                        frameJson = buildOpenAiRealtimeAudioCommitJson();
                    }
                }

                std::string sendErr;
                if (!activeWs->sendText(frameJson, sendErr)) {
                    logWarn("RealtimeCaption: send failed (" + sendErr + "); reconnecting");
                    exitReason = ExitReason::SendFailed;
                    break;
                }
                if (cbs_.onWireTrace && item.kind != OutboundItem::Kind::AudioPcm16k) cbs_.onWireTrace("TX_CTRL", frameJson);
            }
            if (item.kind == OutboundItem::Kind::FlushEnd && isGeminiRealtimeKind(cfg_.kind) && wireMode == GeminiLiveWireMode::DedicatedTranscribe) {
                noteClientActivityBoundary(false);
            }
            lastActivityMs = platform::monotonicMs();
            if (item.kind == OutboundItem::Kind::AudioPcm16k) {
                const uint64_t chunkMs = std::max<uint64_t>(20ULL, (item.pcm.size() * 1000ULL) / kCaptionSampleRate);
                recordSentAudioMs(chunkMs);
                if (activeManualActivity && manualActivityOpen) {
                    manualTurnAudioMs += chunkMs;
                    if (manualTurnAudioMs >= 22000ULL) sendManualActivityEnd("TX_MAX22S_END", "activityEnd_22s");
                }
                if (!activeManualActivity && wireMode == GeminiLiveWireMode::DedicatedTranscribe && isGeminiRealtimeKind(cfg_.kind)) {
                    sentAudioTail.push_back(SentAudioChunk{ totalAudioSentMs, OutboundItem{
                        OutboundItem::Kind::AudioPcm16k, item.pcm, {}, item.isAudible, item.hasVoice, item.isPreRoll } });
                    while (sentAudioTail.size() > kMaxSentTailChunks) sentAudioTail.pop_front();
                    const bool inOpenServerTurn = serverInActivity_.load(std::memory_order_acquire) || hasActiveUnfinalizedTurn(wireMode);
                    if (!inOpenServerTurn && !item.isAudible && !item.isPreRoll) {
                        if (++autoVadQuietGapChunks >= 6u) {
                            activeAudioSinceServerRxMs = quietPostVadAudioMs = audibleSinceTranscriptMs = 0;
                            if (!hadTranscriptSinceTrueFinal) unfinalizedVoicedAudioMs = 0;
                            stallPokeSent = false; uncommittedReplayBuf.clear();
                        }
                    } else autoVadQuietGapChunks = 0;
                    if (!uncommittedReplayBuf.empty() || item.isAudible || item.isPreRoll) {
                        uncommittedReplayBuf.push_back(OutboundItem{
                            OutboundItem::Kind::AudioPcm16k, item.pcm, {}, item.isAudible, item.hasVoice, item.isPreRoll });
                        while (uncommittedReplayBuf.size() > kMaxAutoVadReplayChunks) uncommittedReplayBuf.pop_front();
                    }
                }
                if (item.isAudible && (activeManualActivity || item.hasVoice)) {
                    const bool serverQuietBetweenTurns = !activeManualActivity && (wireMode == GeminiLiveWireMode::DedicatedTranscribe) &&
                        sawServerVadEvent_.load(std::memory_order_acquire) && !serverInActivity_.load(std::memory_order_acquire);
                    if (!serverQuietBetweenTurns) activeAudioSinceServerRxMs += chunkMs; else quietPostVadAudioMs += chunkMs;
                    audibleSinceTranscriptMs += chunkMs;
                    unfinalizedVoicedAudioMs += chunkMs;
                    hasUncommittedAudio = true;
                    lastAudibleFinalSeq = serverFinalSeq_.load(std::memory_order_acquire);
                }
            }
        }

        drainBailianInferenceBeforeClose(*activeWs, activeState, wireMode, 0ULL);
        bool wasPeerClosed = false;
        { std::lock_guard<std::mutex> wlk(activeState->mu); wasPeerClosed = activeState->peerClosed; }
        if (exitReason == ExitReason::PlannedRollover && !wasPeerClosed &&
            !stopRequested_.load(std::memory_order_acquire) &&
            !paused_.load(std::memory_order_acquire)) {
            drainGeminiUncommittedBeforeClose((wireMode == GeminiLiveWireMode::LiveTranslate) ? 900ULL : 1200ULL);
        }

        standby.reset(connMu_, standbyConn_);
        activeState->routingActive.store(false, std::memory_order_release);
        manualVadActive_.store(false, std::memory_order_release);
        connected_.store(false, std::memory_order_release);
        activeWs->close();

        const bool isStopping = stopRequested_.load(std::memory_order_acquire);
        const bool isPaused = paused_.load(std::memory_order_acquire);
        if (!isStopping) flushConnectionTurns(wireMode);
        resetPerConnectionParserState();
        const bool clearHandle = isPaused || exitReason == ExitReason::PlannedRollover ||
                                 exitReason == ExitReason::StallReconnect || exitReason == ExitReason::IdleSleep;
        {
            std::lock_guard<std::mutex> clk(connMu_);
            if (activeConn_ == activeState) activeConn_.reset();
            if (clearHandle) savedResumptionHandle_.clear();
        }
        if (cbs_.onSessionBoundary && !isStopping) cbs_.onSessionBoundary();
        if (isStopping) break;
        if (isPaused) continue;

        if ((exitReason == ExitReason::PeerDisconnect || exitReason == ExitReason::SendFailed || exitReason == ExitReason::None) &&
            (platform::monotonicMs() - sessionStartMs) < 4000ULL) {
            ++rapidDisconnectStreak;
            const uint64_t backoffMs = static_cast<uint64_t>(std::min(3000, 300 * (1 << std::min(rapidDisconnectStreak - 1, 3))));
            std::unique_lock<std::mutex> qlk(queueMu_);
            queueCv_.wait_for(qlk, std::chrono::milliseconds(backoffMs), [&]() {
                return stopRequested_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire);
            });
        } else rapidDisconnectStreak = 0;

        {
            std::lock_guard<std::mutex> qlk(queueMu_);
            bool shouldWake = !sendQueue_.empty() || hearingSpeech_.load(std::memory_order_acquire) ||
                              (exitReason != ExitReason::IdleSleep && exitReason != ExitReason::None);
            if (!shouldWake && exitReason != ExitReason::IdleSleep) {
                std::lock_guard<std::mutex> wlk(activeState->mu);
                shouldWake = activeState->peerClosed || activeState->goAwayReceived;
            }
            if (!paused_.load(std::memory_order_acquire) && shouldWake) wakeRequested_ = true;
        }
    }

    manualVadActive_.store(false, std::memory_order_release);
    connected_.store(false, std::memory_order_release);
    running_.store(false, std::memory_order_release);
}

} // namespace hoverdict
