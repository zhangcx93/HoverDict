#include "caption/caption_orchestrator.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"
#include "common/i18n.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>

namespace hoverdict {

namespace {

bool isRealtimeRouteKind(CaptionRouteKind k) {
    return k == CaptionRouteKind::RealtimeGeminiLive || k == CaptionRouteKind::RealtimeOpenAi;
}
bool routeSupportsTranslation(CaptionDisplayMode mode, bool routeResolved, const ResolvedCaptionRoute& route) {
    return mode != CaptionDisplayMode::OriginalOnly &&
           (!routeResolved || (!route.translateEndpoint.empty() && !route.translateModel.empty()));
}
std::string buildLiveTranslateContextInstruction(const CaptionSessionContext& ctx) {
    std::string out = ctx.topic.empty() ? std::string{} : ("Context: " + ctx.topic + ".");
    if (!ctx.glossary.empty()) {
        if (!out.empty()) out += " ";
        out += "Glossary (use these exact translations when heard): " + ctx.glossary;
    }
    return out;
}

} // namespace

CaptionOrchestrator::CaptionOrchestrator() {
    sessionCancel_ = std::make_shared<std::atomic<bool>>(false);
    wireFallbackCallbacks();
    wireLocalSpeechCallbacks();
}

CaptionOrchestrator::~CaptionOrchestrator() {
    shuttingDown_.store(true, std::memory_order_release);
    shutdownBlocking();
    { std::lock_guard<std::mutex> clk(ctrlMu_); ctrlExit_ = true; }
    ctrlCv_.notify_all();
    if (ctrlWorker_.joinable()) ctrlWorker_.join();
    fallbackPipeline_.shutdownWorkers();
    localSpeechStream_.shutdownWorker();
    contextAccumulator_.attach(nullptr, {}, {}, {}, {});
    translationPool_.configure(AppConfig{}, {});
    { std::lock_guard<std::mutex> nlk(notifyCbMu_); onUpdated_ = {}; }
}

void CaptionOrchestrator::applyStatusUpdate(uint64_t gen, bool warming, bool isErr,
                                            const std::string& st, bool resetListening) {
    if (gen != sessionGen_.load(std::memory_order_acquire)) return;
    const auto src = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
    const bool isP = paused_.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        warmingUp_ = warming;
        if (isErr && !st.empty()) {
            errorState_.recordAsr(st, false);
            isErrorStatus_ = true;
            statusText_ = st;
        } else {
            errorState_.clearAsr();
            isErrorStatus_ = false;
            if (resetListening) statusText_ = formatDefaultCaptionListeningStatus(cfgSnap_, src, isP);
            else if (!st.empty()) statusText_ = st;
        }
    }
    notifyUpdated();
}

void CaptionOrchestrator::wireFallbackCallbacks() {
    CaptionFallbackPipeline::Callbacks fcbs;
    fcbs.querySession = [this](CaptionFallbackPipeline::SessionContextSnapshot& out) {
        if (shuttingDown_.load(std::memory_order_acquire)) return false;
        out.gen = sessionGen_.load(std::memory_order_acquire);
        out.active = active_.load(std::memory_order_acquire);
        out.displayMode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
        std::lock_guard<std::mutex> lk(stateMu_);
        out.cfg = cfgSnap_;
        out.modelMgr = modelMgr_;
        out.prepareLocalLlm = prepareLocalLlm_;
        out.cancelFlag = sessionCancel_;
        out.routeResolved = routeResolved_;
        if (routeResolved_) out.route = cachedRoute_;
        return true;
    };
    fcbs.cacheResolvedRoute = [this](uint64_t gen, const ResolvedCaptionRoute& resolved) {
        ResolvedCaptionRoute route = resolved;
        std::lock_guard<std::mutex> lk(stateMu_);
        if (gen != sessionGen_.load(std::memory_order_acquire)) return;
        if (wsFallbackForced_) applyForcedRestCaptionFallback(route);
        cachedRoute_ = route;
        routeResolved_ = true;
        fallbackPipeline_.setLocalOnly(isLocalFallbackCaptionRoute(route.kind));
        providerBadge_ = route.providerBadge;
    };
    fcbs.withReconciler = [this](uint64_t gen, bool clearWarmingUp, const std::function<void(CaptionReconciler&)>& fn) {
        std::lock_guard<std::mutex> lk(stateMu_);
        if (gen != sessionGen_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire)) {
            return false;
        }
        if (clearWarmingUp) warmingUp_ = false;
        fn(reconciler_);
        return true;
    };
    fcbs.onStatus = [this](uint64_t gen, bool warming, bool isErr, const std::string& st, bool resetListening) {
        applyStatusUpdate(gen, warming, isErr, st, resetListening);
    };
    fcbs.onChunkFinished = [this](uint64_t gen, uint64_t segId, bool isCont, bool extendingExisting,
                                  CaptionDisplayMode dispMode, const AppConfig& cfg,
                                  const ResolvedCaptionRoute& route, const CaptionTurnOutcome& res) {
        std::vector<RealtimeSegmentAction> asyncTransActions;
        bool notifyContext = false;
        const auto src = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
        const std::string glossary = contextAccumulator_.currentContext().glossary;
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            if (gen != sessionGen_.load(std::memory_order_acquire)) {
                if (!extendingExisting) reconciler_.discardSegment(segId);
                return;
            }
            warmingUp_ = false;
            reconcileCompletedFallbackChunk(reconciler_, segId, isCont, extendingExisting, dispMode, route, res,
                                            platform::monotonicMs(), asyncTransActions, notifyContext,
                                            glossary, cfg.targetLanguage);
            if (res.ok && res.errorMessage.empty()) {
                errorState_.clearAsr();
                if (route.kind == CaptionRouteKind::SinglePassCloudAudio ||
                    route.kind == CaptionRouteKind::SinglePassLocalOmni) {
                    errorState_.clearTranslation();
                }
                isErrorStatus_ = false;
                statusText_ = formatDefaultCaptionListeningStatus(cfg, src, paused_.load(std::memory_order_acquire));
            } else if (!res.errorMessage.empty() && res.errorMessage != "Cancelled") {
                errorState_.recordAsr(res.errorMessage, false);
                isErrorStatus_ = true;
                statusText_ = res.errorMessage;
            }
        }
        if (notifyContext) contextAccumulator_.notifyFinalizedSegment(gen);
        notifyUpdated();
        if (!asyncTransActions.empty()) submitTranslationActions(gen, cfg, route, dispMode, asyncTransActions);
    };
    fcbs.querySceneContext = [this]() { return contextAccumulator_.currentContext(); };
    fcbs.notifyUi = [this]() { notifyUpdated(); };
    fallbackPipeline_.setCallbacks(std::move(fcbs));
}

