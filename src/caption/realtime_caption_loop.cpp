#include "caption/realtime_caption_session.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <chrono>
#include <unordered_set>

namespace hoverdict {

namespace {

// Returns true when an updated cloud ASR vocabulary represents a genuine topic switch or substantial
// expansion worth an early standby rollover, rather than a minor +1..3 word incremental tweak that
// can wait cleanly for the natural 95s fresh-window rotation without mid-video socket churn.
bool isMajorVocabularyShift(const std::string& oldHint, const std::string& newHint) {
    if (oldHint.empty()) return !newHint.empty();
    if (newHint.empty() || newHint == oldHint) return false;
    if (newHint.size() >= oldHint.size() + 160u) return true;

    auto extractTerms = [](const std::string& raw) {
        std::unordered_set<std::string> out;
        size_t startPos = 0;
        const size_t glossPos = raw.find("Glossary");
        if (glossPos != std::string::npos) {
            const size_t colon = raw.find(':', glossPos);
            if (colon != std::string::npos) startPos = colon + 1;
        }
        for (size_t pos = startPos; pos < raw.size(); ) {
            size_t sep = raw.find_first_of(",;", pos);
            if (sep == std::string::npos) sep = raw.size();
            std::string tok = trimAscii(raw.substr(pos, sep - pos));
            const size_t eq = tok.find('=');
            if (eq != std::string::npos) tok = trimAscii(tok.substr(0, eq));
            tok = toLowerAscii(tok);
            if (!tok.empty()) out.insert(tok);
            pos = sep + 1;
        }
        return out;
    };
    const auto oldTerms = extractTerms(oldHint);
    const auto newTerms = extractTerms(newHint);
    if (oldTerms.empty()) return !newTerms.empty();
    size_t overlap = 0;
    for (const auto& t : oldTerms) {
        if (newTerms.find(t) != newTerms.end()) ++overlap;
    }
    return overlap * 2u < oldTerms.size(); // < 50% of prior terms remain -> topic/domain shifted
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

bool RealtimeCaptionSession::connectAndSetup(platform::WebSocketClient& ws,
                                             const std::shared_ptr<WsConnState>& connState,
                                             int setupTier,
                                             const std::string& resumptionHandle,
                                             std::string& outModelName,
                                             GeminiLiveWireMode& outWireMode,
                                             bool& outUseManualCommit,
                                             std::string& outError,
                                             bool& outPermanentModelReject) {
    outError.clear();
    outPermanentModelReject = false;
    outWireMode = GeminiLiveWireMode::DedicatedTranscribe;
    outUseManualCommit = false;
    if (!connState) {
        outError = "Internal connection state unavailable";
        return false;
    }

    platform::WebSocketConnectOptions wsOpts;
    wsOpts.connectTimeoutMs = 7000;

    std::string curPromptHint;
    std::string curGlossaryHint;
    std::vector<std::string> curLanguageCodes;
    {
        std::lock_guard<std::mutex> mlk(metaMu_);
        curPromptHint = promptHint_;
        curGlossaryHint = glossaryHint_;
        curLanguageCodes = languageCodes_;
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
        } else if (setupTier == 2 || setupTier == 3) {
            // Seamless automatic fallback to dedicated 2-stage transcribe if live-translate is rejected
            outModelName = "gemini-transcribe-live-1";
            outWireMode = GeminiLiveWireMode::DedicatedTranscribe;
            setupJson = buildGeminiLiveSetupJson(
                outModelName, /*isDedicatedTranscribe=*/true, /*minimalSetup=*/(setupTier == 3),
                resumptionHandle, curPromptHint, curLanguageCodes);
        } else {
            outModelName = "gemini-2.5-flash-native-audio-preview-12-2025";
            outWireMode = GeminiLiveWireMode::NativeAudioFallback;
            setupJson = buildGeminiLiveSetupJson(
                outModelName, /*isDedicatedTranscribe=*/false, /*minimalSetup=*/true,
                resumptionHandle, curPromptHint, curLanguageCodes);
        }
    } else if (cfg_.kind == RealtimeStreamKind::GeminiLiveTranscribe) {
        wsOpts.url = buildGeminiLiveWsUrl(cfg_.endpoint, cfg_.apiKey);
        const bool customOverride = !trimAscii(cfg_.modelOverride).empty();
        bool minimalSetup = false;
        if (setupTier == 0) {
            outModelName = customOverride ? trimAscii(cfg_.modelOverride) : "gemini-transcribe-live-1";
            outWireMode = (toLowerAscii(outModelName).find("transcribe") != std::string::npos)
                ? GeminiLiveWireMode::DedicatedTranscribe : GeminiLiveWireMode::NativeAudioFallback;
            minimalSetup = false;
        } else if (setupTier == 1) {
            outModelName = customOverride ? trimAscii(cfg_.modelOverride) : "gemini-transcribe-live-1";
            outWireMode = (toLowerAscii(outModelName).find("transcribe") != std::string::npos)
                ? GeminiLiveWireMode::DedicatedTranscribe : GeminiLiveWireMode::NativeAudioFallback;
            minimalSetup = true;
        } else if (setupTier == 2) {
            outModelName = "gemini-3.5-transcribe-live";
            outWireMode = GeminiLiveWireMode::DedicatedTranscribe;
            minimalSetup = true;
        } else if (setupTier == 3) {
            outModelName = "gemini-2.5-flash-native-audio-preview-12-2025";
            outWireMode = GeminiLiveWireMode::NativeAudioFallback;
            minimalSetup = false;
        } else {
            outModelName = "gemini-2.5-flash-native-audio-preview-12-2025";
            outWireMode = GeminiLiveWireMode::NativeAudioFallback;
            minimalSetup = true;
        }
        setupJson = buildGeminiLiveSetupJson(outModelName,
                                             outWireMode == GeminiLiveWireMode::DedicatedTranscribe,
                                             minimalSetup, resumptionHandle, curPromptHint, curLanguageCodes);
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
        connState->setupComplete = false;
        connState->peerClosed = false;
        connState->peerCloseCode = 0;
        connState->peerCloseReason.clear();
        connState->peerError.clear();
        connState->goAwayReceived = false;
        connState->wakeLoop.store(false, std::memory_order_release);
    }

    const GeminiLiveWireMode wireModeFlag = outWireMode;
    platform::WebSocketCallbacks wsCbs;
    wsCbs.onTextMessage = [this, connState, wireModeFlag](const std::string& txt) {
        handleIncomingJson(connState, txt, wireModeFlag);
    };
    wsCbs.onBinaryMessage = [this, connState, wireModeFlag](const uint8_t* data, size_t len) {
        if (!data || len == 0) return;
        std::string utf8(reinterpret_cast<const char*>(data), len);
        handleIncomingJson(connState, utf8, wireModeFlag);
    };
    wsCbs.onClosed = [this, connState](uint16_t code, const std::string& reason) {
        {
            std::lock_guard<std::mutex> wlk(connState->mu);
            connState->peerClosed = true;
            connState->peerCloseCode = code;
            connState->peerCloseReason = reason;
            connState->wakeLoop.store(true, std::memory_order_release);
        }
        connState->cv.notify_all();
        queueCv_.notify_all();
    };
    wsCbs.onError = [this, connState](const std::string& err) {
        {
            std::lock_guard<std::mutex> wlk(connState->mu);
            connState->peerClosed = true;
            if (connState->peerError.empty()) connState->peerError = err;
            connState->wakeLoop.store(true, std::memory_order_release);
        }
        connState->cv.notify_all();
        queueCv_.notify_all();
    };

    if (!ws.connect(wsOpts, std::move(wsCbs), &stopRequested_, outError)) {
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

    const uint64_t deadline = platform::monotonicMs() + 5500ULL;
    {
        std::unique_lock<std::mutex> wlk(connState->mu);
        while (!connState->setupComplete && !connState->peerClosed &&
               !stopRequested_.load(std::memory_order_acquire) &&
               !paused_.load(std::memory_order_acquire)) {
            const uint64_t now = platform::monotonicMs();
            if (now >= deadline) {
                outError = "Timed out waiting for live session handshake";
                break;
            }
            connState->cv.wait_for(wlk, std::chrono::milliseconds(std::min<uint64_t>(40, deadline - now)));
        }
        if (connState->setupComplete) {
            return true;
        }
        if (connState->peerClosed) {
            if (connState->peerCloseCode == 1007 || connState->peerCloseCode == 1008 || !connState->peerError.empty()) {
                outPermanentModelReject = true;
            }
            if (!connState->peerError.empty()) {
                outError = connState->peerError;
            } else {
                outError = "Server closed live setup (" + std::to_string(connState->peerCloseCode) +
                           (connState->peerCloseReason.empty() ? ")" : (": " + connState->peerCloseReason + ")"));
            }
        }
    }

    ws.close();
    return false;
}

void RealtimeCaptionSession::runLoop() {
    const int maxTiers = isGeminiRealtimeKind(cfg_.kind) ? 5 : 2;
    const uint64_t softFreshRolloverMs = (cfg_.freshRolloverSoftAudioMs > 0) ? cfg_.freshRolloverSoftAudioMs : 95000ULL;
    const uint64_t hardFreshRolloverMs = std::max(softFreshRolloverMs + 400ULL,
        (cfg_.freshRolloverHardAudioMs > 0) ? cfg_.freshRolloverHardAudioMs : 125000ULL);
    const uint64_t stallWatchdogMs = (cfg_.stallWatchdogMs > 0) ? cfg_.stallWatchdogMs : 10000ULL;
    const uint64_t stallPokeMs = std::max<uint64_t>(200ULL, (stallWatchdogMs * 2ULL) / 3ULL);
    const uint64_t vocabRefreshMinAgeMs = (cfg_.vocabRefreshMinAgeMs > 0) ? cfg_.vocabRefreshMinAgeMs : 45000ULL;
    const uint32_t ctxSwapMinSilentChunks = (cfg_.vocabRefreshMinAgeMs > 0 && cfg_.vocabRefreshMinAgeMs < 5000ULL) ? 4u : 8u;
    const uint64_t vocabInitialDelayMs = (cfg_.vocabRefreshMinAgeMs > 0)
        ? std::min<uint64_t>(cfg_.vocabRefreshMinAgeMs, 400ULL)
        : 400ULL;
    const uint64_t langSwitchMinAgeMs = (cfg_.vocabRefreshMinAgeMs > 0)
        ? std::min<uint64_t>(cfg_.vocabRefreshMinAgeMs, 4000ULL)
        : 4000ULL;

    int preferredTier = 0;
    bool everEstablished = false;
    int consecutiveTransportFailures = 0;
    int rapidDisconnectStreak = 0;
    Upsampler16kTo24k up24k;
    std::vector<int16_t> pcm24kBuf;

    struct StandbyWarm {
        std::unique_ptr<platform::WebSocketClient> ws;
        std::shared_ptr<WsConnState> connState;
        std::string modelName;
        std::string appliedPromptHint;
        std::string appliedGlossaryHint;
        std::vector<std::string> appliedLanguageCodes;
        uint64_t appliedPromptSeq = 0;
        int appliedTier = 0;
        GeminiLiveWireMode wireMode = GeminiLiveWireMode::DedicatedTranscribe;
        bool useManualCommit = false;
        uint64_t readyAtMs = 0;
        bool started = false;
        bool ok = false;
        std::atomic<bool> finished{ false };
        std::atomic<bool> wakeOnce{ false };
        std::thread thr;

        ~StandbyWarm() {
            if (thr.joinable()) thr.join();
            if (ws) ws->close();
        }

        void reset(std::mutex& connMu, std::shared_ptr<WsConnState>& sharedStandby) {
            if (thr.joinable()) thr.join();
            {
                std::lock_guard<std::mutex> lk(connMu);
                if (sharedStandby == connState) sharedStandby.reset();
            }
            if (ws) { ws->close(); ws.reset(); }
            connState.reset();
            appliedPromptHint.clear();
            appliedGlossaryHint.clear();
            appliedLanguageCodes.clear();
            appliedPromptSeq = 0;
            appliedTier = 0;
            started = false;
            ok = false;
            readyAtMs = 0;
            finished.store(false, std::memory_order_release);
            wakeOnce.store(false, std::memory_order_release);
        }
    };

    auto stripLeadingFlushEnd = [&]() {
        std::lock_guard<std::mutex> qlk(queueMu_);
        while (!sendQueue_.empty() && sendQueue_.front().kind == OutboundItem::Kind::FlushEnd) {
            sendQueue_.pop_front();
        }
    };

    auto stripStalePostTurnSilenceOnPromotion = [&]() {
        bool hasQueuedAudible = false;
        {
            std::lock_guard<std::mutex> qlk(queueMu_);
            while (!sendQueue_.empty()) {
                const auto& front = sendQueue_.front();
                if (front.kind == OutboundItem::Kind::FlushEnd ||
                    (front.kind == OutboundItem::Kind::AudioPcm16k && !front.isAudible)) {
                    sendQueue_.pop_front();
                } else {
                    break;
                }
            }
            for (const auto& it : sendQueue_) {
                if (it.kind == OutboundItem::Kind::AudioPcm16k && it.isAudible) {
                    hasQueuedAudible = true;
                    break;
                }
            }
        }
        if (!hasQueuedAudible) {
            std::lock_guard<std::mutex> alk(audioMu_);
            if (streamAwake_ && silentChunksSinceVoice_ >= 3u) {
                streamAwake_ = false;
                silentChunksSinceVoice_ = 0;
                activeChunksSinceCommit_ = 0;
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
            if (paused_.load(std::memory_order_acquire)) continue;
            if (!wakeRequested_ && sendQueue_.empty()) continue;
            wakeRequested_ = false;
        }

        auto activeWs = std::make_unique<platform::WebSocketClient>();
        auto activeState = std::make_shared<WsConnState>();
        activeState->routingActive.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> clk(connMu_);
            activeConn_ = activeState;
        }

        std::string modelName;
        GeminiLiveWireMode wireMode = GeminiLiveWireMode::DedicatedTranscribe;
        bool useManualCommit = false;
        std::string connectErr;
        bool connectedOk = false;
        bool fatalAuthErr = false;

        std::string savedHandle;
        {
            std::lock_guard<std::mutex> clk(connMu_);
            savedHandle = savedResumptionHandle_;
        }
        uint64_t activePromptSeq = promptHintSeq_.load(std::memory_order_acquire);
        std::string activePromptHint;
        std::string activeGlossaryHint;
        std::vector<std::string> activeLanguageCodes;
        {
            std::lock_guard<std::mutex> mlk(metaMu_);
            activePromptHint = promptHint_;
            activeGlossaryHint = glossaryHint_;
            activeLanguageCodes = languageCodes_;
        }

        bool allTiersPermRejected = true;
        for (int tier = preferredTier; tier < maxTiers &&
             !stopRequested_.load(std::memory_order_acquire) &&
             !paused_.load(std::memory_order_acquire); ++tier) {
            bool permReject = false;
            std::string useHandle = (tier == preferredTier) ? savedHandle : std::string{};
            if (!useHandle.empty()) {
                if (connectAndSetup(*activeWs, activeState, tier, useHandle, modelName,
                                    wireMode, useManualCommit, connectErr, permReject)) {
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
                logInfo("RealtimeCaption: resumption handle rejected on tier " + std::to_string(tier) +
                        " (" + connectErr + "); retrying fresh setup on same tier");
                {
                    std::lock_guard<std::mutex> clk(connMu_);
                    savedResumptionHandle_.clear();
                }
                savedHandle.clear();
                useHandle.clear();
                permReject = false;
            }
            if (connectAndSetup(*activeWs, activeState, tier, {}, modelName,
                                wireMode, useManualCommit, connectErr, permReject)) {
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
                std::lock_guard<std::mutex> clk(connMu_);
                savedResumptionHandle_.clear();
                continue;
            }
            allTiersPermRejected = false;
            break;
        }

        if (stopRequested_.load(std::memory_order_acquire)) {
            activeWs->close();
            break;
        }
        if (paused_.load(std::memory_order_acquire)) {
            activeWs->close();
            continue;
        }

        if (!connectedOk) {
            activeWs->close();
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
        resetPerConnectionParserState();
        stripLeadingFlushEnd();
        up24k.reset();

        uint64_t sessionStartMs = platform::monotonicMs();
        uint64_t lastActivityMs = sessionStartMs;
        // Total PCM audio streamed on this socket (speech + trailing silence, matching server `audioOffset`).
        uint64_t totalAudioSentMs = 0;
        uint64_t activeAudioSinceServerRxMs = 0;
        uint64_t seenServerRxMs = lastServerRxMs_.load(std::memory_order_acquire);
        uint64_t lastAudibleFinalSeq = serverFinalSeq_.load(std::memory_order_acquire);
        bool hasUncommittedAudio = false;
        bool stallPokeSent = false;
        bool plannedRolloverOrSleep = false;
        bool clearHandleOnExit = false;
        uint64_t nextStandbyRetryMs = 0;
        StandbyWarm standby;

        logInfo("RealtimeCaption: connected [" + modelName + "]");

        auto startStandbyPrewarm = [&]() {
            if (standby.started || stopRequested_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) {
                return;
            }
            standby.started = true;
            standby.ok = false;
            standby.finished.store(false, std::memory_order_release);
            standby.wakeOnce.store(false, std::memory_order_release);
            standby.ws = std::make_unique<platform::WebSocketClient>();
            standby.connState = std::make_shared<WsConnState>();
            standby.connState->routingActive.store(false, std::memory_order_release);
            {
                std::lock_guard<std::mutex> clk(connMu_);
                standbyConn_ = standby.connState;
            }
            const int tierSnap = preferredTier;
            standby.appliedTier = tierSnap;
            standby.appliedPromptSeq = promptHintSeq_.load(std::memory_order_acquire);
            {
                std::lock_guard<std::mutex> mlk(metaMu_);
                standby.appliedPromptHint = promptHint_;
                standby.appliedGlossaryHint = glossaryHint_;
                standby.appliedLanguageCodes = languageCodes_;
            }
            standby.thr = std::thread([this, &standby, tierSnap]() {
                std::string err;
                bool perm = false;
                bool ok = connectAndSetup(*standby.ws, standby.connState, tierSnap, /*resumptionHandle=*/{},
                                          standby.modelName, standby.wireMode, standby.useManualCommit,
                                          err, perm);
                if (!ok) {
                    logWarn("RealtimeCaption: standby prewarm tier " + std::to_string(tierSnap) +
                            " failed: " + err);
                    if (perm && tierSnap == 0 && isGeminiRealtimeKind(cfg_.kind) &&
                        !stopRequested_.load(std::memory_order_acquire) &&
                        !paused_.load(std::memory_order_acquire)) {
                        std::string err2;
                        bool perm2 = false;
                        ok = connectAndSetup(*standby.ws, standby.connState, /*setupTier=*/1, /*resumptionHandle=*/{},
                                             standby.modelName, standby.wireMode, standby.useManualCommit,
                                             err2, perm2);
                        if (ok) {
                            standby.appliedTier = 1;
                            standby.appliedPromptHint.clear();
                            standby.appliedGlossaryHint.clear();
                            standby.appliedLanguageCodes.clear();
                            logInfo("RealtimeCaption: standby fell back cleanly to tier 1 minimal setup");
                        } else {
                            logWarn("RealtimeCaption: standby fallback tier 1 failed: " + err2);
                        }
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
            if (!standbyAlive) {
                standby.reset(connMu_, standbyConn_);
                return false;
            }

            // Drain any in-flight utterance cleanly with `audioStreamEnd: true` before closing old socket;
            // incoming audio continues buffering safely in `sendQueue_` (5.0s cap) for the already-open fresh socket.
            if (flushOldBeforeSwap && hasUncommittedAudio && isGeminiRealtimeKind(cfg_.kind)) {
                const uint64_t preSeq = serverFinalSeq_.load(std::memory_order_acquire);
                const uint64_t preRx = lastServerRxMs_.load(std::memory_order_acquire);
                std::string flushErr;
                if (activeWs->sendText(buildGeminiLiveAudioStreamEndJson(), flushErr)) {
                    const uint64_t maxWait = (wireMode == GeminiLiveWireMode::LiveTranslate) ? 900ULL : 2000ULL;
                    const uint64_t waitEnd = platform::monotonicMs() + maxWait;
                    while (!stopRequested_.load(std::memory_order_acquire) &&
                           !paused_.load(std::memory_order_acquire) &&
                           !activeState->wakeLoop.load(std::memory_order_acquire) &&
                           serverFinalSeq_.load(std::memory_order_acquire) == preSeq &&
                           platform::monotonicMs() < waitEnd) {
                        if (wireMode == GeminiLiveWireMode::LiveTranslate) {
                            const uint64_t curRxNow = lastServerRxMs_.load(std::memory_order_acquire);
                            if (curRxNow > preRx && platform::monotonicMs() >= curRxNow + 300ULL) {
                                break;
                            }
                        }
                        platform::sleepMs(20);
                    }
                }
            }

            activeState->routingActive.store(false, std::memory_order_release);
            if (!paused_.load(std::memory_order_acquire)) {
                if (wireMode == GeminiLiveWireMode::NativeAudioFallback) flushFallbackAccumIfNeeded(/*force=*/true);
                else if (wireMode == GeminiLiveWireMode::LiveTranslate) flushLiveTranslateAccumIfNeeded(/*force=*/true);
            }
            activeWs->close();
            if (cbs_.onSessionBoundary && !stopRequested_.load(std::memory_order_acquire) &&
                !paused_.load(std::memory_order_acquire)) {
                cbs_.onSessionBoundary();
            }

            const uint64_t oldAudioSec = totalAudioSentMs / 1000ULL;
            activeWs = std::move(standby.ws);
            activeState = std::move(standby.connState);
            modelName = standby.modelName;
            preferredTier = standby.appliedTier;
            activePromptHint = standby.appliedPromptHint;
            activeGlossaryHint = standby.appliedGlossaryHint;
            activeLanguageCodes = standby.appliedLanguageCodes;
            activePromptSeq = standby.appliedPromptSeq;
            wireMode = standby.wireMode;
            useManualCommit = standby.useManualCommit;
            standby.appliedPromptHint.clear();
            standby.appliedGlossaryHint.clear();
            standby.appliedLanguageCodes.clear();
            standby.appliedPromptSeq = 0;
            standby.appliedTier = 0;
            standby.started = false;
            standby.ok = false;
            standby.readyAtMs = 0;
            standby.finished.store(false, std::memory_order_release);
            standby.wakeOnce.store(false, std::memory_order_release);
            {
                std::lock_guard<std::mutex> clk(connMu_);
                activeConn_ = activeState;
                standbyConn_.reset();
                savedResumptionHandle_.clear();
            }
            {
                std::lock_guard<std::mutex> mlk(metaMu_);
                activeModelName_ = modelName;
            }
            resetPerConnectionParserState();
            stripStalePostTurnSilenceOnPromotion();
            activeState->routingActive.store(true, std::memory_order_release);

            const uint64_t nowSwap = platform::monotonicMs();
            sessionStartMs = nowSwap;
            lastActivityMs = nowSwap;
            totalAudioSentMs = 0;
            activeAudioSinceServerRxMs = 0;
            seenServerRxMs = lastServerRxMs_.load(std::memory_order_acquire);
            lastAudibleFinalSeq = serverFinalSeq_.load(std::memory_order_acquire);
            hasUncommittedAudio = false;
            stallPokeSent = false;
            nextStandbyRetryMs = 0;
            std::string langLog;
            for (size_t li = 0; li < activeLanguageCodes.size(); ++li) {
                if (li > 0) langLog += ",";
                langLog += activeLanguageCodes[li];
            }
            logInfo("RealtimeCaption: seamless fresh rollover [" + modelName + "] (" + reasonTag +
                    ", streamedAudio=" + std::to_string(oldAudioSec) + "s" +
                    (langLog.empty() ? "" : (", lang=[" + langLog + "]")) +
                    (activePromptHint.empty() ? "" : (", vocabBytes=" + std::to_string(activePromptHint.size()))) + ")");
            return true;
        };

        while (!stopRequested_.load(std::memory_order_acquire) && !paused_.load(std::memory_order_acquire)) {
            const uint64_t curRx = lastServerRxMs_.load(std::memory_order_acquire);
            if (curRx != seenServerRxMs) {
                seenServerRxMs = curRx;
                activeAudioSinceServerRxMs = 0;
                stallPokeSent = false;
            }
            if (serverFinalSeq_.load(std::memory_order_acquire) != lastAudibleFinalSeq) {
                hasUncommittedAudio = false;
            }

            bool peerClosed = false;
            bool goAway = false;
            {
                std::lock_guard<std::mutex> wlk(activeState->mu);
                peerClosed = activeState->peerClosed;
                goAway = activeState->goAwayReceived;
                if (!activeState->resumptionHandle.empty()) {
                    std::lock_guard<std::mutex> clk(connMu_);
                    savedResumptionHandle_ = activeState->resumptionHandle;
                }
            }

            const uint64_t now = platform::monotonicMs();
            bool needReconnect = peerClosed;
            bool needIdleSleep = false;

            if (!needReconnect && goAway && !hearingSpeech_.load(std::memory_order_acquire)) {
                needReconnect = true;
                plannedRolloverOrSleep = true;
            }

            // Transport stall watchdog: if continuous audible speech yields zero transcripts for >= stallWatchdogMs,
            // nudge once with `audioStreamEnd: true`, then rotate cleanly to a fresh connection.
            if (!needReconnect && activeAudioSinceServerRxMs >= stallPokeMs && !stallPokeSent &&
                isGeminiRealtimeKind(cfg_.kind)) {
                std::string pokeErr;
                if (activeWs->sendText(buildGeminiLiveAudioStreamEndJson(), pokeErr)) {
                    stallPokeSent = true;
                    logInfo("RealtimeCaption: nudging quiet server turn with audioStreamEnd after " +
                            std::to_string(activeAudioSinceServerRxMs) + "ms continuous audio");
                }
            }
            if (!needReconnect && activeAudioSinceServerRxMs >= stallWatchdogMs) {
                logWarn("RealtimeCaption: server transcription stall (" + std::to_string(activeAudioSinceServerRxMs) +
                        "ms active speech with no response); resetting fresh session");
                if (promoteReadyStandby(/*flushOldBeforeSwap=*/false, "stall-recovery")) {
                    continue;
                }
                needReconnect = true;
                plannedRolloverOrSleep = true;
                clearHandleOnExit = true;
            }

            // Seamless pre-warmed fresh socket rotation:
            // 1) For `gemini-transcribe-live-1` ONLY: rotates cleanly onto a fresh socket before the
            //    empirically observed ~144s server-side `audioOffset` degradation window (`gemini-4-live-translate`
            //    supports 60-minute continuous streaming natively and does NOT need 95s churn).
            // 2) For both `DedicatedTranscribe` and `LiveTranslate`: pre-warms cleanly when
            //    `CaptionContextAccumulator` discovers a new topic/glossary/`customVocabulary`, swapping
            //    ONLY at a natural pause so live utterances are never interrupted.
            if (!needReconnect && isGeminiRealtimeKind(cfg_.kind) &&
                wireMode != GeminiLiveWireMode::NativeAudioFallback) {
                const bool needAudioRollover =
                    (wireMode == GeminiLiveWireMode::DedicatedTranscribe) && (totalAudioSentMs >= softFreshRolloverMs);
                bool needContextRefresh = false;
                if (!needAudioRollover && preferredTier == 0 &&
                    promptHintSeq_.load(std::memory_order_acquire) != activePromptSeq) {
                    std::string latestHint;
                    std::string latestGlossary;
                    std::vector<std::string> latestLangs;
                    {
                        std::lock_guard<std::mutex> mlk(metaMu_);
                        latestHint = promptHint_;
                        latestGlossary = glossaryHint_;
                        latestLangs = languageCodes_;
                    }
                    const bool hintDiff = !latestHint.empty() && latestHint != activePromptHint;
                    const bool glossDiff = (wireMode == GeminiLiveWireMode::LiveTranslate) &&
                                           !latestGlossary.empty() && latestGlossary != activeGlossaryHint;
                    const bool langDiff = (latestLangs != activeLanguageCodes);
                    if (hintDiff || glossDiff || langDiff) {
                        const uint64_t ageMs = (now >= sessionStartMs) ? (now - sessionStartMs) : 0;
                        const bool firstVocabDiscovery = (hintDiff && activePromptHint.empty()) ||
                                                         (glossDiff && activeGlossaryHint.empty());
                        const bool firstLangDiscovery = langDiff && activeLanguageCodes.empty() && !latestLangs.empty();
                        const bool initialReady = (firstVocabDiscovery || firstLangDiscovery) &&
                                                  (ageMs >= vocabInitialDelayMs);
                        const bool langChangedReady = langDiff && (ageMs >= langSwitchMinAgeMs);
                        const bool vocabCooledDown = ((hintDiff && !activePromptHint.empty() &&
                                                       isMajorVocabularyShift(activePromptHint, latestHint)) ||
                                                      (glossDiff && !activeGlossaryHint.empty() &&
                                                       isMajorVocabularyShift(activeGlossaryHint, latestGlossary))) &&
                                                     (ageMs >= vocabRefreshMinAgeMs);
                        needContextRefresh = initialReady || langChangedReady || vocabCooledDown;
                    }
                }

                if (needAudioRollover || needContextRefresh) {
                    if (!standby.started && now >= nextStandbyRetryMs) {
                        startStandbyPrewarm();
                    } else if (standby.started && standby.finished.load(std::memory_order_acquire)) {
                        standby.wakeOnce.store(false, std::memory_order_release);
                        if (standby.ok) {
                            const bool staleContextStandby = !needAudioRollover &&
                                standby.readyAtMs > 0 && (now >= standby.readyAtMs + 25000ULL);
                            if (staleContextStandby) {
                                standby.reset(connMu_, standbyConn_);
                                nextStandbyRetryMs = now + 8000ULL;
                            } else {
                                const bool audioQuiet = !hearingSpeech_.load(std::memory_order_acquire);
                                const uint32_t quietChunks = silentAudioChunks_.load(std::memory_order_acquire);
                                const bool turnOpen = hasActiveUnfinalizedTurn(wireMode);
                                const bool cleanSpot = needAudioRollover
                                    ? (!turnOpen && (!hasUncommittedAudio || audioQuiet))
                                    : (!turnOpen && (!hasUncommittedAudio || (audioQuiet && quietChunks >= ctxSwapMinSilentChunks))) ||
                                      (audioQuiet && quietChunks >= 30u);
                                const bool mustCutover = needAudioRollover &&
                                    ((totalAudioSentMs >= hardFreshRolloverMs) ||
                                     (standby.readyAtMs > 0 && now >= standby.readyAtMs + 25000ULL));
                                if (cleanSpot || mustCutover) {
                                    // Always drain any uncommitted in-flight utterance via `audioStreamEnd`
                                    // before closing the old socket (no-op when `hasUncommittedAudio` is false).
                                    if (promoteReadyStandby(/*flushOldBeforeSwap=*/true,
                                                            needAudioRollover ? "fresh-window" : "context-refresh")) {
                                        continue;
                                    }
                                    nextStandbyRetryMs = now + 6000ULL;
                                }
                            }
                        } else {
                            standby.reset(connMu_, standbyConn_);
                            nextStandbyRetryMs = now + 8000ULL;
                        }
                    }
                } else if (standby.started && standby.finished.load(std::memory_order_acquire)) {
                    standby.reset(connMu_, standbyConn_);
                }
                if (needAudioRollover) {
                    const bool standbyDoneFailed = standby.finished.load(std::memory_order_acquire) && !standby.ok;
                    if (totalAudioSentMs >= hardFreshRolloverMs &&
                        (!standby.started || standbyDoneFailed || totalAudioSentMs >= hardFreshRolloverMs + 6000ULL)) {
                        logInfo("RealtimeCaption: proactive fresh rollover at streamed-audio ceiling");
                        needReconnect = true;
                        plannedRolloverOrSleep = true;
                        clearHandleOnExit = true;
                    }
                }
            }

            // Proactive wall-clock rollover ceiling:
            // - `gemini-4-live-translate` supports 60m continuous streaming (GoAway at ~57m) -> 50m/54m ceiling.
            // - `gemini-transcribe-live-1` / native-audio -> 8.5m/9.25m ceiling before 10m connection cap.
            const uint64_t softWallRolloverMs =
                (wireMode == GeminiLiveWireMode::LiveTranslate) ? 3000000ULL : 510000ULL;
            const uint64_t hardWallRolloverMs =
                (wireMode == GeminiLiveWireMode::LiveTranslate) ? 3240000ULL : 555000ULL;
            if (!needReconnect &&
                isGeminiRealtimeKind(cfg_.kind) &&
                now - sessionStartMs >= softWallRolloverMs &&
                (!hearingSpeech_.load(std::memory_order_acquire) || now - sessionStartMs >= hardWallRolloverMs)) {
                logInfo("RealtimeCaption: proactive session wall-clock rollover");
                needReconnect = true;
                plannedRolloverOrSleep = true;
                clearHandleOnExit = true;
            }

            // Sleep idle socket cleanly after 55 seconds of pure silence
            if (!needReconnect && !hearingSpeech_.load(std::memory_order_acquire) &&
                now - lastActivityMs >= 55000ULL) {
                std::lock_guard<std::mutex> qlk(queueMu_);
                if (sendQueue_.empty()) {
                    needIdleSleep = true;
                    plannedRolloverOrSleep = true;
                    clearHandleOnExit = true;
                }
            }

            if (wireMode == GeminiLiveWireMode::NativeAudioFallback) {
                flushFallbackAccumIfNeeded(/*force=*/false);
            } else if (wireMode == GeminiLiveWireMode::LiveTranslate) {
                flushLiveTranslateAccumIfNeeded(/*force=*/false);
            }

            if (needReconnect || needIdleSleep) break;

            OutboundItem item;
            bool hasItem = false;
            {
                std::unique_lock<std::mutex> qlk(queueMu_);
                if (sendQueue_.empty()) {
                    const int waitMs = (!hearingSpeech_.load(std::memory_order_acquire) &&
                                        wireMode == GeminiLiveWireMode::DedicatedTranscribe)
                        ? 200
                        : 40;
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
                if (isGeminiRealtimeKind(cfg_.kind)) {
                    frameJson = buildGeminiLiveAudioStreamEndJson();
                } else {
                    up24k.flushTail(pcm24kBuf);
                    if (!pcm24kBuf.empty()) {
                        std::string tailErr;
                        const std::string tailJson = buildOpenAiRealtimeAudioAppendJson(pcm24kBuf.data(), pcm24kBuf.size());
                        if (!activeWs->sendText(tailJson, tailErr)) {
                            logWarn("RealtimeCaption: send failed (" + tailErr + "); reconnecting");
                            break;
                        }
                    }
                    if (useManualCommit) {
                        frameJson = buildOpenAiRealtimeAudioCommitJson();
                    } else {
                        continue;
                    }
                }
            }

            std::string sendErr;
            if (!activeWs->sendText(frameJson, sendErr)) {
                logWarn("RealtimeCaption: send failed (" + sendErr + "); reconnecting");
                break;
            }
            lastActivityMs = platform::monotonicMs();
            if (item.kind == OutboundItem::Kind::AudioPcm16k) {
                const uint64_t chunkMs = std::max<uint64_t>(20ULL, (item.pcm.size() * 1000ULL) / kCaptionSampleRate);
                totalAudioSentMs += chunkMs;
                if (item.isAudible) {
                    // When server neural VAD is active and explicitly reports non-speech (post-ACTIVITY_END),
                    // skip accumulating stall time during background music/applause so healthy sockets aren't reset.
                    const bool serverQuietBetweenTurns =
                        (wireMode == GeminiLiveWireMode::DedicatedTranscribe) &&
                        sawServerVadEvent_.load(std::memory_order_acquire) &&
                        !serverInActivity_.load(std::memory_order_acquire);
                    if (!serverQuietBetweenTurns) {
                        activeAudioSinceServerRxMs += chunkMs;
                    }
                    hasUncommittedAudio = true;
                    lastAudibleFinalSeq = serverFinalSeq_.load(std::memory_order_acquire);
                }
            }
        }

        standby.reset(connMu_, standbyConn_);
        activeState->routingActive.store(false, std::memory_order_release);
        const bool isPaused = paused_.load(std::memory_order_acquire);
        if (!isPaused) {
            if (wireMode == GeminiLiveWireMode::LiveTranslate) {
                flushLiveTranslateAccumIfNeeded(/*force=*/true);
            } else if (!clearHandleOnExit && wireMode == GeminiLiveWireMode::NativeAudioFallback) {
                flushFallbackAccumIfNeeded(/*force=*/true);
            }
        }
        connected_.store(false, std::memory_order_release);
        activeWs->close();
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

        {
            std::lock_guard<std::mutex> qlk(queueMu_);
            bool shouldWake = clearHandleOnExit || !sendQueue_.empty() || hearingSpeech_.load(std::memory_order_acquire);
            if (!shouldWake) {
                std::lock_guard<std::mutex> wlk(activeState->mu);
                shouldWake = activeState->peerClosed || activeState->goAwayReceived;
            }
            if (!paused_.load(std::memory_order_acquire) && shouldWake) {
                wakeRequested_ = true;
            }
        }
    }

    connected_.store(false, std::memory_order_release);
    running_.store(false, std::memory_order_release);
}

} // namespace hoverdict