void CaptionOrchestrator::wireLocalSpeechCallbacks() {
    LocalSpeechStream::Callbacks lcbs;
    lcbs.onTurnUpdate = [this](uint64_t gen, const CaptionTurnUpdate& upd) { handleTurnUpdate(gen, upd); };
    lcbs.onStatus = [this](uint64_t gen, bool warming, bool isErr, const std::string& st, bool resetListening) {
        applyStatusUpdate(gen, warming, isErr, st, resetListening);
    };
    lcbs.queryContext = [this](uint64_t gen, std::string& outAsrHint, std::string& outPriorTail) {
        outAsrHint.clear();
        outPriorTail.clear();
        if (shuttingDown_.load(std::memory_order_acquire) || gen != sessionGen_.load(std::memory_order_acquire)) return;
        outAsrHint = contextAccumulator_.currentContext().formatForAsrPrompt();
        std::lock_guard<std::mutex> lk(stateMu_);
        outPriorTail = reconciler_.buildAsrContinuationPrompt(160, 0, platform::monotonicMs());
    };
    localSpeechStream_.setCallbacks(std::move(lcbs));
}

void CaptionOrchestrator::attach(ModelManager* modelMgr,
                                 PrepareLocalLlmFn prepareLocalLlm,
                                 SnapshotUpdatedFn onUpdated,
                                 IScreenCapture* screenCapture) {
    { std::lock_guard<std::mutex> nlk(notifyCbMu_); onUpdated_ = std::move(onUpdated); }
    PrepareLocalLlmFn ctxPrep;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        modelMgr_ = modelMgr;
        prepareLocalLlm_ = std::move(prepareLocalLlm);
        ctxPrep = prepareLocalLlm_;
        configureTranslationPoolLocked();
    }
    contextAccumulator_.attach(
        screenCapture, std::move(ctxPrep),
        [this]() {
            if (shuttingDown_.load(std::memory_order_acquire)) return std::string{};
            std::lock_guard<std::mutex> lk(stateMu_);
            return reconciler_.buildContextReasonerTranscript(10, 1000);
        },
        [this]() {
            return !shuttingDown_.load(std::memory_order_acquire) &&
                   (translationPool_.hasActiveWork() || fallbackPipeline_.hasActiveWork());
        },
        [this](uint64_t sessGen, const CaptionSessionContext& ctx) {
            if (shuttingDown_.load(std::memory_order_acquire) ||
                sessGen != sessionGen_.load(std::memory_order_acquire)) return;
            pushRealtimeContext(ctx);
        });
}

void CaptionOrchestrator::pushRealtimeContext(const CaptionSessionContext& ctx) {
    if (static_cast<ActiveAudioSink>(audioSink_.load(std::memory_order_acquire)) != ActiveAudioSink::RealtimeWs) return;
    bool isGemini = false, liveTrans = false;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        isGemini = (cachedRoute_.kind == CaptionRouteKind::RealtimeGeminiLive);
        liveTrans = cfgSnap_.captionUseLiveTranslate;
    }
    // Keep pre-speech VisualWarmup strictly in Stage-2 `<scene>`; bias Stage-1 ASR only once speech-grounded!
    if (isGemini) {
        realtimeSession_.updateSessionContext(
            (ctx.speechGrounded || liveTrans) ? ctx.formatForCloudVocabulary() : std::string{},
            {}, buildLiveTranslateContextInstruction(ctx));
    } else if (ctx.speechGrounded) {
        realtimeSession_.updateSessionContext(ctx.formatForAsrPrompt(), {});
    }
}

void CaptionOrchestrator::configureTranslationPoolLocked() {
    const uint64_t cbEpoch = ++translationEpoch_;
    CaptionTranslateCallbacks tcbs;
    tcbs.prepareLocalLlm = prepareLocalLlm_;
    tcbs.onPartial = [this, cbEpoch](uint64_t sessGen, uint64_t segId, const std::string& partialTrans, bool isFinalJob) {
        if (shuttingDown_.load(std::memory_order_acquire) ||
            sessGen != sessionGen_.load(std::memory_order_acquire) ||
            !active_.load(std::memory_order_acquire) ||
            static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire)) ==
                CaptionDisplayMode::OriginalOnly) {
            return;
        }
        const uint64_t rev = translationPool_.currentCallbackRevision();
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            if (cbEpoch != translationEpoch_) return;
            warmingUp_ = false;
            streamSameLang_ = false;
            const bool clearedErr = errorState_.clearTranslation();
            changed = clearedErr ||
                      reconciler_.updateSegmentTranslation(segId, partialTrans, /*isFinalTranslation=*/isFinalJob,
                                                           platform::monotonicMs(),
                                                           /*allowShorterReplacement=*/false,
                                                           /*isStreamingPartial=*/true, rev);
        }
        if (changed) notifyUpdated();
    };
    tcbs.onFinished = [this, cbEpoch](uint64_t sessGen, uint64_t segId, bool ok, const std::string& finalTrans,
                                      bool isFinalJob, const std::string& err) {
        if (shuttingDown_.load(std::memory_order_acquire) ||
            sessGen != sessionGen_.load(std::memory_order_acquire) ||
            !active_.load(std::memory_order_acquire) ||
            static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire)) ==
                CaptionDisplayMode::OriginalOnly) {
            return;
        }
        const uint64_t rev = translationPool_.currentCallbackRevision();
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            if (cbEpoch != translationEpoch_) return;
            warmingUp_ = false;
            if (ok && !finalTrans.empty()) {
                streamSameLang_ = false;
                const bool clearedErr = errorState_.clearTranslation();
                changed = clearedErr ||
                          reconciler_.updateSegmentTranslation(segId, finalTrans, /*isFinalTranslation=*/isFinalJob,
                                                               platform::monotonicMs(),
                                                               /*allowShorterReplacement=*/true,
                                                               /*isStreamingPartial=*/false, rev);
            } else if (ok && err == "suppressed_echo") {
                streamSameLang_ = false;
                errorState_.clearTranslation();
                if (isFinalJob) reconciler_.markSegmentTranslationDone(segId);
                changed = true;
            } else if (ok) {
                streamSameLang_ = true;
                errorState_.clearTranslation();
                reconciler_.clearSegmentTranslationAndFinish(segId);
                changed = true;
            } else {
                if (isFinalJob) { reconciler_.markSegmentTranslationDone(segId); changed = true; }
                if (!err.empty() && err != "Cancelled" && errorState_.recordTranslation(err, isFinalJob)) changed = true;
            }
        }
        if (isFinalJob) contextAccumulator_.notifyFinalizedSegment(sessGen);
        if (changed) notifyUpdated();
    };
    tcbs.onCommittedSplit = [this, cbEpoch](uint64_t sessGen, uint64_t segId,
                                            uint64_t prevMergeSegId, const std::string& prevMergeOrig, bool mergePrev,
                                            const std::vector<CaptionCommittedLine>& completed,
                                            const std::string& sentFullOrig, const std::string& sentTailOrig,
                                            const std::string& liveTrans, bool liveSameLang, bool isFinalJob,
                                            const std::string& targetLang, const std::string& model) {
        if (shuttingDown_.load(std::memory_order_acquire) ||
            sessGen != sessionGen_.load(std::memory_order_acquire) ||
            !active_.load(std::memory_order_acquire) ||
            static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire)) ==
                CaptionDisplayMode::OriginalOnly) {
            return;
        }
        const uint64_t splitRev = translationPool_.currentCallbackRevision();
        AppConfig cfgSnap;
        ResolvedCaptionRoute routeSnap;
        std::vector<RealtimeSegmentAction> catchUpActions;
        bool shouldNotify = false;
        processCommittedSplitCallback(
            sessGen, segId, prevMergeSegId, prevMergeOrig, mergePrev, completed, sentFullOrig, sentTailOrig,
            liveTrans, liveSameLang, isFinalJob, targetLang, model, splitRev, cbEpoch, stateMu_, translationEpoch_,
            warmingUp_, cfgSnap_, cachedRoute_, reconciler_, specGate_, mergeRetrySegIds_, translationPool_,
            contextAccumulator_, cfgSnap, routeSnap, catchUpActions, shouldNotify);
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            if (cbEpoch == translationEpoch_) {
                bool anyForeign = !liveSameLang && !liveTrans.empty();
                for (const auto& c : completed) if (!c.trans.empty()) anyForeign = true;
                if (anyForeign) streamSameLang_ = false;
                else if (liveSameLang || !completed.empty()) streamSameLang_ = true;
                if (errorState_.clearTranslation()) shouldNotify = true;
            }
        }
        if (shouldNotify) notifyUpdated();
        if (!catchUpActions.empty()) {
            const auto curMode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
            submitTranslationActions(sessGen, cfgSnap, routeSnap, curMode, catchUpActions);
        }
    };
    translationPool_.configure(cfgSnap_, std::move(tcbs));
}

uint64_t CaptionOrchestrator::signalCtrlWorker(bool spawnIfNeeded) {
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> clk(ctrlMu_);
        if (!ctrlWorker_.joinable()) {
            if (!spawnIfNeeded || ctrlExit_) return ctrlAckSeq_;
            ctrlWorker_ = std::thread([this]() { ctrlWorkerLoop(); });
        }
        seq = ++ctrlReqSeq_;
    }
    ctrlCv_.notify_one();
    return seq;
}

void CaptionOrchestrator::notifyUpdated() {
    if (shuttingDown_.load(std::memory_order_acquire)) return;
    SnapshotUpdatedFn cb;
    { std::lock_guard<std::mutex> lk(notifyCbMu_); cb = onUpdated_; }
    if (cb) cb();
}

void CaptionOrchestrator::submitTranslationActions(uint64_t gen, const AppConfig& cfg,
                                                   const ResolvedCaptionRoute& route, CaptionDisplayMode mode,
                                                   const std::vector<RealtimeSegmentAction>& actions) {
    if (dispatchCaptionTranslationActions(gen, cfg, route, mode, actions, stateMu_, reconciler_,
                                          specGate_, translationPool_, contextAccumulator_)) {
        notifyUpdated();
    }
}

void CaptionOrchestrator::handleTurnUpdate(uint64_t gen, const CaptionTurnUpdate& update) {
    const auto mode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    AppConfig cfg;
    ResolvedCaptionRoute route;
    std::vector<RealtimeSegmentAction> actions;
    std::vector<uint64_t> sameLangCancelIds;
    bool stateMutated = false, turnSameLang = false;
    const std::string glossary = contextAccumulator_.currentContext().glossary;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        if (gen != sessionGen_.load(std::memory_order_acquire) ||
            !active_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) return;
        cfg = cfgSnap_;
        route = cachedRoute_;
        warmingUp_ = false;
        const bool clearedErr = errorState_.clearAsr() ||
                                (update.hasNativeTranslation && errorState_.clearTranslation());
        isErrorStatus_ = false;
        if (update.isFinal) {
            statusText_ = formatDefaultCaptionListeningStatus(
                cfg, static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire)), false);
        }
        if (mode != CaptionDisplayMode::OriginalOnly) {
            std::string probe = sanitizeCaptionTranscript(update.fullText, !update.isFinal, false, true);
            if (!glossary.empty() && !probe.empty()) probe = applyGlossaryAsrTrapRepairs(probe, glossary);
            if (!probe.empty()) {
                turnSameLang = evaluateCaptionTurnSameLanguage(
                    update.detectedLanguageCode, cfg.targetLanguage,
                    reconciler_.withActiveMergedTurnPrefix(update.turnId, probe), update.isFinal, streamSameLang_);
            }
            if (update.hasNativeTranslation && !trimAscii(update.nativeTranslation).empty()) {
                turnSameLang = streamSameLang_ = false;
            }
        }
        const size_t prevSegs = reconciler_.segments().size();
        const bool prevTailStreaming = !reconciler_.segments().empty() && reconciler_.segments().back().streaming;
        const bool changed = reconciler_.applyTurnUpdate(
            update, platform::monotonicMs(),
            !turnSameLang && routeSupportsTranslation(mode, routeResolved_, route),
            actions, glossary, /*confirmedSameLanguage=*/turnSameLang);
        if (turnSameLang) {
            for (const auto& act : actions) {
                if (act.segId != 0) { specGate_.erase(act.segId); sameLangCancelIds.push_back(act.segId); }
            }
            actions.clear();
        }
        const bool curTailStreaming = !reconciler_.segments().empty() && reconciler_.segments().back().streaming;
        stateMutated = clearedErr || changed || !actions.empty() || !sameLangCancelIds.empty() ||
                       reconciler_.segments().size() != prevSegs || prevTailStreaming != curTailStreaming;
    }
    if (!stateMutated) return;

    for (uint64_t sid : sameLangCancelIds) translationPool_.cancelSegment(gen, sid, update.isFinal);
    if ((update.hasNativeTranslation || turnSameLang) && update.isFinal) {
        contextAccumulator_.notifyFinalizedSegment(gen);
    }
    const bool notifiedByTrans = !actions.empty() &&
        dispatchCaptionTranslationActions(gen, cfg, route, mode, actions, stateMu_, reconciler_,
                                          specGate_, translationPool_, contextAccumulator_);
    if (!notifiedByTrans) notifyUpdated();
}

void CaptionOrchestrator::handleRealtimeSessionBoundary(uint64_t gen) {
    const auto mode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    AppConfig cfg;
    ResolvedCaptionRoute route;
    std::vector<RealtimeSegmentAction> sealed;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        if (gen != sessionGen_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire)) return;
        cfg = cfgSnap_;
        route = cachedRoute_;
        sealed = reconciler_.sealOpenRealtimeTurn(
            platform::monotonicMs(), routeSupportsTranslation(mode, routeResolved_, route));
    }
    if (!sealed.empty()) {
        notifyUpdated();
        submitTranslationActions(gen, cfg, route, mode, sealed);
    }
}

void CaptionOrchestrator::handleRealtimeFallbackToRest(uint64_t gen, const std::string& reason) {
    if (gen != sessionGen_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire)) return;
    audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::None), std::memory_order_release);
    fallbackPipeline_.resetVad();
    const std::vector<int16_t> rescuedPcm = realtimeSession_.drainPendingPcm16();

    const auto mode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    AppConfig cfg;
    ResolvedCaptionRoute route;
    std::vector<RealtimeSegmentAction> sealed;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        wsFallbackForced_ = true;
        applyForcedRestCaptionFallback(cachedRoute_);
        providerBadge_ = cachedRoute_.providerBadge;
        fallbackPipeline_.setLocalOnly(isLocalFallbackCaptionRoute(cachedRoute_.kind));
        cfg = cfgSnap_;
        route = cachedRoute_;
        sealed = reconciler_.sealOpenRealtimeTurn(
            platform::monotonicMs(), routeSupportsTranslation(mode, true, route));
        logInfo("CaptionOrchestrator: switched to pipelined REST fallback [" + providerBadge_ + "] (" + reason + ")");
    }
    if (!rescuedPcm.empty()) {
        fallbackPipeline_.feedPcm16(rescuedPcm.data(), rescuedPcm.size(), /*acceptChunks=*/true);
    }
    audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::Fallback), std::memory_order_release);
    signalCtrlWorker();
    notifyUpdated();
    if (!sealed.empty()) submitTranslationActions(gen, cfg, route, mode, sealed);
}

void CaptionOrchestrator::start(const AppConfig& cfg) {
    const AudioCaptureSource src = parseAudioCaptureSource(cfg.captionSource);
    const CaptionDisplayMode mode = parseCaptionDisplayMode(cfg.captionDisplayMode);
    const uint64_t newGen = sessionGen_.fetch_add(1, std::memory_order_acq_rel) + 1;

    auto newCancel = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        if (sessionCancel_) sessionCancel_->store(true, std::memory_order_release);
        sessionCancel_ = newCancel;
        cfgSnap_ = cfg;
        routeResolved_ = wsFallbackForced_ = pendingBackfillOnRouteResolve_ = streamSameLang_ = false;
        reconciler_.sealSessionForStop(platform::monotonicMs());
        specGate_.clear();
        mergeRetrySegIds_.clear();
        isErrorStatus_ = warmingUp_ = false;
        errorState_.clearAll();
        statusText_ = formatDefaultCaptionListeningStatus(cfg, src, false);
        configureTranslationPoolLocked();
    }
    translationPool_.resetSession(newGen);
    contextAccumulator_.startSession(newGen, cfg, src);
    fallbackPipeline_.resetSession(newGen);
    localSpeechStream_.resetWindow();

    source_.store(static_cast<uint8_t>(src), std::memory_order_release);
    displayMode_.store(static_cast<uint8_t>(mode), std::memory_order_release);
    paused_.store(false, std::memory_order_release);
    audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::None), std::memory_order_release);
    hearingSpeech_.store(false, std::memory_order_release);
    active_.store(true, std::memory_order_release);
    signalCtrlWorker();
    notifyUpdated();
}

void CaptionOrchestrator::stopAsync() {
    const bool wasActive = active_.exchange(false, std::memory_order_acq_rel);
    paused_.store(false, std::memory_order_release);
    audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::None), std::memory_order_release);
    hearingSpeech_.store(false, std::memory_order_release);
    const uint64_t newGen = sessionGen_.fetch_add(1, std::memory_order_acq_rel) + 1;
    translationPool_.resetSession(newGen);
    contextAccumulator_.stopSession(newGen);
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        if (sessionCancel_) sessionCancel_->store(true, std::memory_order_release);
        pendingBackfillOnRouteResolve_ = streamSameLang_ = warmingUp_ = false;
        reconciler_.sealSessionForStop(platform::monotonicMs());
        specGate_.clear();
        mergeRetrySegIds_.clear();
    }
    fallbackPipeline_.resetSession(newGen);
    localSpeechStream_.requestStopAndUnload(newGen);
    signalCtrlWorker(false);
    if (wasActive) notifyUpdated();
}

void CaptionOrchestrator::shutdownBlocking() {
    stopAsync();
    const uint64_t targetSeq = signalCtrlWorker(false);
    { std::unique_lock<std::mutex> clk(ctrlMu_); ctrlDoneCv_.wait(clk, [&]() { return ctrlAckSeq_ >= targetSeq; }); }
    capture_.stop();
    realtimeSession_.stop();
    fallbackPipeline_.shutdownBlocking();
    localSpeechStream_.shutdownBlocking();
}

void CaptionOrchestrator::setPaused(bool paused, const AppConfig& cfg) {
    if (!active_.load(std::memory_order_acquire)) return;
    const bool prev = paused_.exchange(paused, std::memory_order_acq_rel);
    if (prev == paused) return;

    const auto sink = static_cast<ActiveAudioSink>(audioSink_.load(std::memory_order_acquire));
    if (paused) {
        hearingSpeech_.store(false, std::memory_order_release);
        if (sink == ActiveAudioSink::RealtimeWs) {
            realtimeSession_.setPaused(true);
            handleRealtimeSessionBoundary(sessionGen_.load(std::memory_order_acquire));
        } else if (sink == ActiveAudioSink::LocalSpeech) {
            localSpeechStream_.setPaused(true);
            handleRealtimeSessionBoundary(sessionGen_.load(std::memory_order_acquire));
        } else if (sink == ActiveAudioSink::Fallback) {
            fallbackPipeline_.flushVadToQueue();
        }
    } else if (sink == ActiveAudioSink::RealtimeWs) {
        realtimeSession_.setPaused(false);
    } else if (sink == ActiveAudioSink::LocalSpeech) {
        localSpeechStream_.setPaused(false);
    } else if (sink == ActiveAudioSink::Fallback) {
        fallbackPipeline_.resetVad();
    }

    contextAccumulator_.setPaused(paused);
    const auto src = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        cfgSnap_ = cfg;
        if (!paused && routeResolved_ && cachedRoute_.kind == CaptionRouteKind::Unconfigured) {
            statusText_ = std::string(trUtf8(resolveUiLanguage(cfg.uiLanguage), StrId::CapStatusNeedAiOrModel));
            isErrorStatus_ = true;
            errorState_.recordAsr(statusText_, true);
        } else {
            if (!errorState_.asrUnconfigured) errorState_.clearAsr();
            isErrorStatus_ = false;
            statusText_ = formatDefaultCaptionListeningStatus(cfg, src, paused);
        }
    }
    signalCtrlWorker();
    notifyUpdated();
}

void CaptionOrchestrator::setSource(AudioCaptureSource source, const AppConfig& cfg) {
    const auto prevSrc = static_cast<AudioCaptureSource>(
        source_.exchange(static_cast<uint8_t>(source), std::memory_order_acq_rel));
    if (prevSrc == source) {
        std::lock_guard<std::mutex> lk(stateMu_);
        cfgSnap_ = cfg;
        return;
    }
    contextAccumulator_.setSource(source);
    hearingSpeech_.store(false, std::memory_order_release);
    const auto sink = static_cast<ActiveAudioSink>(audioSink_.load(std::memory_order_acquire));
    // Flush active speech WITHOUT calling `handleRealtimeSessionBoundary` synchronously right before
    // the flushed FINAL lands (prevents duplicate rows on source switch!).
    if (sink == ActiveAudioSink::RealtimeWs) {
        realtimeSession_.flushActiveSpeech();
        pushRealtimeContext(CaptionSessionContext{});
    } else if (sink == ActiveAudioSink::LocalSpeech) {
        localSpeechStream_.flushActiveSpeech();
    } else if (sink == ActiveAudioSink::Fallback) {
        fallbackPipeline_.flushVadToQueue();
    } else {
        fallbackPipeline_.resetVad();
    }
    const bool isP = paused_.load(std::memory_order_acquire);
    if (active_.load(std::memory_order_acquire)) {
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            cfgSnap_ = cfg;
            streamSameLang_ = false;
            if (!warmingUp_) {
                if (!errorState_.asrUnconfigured) errorState_.clearAsr();
                isErrorStatus_ = false;
                statusText_ = formatDefaultCaptionListeningStatus(cfg, source, isP);
            }
        }
        signalCtrlWorker();
        notifyUpdated();
    }
}

void CaptionOrchestrator::setDisplayMode(CaptionDisplayMode mode, const AppConfig& cfg) {
    const auto prev = static_cast<CaptionDisplayMode>(
        displayMode_.exchange(static_cast<uint8_t>(mode), std::memory_order_acq_rel));

    const bool isAct = active_.load(std::memory_order_acquire);
    const uint64_t gen = sessionGen_.load(std::memory_order_acquire);
    std::vector<RealtimeSegmentAction> backfill;
    AppConfig cfgSnap;
    ResolvedCaptionRoute routeSnap;
    bool canSubmitNow = false;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        cfgSnap_ = cfg;
        cfgSnap = cfgSnap_;
        routeSnap = cachedRoute_;
        canSubmitNow = routeResolved_;
        if (mode == CaptionDisplayMode::OriginalOnly) {
            // Do NOT bump `translationEpoch_` without re-binding callbacks (that permanently dropped ALL
            // future translations after toggling OriginalOnly -> Bilingual!). `translationPool_.resetSession(gen)`
            // cleanly cancels every pending & in-flight job atomically via `poolEpoch_`.
            pendingBackfillOnRouteResolve_ = false;
            errorState_.clearTranslation();
            specGate_.clear();
            reconciler_.finishNonActiveStreamingSegments();
        } else if (prev == CaptionDisplayMode::OriginalOnly && isAct) {
            backfill = reconciler_.collectUntranslatedRecent(6);
            if (!backfill.empty() && !canSubmitNow) {
                pendingBackfillOnRouteResolve_ = true;
                backfill.clear();
            } else if (!backfill.empty() && routeSupportsTranslation(mode, true, routeSnap)) {
                for (const auto& act : backfill) reconciler_.markSegmentStreaming(act.segId);
            }
        }
    }
    if (mode == CaptionDisplayMode::OriginalOnly) {
        translationPool_.resetSession(gen);
    } else if (!backfill.empty()) {
        submitTranslationActions(gen, cfgSnap, routeSnap, mode, backfill);
    }
    if (isAct && routeSnap.kind == CaptionRouteKind::RealtimeGeminiLive &&
        cfgSnap.captionUseLiveTranslate &&
        (prev == CaptionDisplayMode::OriginalOnly) != (mode == CaptionDisplayMode::OriginalOnly)) {
        signalCtrlWorker();
    }
    notifyUpdated();
}

void CaptionOrchestrator::updateConfig(const AppConfig& cfg) {
    const AudioCaptureSource wantSrc = parseAudioCaptureSource(cfg.captionSource);
    const CaptionDisplayMode wantMode = parseCaptionDisplayMode(cfg.captionDisplayMode);
    const auto curSrc = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
    const auto curMode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    const bool srcChanged = (wantSrc != curSrc);
    const bool modeChanged = (wantMode != curMode);
    const bool isAct = active_.load(std::memory_order_acquire);

    bool aiChanged = false, targetLangChanged = false, srcLangsChanged = false, uiLangChanged = false, liveTranslateChanged = false;
    bool routeReadySnap = false;
    const bool setDisplayModeWillBackfill = modeChanged && (curMode == CaptionDisplayMode::OriginalOnly);
    std::vector<RealtimeSegmentAction> backfill;
    ResolvedCaptionRoute routeSnap;
    const uint64_t gen = sessionGen_.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        aiChanged = (cfg.ai != cfgSnap_.ai);
        targetLangChanged = (cfg.targetLanguage != cfgSnap_.targetLanguage);
        srcLangsChanged = (cfg.sourceLanguages != cfgSnap_.sourceLanguages);
        uiLangChanged = (cfg.uiLanguage != cfgSnap_.uiLanguage);
        liveTranslateChanged = (cfg.captionUseLiveTranslate != cfgSnap_.captionUseLiveTranslate);
        cfgSnap_ = cfg;

        if (aiChanged || liveTranslateChanged) errorState_.clearAll();
        if (aiChanged || targetLangChanged) streamSameLang_ = false;
        if (aiChanged) {
            routeResolved_ = false;
            wsFallbackForced_ = false;
            specGate_.clear();
            if (isAct && wantMode != CaptionDisplayMode::OriginalOnly) {
                pendingBackfillOnRouteResolve_ = true;
            }
        }
        if (aiChanged || targetLangChanged || srcLangsChanged) {
            configureTranslationPoolLocked();
        }
        // Reset pool session INSIDE `stateMu_` (strict lock order `cbEmitMu_ -> stateMu_ -> mu_`) so no
        // job submitted immediately after unlock can be wiped out by a post-unlock `resetSession`!
        if (isAct && (aiChanged || targetLangChanged)) {
            translationPool_.resetSession(gen);
        }
        if (uiLangChanged && isAct && !warmingUp_ && !isErrorStatus_) {
            statusText_ = formatDefaultCaptionListeningStatus(cfg, wantSrc, paused_.load(std::memory_order_acquire));
        }
        routeSnap = cachedRoute_;
        routeReadySnap = routeResolved_;
        if (targetLangChanged) {
            specGate_.clear();
            const bool backfillHere = isAct && !setDisplayModeWillBackfill && (wantMode != CaptionDisplayMode::OriginalOnly);
            const bool canStreamTrans = backfillHere && routeReadySnap && routeSupportsTranslation(wantMode, true, routeSnap);
            backfill = reconciler_.prepareTargetLanguageRetranslate(backfillHere ? 6u : 0u, /*markStreaming=*/canStreamTrans);
            if (backfillHere && !routeReadySnap) {
                pendingBackfillOnRouteResolve_ = true;
                backfill.clear();
            }
        }
    }

    contextAccumulator_.updateConfig(cfg);
    if (isAct && aiChanged) {
        fallbackPipeline_.resetSession(gen);
    }
    if (srcChanged) setSource(wantSrc, cfg);
    if (modeChanged) setDisplayMode(wantMode, cfg);

    if (isAct && targetLangChanged && !setDisplayModeWillBackfill && !backfill.empty() && routeReadySnap) {
        submitTranslationActions(gen, cfg, routeSnap, wantMode, backfill);
    }
    if (isAct && (aiChanged ||
                  ((liveTranslateChanged || (targetLangChanged && cfg.captionUseLiveTranslate)) &&
                   routeSnap.kind == CaptionRouteKind::RealtimeGeminiLive))) {
        signalCtrlWorker();
    }
    if ((aiChanged || liveTranslateChanged || targetLangChanged || srcLangsChanged || uiLangChanged) &&
        !srcChanged && !modeChanged) {
        notifyUpdated();
    }
}

void CaptionOrchestrator::clearTranscript() {
    const uint64_t gen = sessionGen_.load(std::memory_order_acquire);
    const auto src = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
    const bool isP = paused_.load(std::memory_order_acquire);
    realtimeSession_.discardOpenTurn();
    translationPool_.resetSession(gen);
    fallbackPipeline_.resetSession(gen);
    localSpeechStream_.resetWindow();
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        pendingBackfillOnRouteResolve_ = false;
        streamSameLang_ = false;
        reconciler_.clear(); specGate_.clear(); mergeRetrySegIds_.clear();
        errorState_.clearTranslation(); errorState_.suppressedKey.clear();
        if (!errorState_.asrUnconfigured) {
            errorState_.clearAsr(); isErrorStatus_ = false;
            statusText_ = formatDefaultCaptionListeningStatus(cfgSnap_, src, isP);
        }
    }
    contextAccumulator_.clearContext();
    if (static_cast<ActiveAudioSink>(audioSink_.load(std::memory_order_acquire)) == ActiveAudioSink::RealtimeWs) {
        realtimeSession_.updateSessionContext({}, {});
    }
    notifyUpdated();
}

void CaptionOrchestrator::retryAfterError(const AppConfig& cfg) {
    const uint64_t gen = sessionGen_.load(std::memory_order_acquire);
    const bool isAct = active_.load(std::memory_order_acquire);
    const auto src = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
    const auto mode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    std::vector<RealtimeSegmentAction> backfill;
    AppConfig cfgSnap;
    ResolvedCaptionRoute routeSnap;
    bool needCtrl = false;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        cfgSnap = cfgSnap_ = cfg;
        const bool hadAsrErr = !errorState_.asrError.empty(), hadTransErr = !errorState_.translationError.empty();
        errorState_.clearAll(); isErrorStatus_ = false;
        statusText_ = formatDefaultCaptionListeningStatus(cfgSnap_, src, paused_.load(std::memory_order_acquire));
        routeSnap = cachedRoute_;
        if (isAct && !hadAsrErr && hadTransErr && routeResolved_ && routeSupportsTranslation(mode, true, routeSnap)) {
            specGate_.clear();
            backfill = reconciler_.collectUntranslatedRecent(6);
            for (const auto& act : backfill) reconciler_.markSegmentStreaming(act.segId);
        } else if (isAct && (hadAsrErr || !routeResolved_)) {
            routeResolved_ = wsFallbackForced_ = false; specGate_.clear();
            if (mode != CaptionDisplayMode::OriginalOnly) pendingBackfillOnRouteResolve_ = true;
            needCtrl = true;
        }
    }
    if (!backfill.empty()) submitTranslationActions(gen, cfgSnap, routeSnap, mode, backfill);
    if (needCtrl) signalCtrlWorker();
    notifyUpdated();
}

void CaptionOrchestrator::dismissError() {
    const auto mode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    bool changed = false;
    { std::lock_guard<std::mutex> lk(stateMu_); changed = errorState_.dismissActive(mode); }
    if (changed) notifyUpdated();
}

CaptionViewSnapshot CaptionOrchestrator::snapshot() const {
    CaptionViewSnapshot snap;
    snap.active = active_.load(std::memory_order_acquire);
    snap.paused = paused_.load(std::memory_order_acquire);
    snap.hearingSpeech = snap.active && !snap.paused && hearingSpeech_.load(std::memory_order_acquire);
    snap.transcribing = snap.active && (translationPool_.hasActiveWork() ||
                                        localSpeechStream_.hasActiveWork() ||
                                        fallbackPipeline_.hasActiveWork());
    snap.source = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
    snap.displayMode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    snap.meterLevel = (snap.active && !snap.paused) ? capture_.currentMeterLevel() : 0.0f;

    std::lock_guard<std::mutex> lk(stateMu_);
    snap.warmingUp = warmingUp_;
    snap.statusText = statusText_;
    snap.isErrorStatus = isErrorStatus_;
    errorState_.applyToSnapshot(snap, formatDefaultCaptionListeningStatus(cfgSnap_, snap.source, snap.paused));
    snap.providerBadge = providerBadge_;
    snap.lastSpeechMs = reconciler_.lastActivityMs();
    snap.segments.assign(reconciler_.segments().begin(), reconciler_.segments().end());
    return snap;
}

void CaptionOrchestrator::ctrlWorkerLoop() {
    bool capRunning = false;
    AudioCaptureSource capSource = AudioCaptureSource::System;
    bool rtRunning = false;
    uint64_t rtGen = 0;
    std::string rtSig;

    while (true) {
        uint64_t targetSeq = 0;
        {
            std::unique_lock<std::mutex> clk(ctrlMu_);
            ctrlCv_.wait(clk, [&]() { return ctrlExit_ || ctrlAckSeq_ < ctrlReqSeq_; });
            if (ctrlExit_) break;
            targetSeq = ctrlReqSeq_;
        }

        const bool wantActive = active_.load(std::memory_order_acquire);
        const bool wantPaused = paused_.load(std::memory_order_acquire);
        const auto wantSource = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
        const uint64_t gen = sessionGen_.load(std::memory_order_acquire);

        if (!wantActive) {
            audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::None), std::memory_order_release);
            if (capRunning) { capture_.stop(); capRunning = false; }
            if (rtRunning) { realtimeSession_.stop(); rtRunning = false; rtSig.clear(); }
        } else {
            AppConfig cfg;
            ModelManager* mgr = nullptr;
            bool needRoute = false, forcedFallback = false;
            ResolvedCaptionRoute route;
            std::shared_ptr<std::atomic<bool>> cancelSnap;
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                cfg = cfgSnap_; mgr = modelMgr_;
                needRoute = !routeResolved_; forcedFallback = wsFallbackForced_;
                route = cachedRoute_;
                cancelSnap = sessionCancel_;
            }

            if (needRoute && mgr) {
                route = resolveCaptionRoute(cfg, *mgr);
                if (forcedFallback) applyForcedRestCaptionFallback(route);
                if (gen == sessionGen_.load(std::memory_order_acquire) && active_.load(std::memory_order_acquire)) {
                    const bool wantLocalSpeech = (route.kind == CaptionRouteKind::TwoStageLocalSpeech);
                    const bool needWarmup = wantLocalSpeech && route.externalSpeechEndpoint.empty() && !localSpeechStream_.isSpeechRuntimeRunning();
                    const auto curDispMode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
                    std::vector<RealtimeSegmentAction> deferredBackfill;
                    {
                        std::lock_guard<std::mutex> lk(stateMu_);
                        cachedRoute_ = route;
                        routeResolved_ = true;
                        fallbackPipeline_.setLocalOnly(isLocalFallbackCaptionRoute(route.kind));
                        providerBadge_ = route.providerBadge;
                        warmingUp_ = needWarmup;
                        if (route.kind == CaptionRouteKind::Unconfigured) {
                            statusText_ = std::string(trUtf8(resolveUiLanguage(cfg.uiLanguage), StrId::CapStatusNeedAiOrModel));
                            isErrorStatus_ = true;
                            errorState_.recordAsr(statusText_, true);
                        } else {
                            errorState_.clearAsr();
                            isErrorStatus_ = false;
                            if (needWarmup) {
                                statusText_ = trFmtUtf8(resolveUiLanguage(cfg.uiLanguage),
                                                        StrId::CapStatusWarmingModelFmt, route.localSpeechModel.displayName);
                            } else {
                                statusText_ = formatDefaultCaptionListeningStatus(cfg, wantSource, wantPaused);
                            }
                        }
                        if (pendingBackfillOnRouteResolve_) {
                            pendingBackfillOnRouteResolve_ = false;
                            if (curDispMode != CaptionDisplayMode::OriginalOnly) {
                                deferredBackfill = reconciler_.collectUntranslatedRecent(6);
                                if (routeSupportsTranslation(curDispMode, true, route)) {
                                    for (const auto& act : deferredBackfill) reconciler_.markSegmentStreaming(act.segId);
                                }
                            }
                        }
                    }
                    if (wantLocalSpeech) {
                        localSpeechStream_.configureSession(gen, cfg, route.localSpeechModel, cancelSnap, needWarmup, route.externalSpeechEndpoint, route.externalSpeechModel, route.externalSpeechApiKey);
                        localSpeechStream_.setPaused(wantPaused);
                        audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::LocalSpeech), std::memory_order_release);
                    } else if (static_cast<ActiveAudioSink>(audioSink_.load(std::memory_order_acquire)) == ActiveAudioSink::LocalSpeech) {
                        audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::None), std::memory_order_release);
                        localSpeechStream_.requestStopAndUnload(gen);
                        handleRealtimeSessionBoundary(gen);
                    }
                    if (!deferredBackfill.empty()) submitTranslationActions(gen, cfg, route, curDispMode, deferredBackfill);
                    notifyUpdated();
                }
            } else if (route.kind == CaptionRouteKind::TwoStageLocalSpeech &&
                       active_.load(std::memory_order_acquire) &&
                       gen == sessionGen_.load(std::memory_order_acquire)) {
                localSpeechStream_.configureSession(gen, cfg, route.localSpeechModel, cancelSnap, false, route.externalSpeechEndpoint, route.externalSpeechModel, route.externalSpeechApiKey);
                localSpeechStream_.setPaused(wantPaused);
                audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::LocalSpeech), std::memory_order_release);
            } else if (static_cast<ActiveAudioSink>(audioSink_.load(std::memory_order_acquire)) == ActiveAudioSink::LocalSpeech) {
                audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::None), std::memory_order_release);
                localSpeechStream_.requestStopAndUnload(gen);
                handleRealtimeSessionBoundary(gen);
            }

            const bool wantRealtime = !forcedFallback && isRealtimeRouteKind(route.kind);
            const auto curDispMode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
            const std::string targetBcp47 = (wantRealtime && route.kind == CaptionRouteKind::RealtimeGeminiLive &&
                                             curDispMode != CaptionDisplayMode::OriginalOnly)
                ? mapTargetLanguageToBcp47(cfg.targetLanguage) : std::string{};
            const bool wantGeminiLiveTranslate = (wantRealtime && route.kind == CaptionRouteKind::RealtimeGeminiLive &&
                                                  cfg.captionUseLiveTranslate &&
                                                  curDispMode != CaptionDisplayMode::OriginalOnly &&
                                                  !targetBcp47.empty());
            const RealtimeStreamKind wantRtKind = !wantRealtime ? RealtimeStreamKind::None
                : (wantGeminiLiveTranslate ? RealtimeStreamKind::GeminiLiveTranslate
                                           : (route.kind == CaptionRouteKind::RealtimeGeminiLive
                                                  ? RealtimeStreamKind::GeminiLiveTranscribe
                                                  : RealtimeStreamKind::OpenAiRealtimeTranscribe));
            const std::string wantRtSig = wantRealtime
                ? (std::to_string(static_cast<int>(wantRtKind)) + "|" + targetBcp47 + "|" +
                   route.primaryEndpoint + "|" + route.primaryApiKey) : std::string{};

            if (wantRealtime && active_.load(std::memory_order_acquire) &&
                gen == sessionGen_.load(std::memory_order_acquire)) {
                if (!rtRunning || rtGen != gen || rtSig != wantRtSig) {
                    if (rtRunning) {
                        audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::None), std::memory_order_release);
                        realtimeSession_.stop();
                        rtRunning = false;
                        handleRealtimeSessionBoundary(gen);
                    }
                    const CaptionSessionContext initCtx = contextAccumulator_.currentContext();
                    RealtimeSessionConfig rcfg;
                    rcfg.kind = wantRtKind;
                    rcfg.endpoint = route.primaryEndpoint;
                    rcfg.apiKey = route.primaryApiKey;
                    if (rcfg.kind == RealtimeStreamKind::GeminiLiveTranslate) {
                        rcfg.targetLanguageCode = targetBcp47;
                        rcfg.initialPromptHint = initCtx.formatForCloudVocabulary();
                        rcfg.initialGlossaryHint = buildLiveTranslateContextInstruction(initCtx);
                    } else if (rcfg.kind == RealtimeStreamKind::GeminiLiveTranscribe) {
                        rcfg.initialPromptHint = initCtx.speechGrounded ? initCtx.formatForCloudVocabulary() : std::string{};
                    } else {
                        rcfg.initialPromptHint = initCtx.speechGrounded ? initCtx.formatForAsrPrompt() : std::string{};
                    }

                    RealtimeCaptionCallbacks rcbs;
                    rcbs.onTurnUpdate = [this, gen](const CaptionTurnUpdate& upd) { handleTurnUpdate(gen, upd); };
                    rcbs.onStatus = [this, gen](const std::string& st, bool isErr) {
                        applyStatusUpdate(gen, false, isErr, st, false);
                    };
                    rcbs.onSessionBoundary = [this, gen]() { handleRealtimeSessionBoundary(gen); };
                    rcbs.onFatalFallbackToRest = [this, gen](const std::string& reason) {
                        handleRealtimeFallbackToRest(gen, reason);
                    };

                    realtimeSession_.start(rcfg, std::move(rcbs));
                    if (paused_.load(std::memory_order_acquire)) realtimeSession_.setPaused(true);
                    rtRunning = true;
                    rtGen = gen;
                    rtSig = wantRtSig;
                    audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::RealtimeWs), std::memory_order_release);
                }
            } else {
                if (rtRunning) {
                    audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::None), std::memory_order_release);
                    realtimeSession_.stop();
                    rtRunning = false;
                    rtSig.clear();
                }
                if (route.kind != CaptionRouteKind::TwoStageLocalSpeech && route.kind != CaptionRouteKind::Unconfigured) {
                    audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::Fallback), std::memory_order_release);
                }
            }

            if (active_.load(std::memory_order_acquire) && gen == sessionGen_.load(std::memory_order_acquire)) {
                if (!capRunning) {
                    capRunning = capture_.start(
                        wantSource,
                        [this](const int16_t* pcm, size_t count, float /*meter*/) {
                            if (!active_.load(std::memory_order_acquire) ||
                                paused_.load(std::memory_order_acquire)) return;
                            const auto sink = static_cast<ActiveAudioSink>(audioSink_.load(std::memory_order_acquire));
                            if (sink == ActiveAudioSink::RealtimeWs) {
                                realtimeSession_.pushPcm16(pcm, count);
                                hearingSpeech_.store(realtimeSession_.isHearingSpeech(), std::memory_order_release);
                            } else if (sink == ActiveAudioSink::LocalSpeech) {
                                hearingSpeech_.store(localSpeechStream_.pushPcm16(pcm, count, true),
                                                     std::memory_order_release);
                            } else if (sink == ActiveAudioSink::Fallback) {
                                hearingSpeech_.store(fallbackPipeline_.feedPcm16(pcm, count, true),
                                                     std::memory_order_release);
                            }
                        },
                        [this](const std::string& errMsg) {
                            { std::lock_guard<std::mutex> lk(stateMu_); errorState_.recordAsr(errMsg, false); statusText_ = errMsg; isErrorStatus_ = true; }
                            notifyUpdated();
                        });
                    capSource = wantSource;
                    capture_.setPaused(wantPaused);
                } else {
                    if (capSource != wantSource) { capture_.switchSource(wantSource); capSource = wantSource; }
                    capture_.setPaused(wantPaused);
                }
            }
        }

        { std::lock_guard<std::mutex> clk(ctrlMu_); ctrlAckSeq_ = std::max(ctrlAckSeq_, targetSeq); }
        ctrlDoneCv_.notify_all();
    }

    if (capRunning) capture_.stop();
    if (rtRunning) realtimeSession_.stop();
}

} // namespace hoverdict
