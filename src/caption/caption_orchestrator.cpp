#include "caption/caption_orchestrator.h"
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
    if (mode == CaptionDisplayMode::OriginalOnly) return false;
    return !routeResolved || (!route.translateEndpoint.empty() && !route.translateModel.empty());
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
        if (gen != sessionGen_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire)) {
            return false;
        }
        std::lock_guard<std::mutex> lk(stateMu_);
        if (clearWarmingUp) warmingUp_ = false;
        fn(reconciler_);
        return true;
    };
    fcbs.onStatus = [this](uint64_t gen, bool warming, bool isErr, const std::string& st, bool resetListening) {
        if (gen != sessionGen_.load(std::memory_order_acquire)) return;
        const auto src = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
        const bool isP = paused_.load(std::memory_order_acquire);
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            warmingUp_ = warming;
            isErrorStatus_ = isErr;
            if (resetListening) {
                statusText_ = formatDefaultCaptionListeningStatus(cfgSnap_, src, isP);
            } else if (!st.empty()) {
                statusText_ = st;
            }
        }
        notifyUpdated();
    };
    fcbs.onChunkFinished = [this](uint64_t gen, uint64_t segId, bool isCont, bool extendingExisting,
                                  CaptionDisplayMode dispMode, const AppConfig& cfg,
                                  const ResolvedCaptionRoute& route, const CaptionTurnOutcome& res) {
        if (gen != sessionGen_.load(std::memory_order_acquire)) {
            if (!extendingExisting) {
                std::lock_guard<std::mutex> lk(stateMu_);
                reconciler_.discardSegment(segId);
            }
            return;
        }

        CaptionTurnOutcome repairedRes = res;
        if (repairedRes.ok && !repairedRes.finalTurn.explicitlyEmpty && !repairedRes.finalTurn.original.empty()) {
            const std::string glossary = contextAccumulator_.currentContext().glossary;
            if (!glossary.empty()) {
                repairedRes.finalTurn.original = applyGlossaryAsrTrapRepairs(repairedRes.finalTurn.original, glossary);
            }
        }

        std::vector<RealtimeSegmentAction> asyncTransActions;
        bool notifyContext = false;
        const auto src = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            warmingUp_ = false;
            reconcileCompletedFallbackChunk(reconciler_, segId, isCont, extendingExisting, dispMode, route, repairedRes,
                                            platform::monotonicMs(), asyncTransActions, notifyContext);
            if (repairedRes.ok && repairedRes.errorMessage.empty()) {
                isErrorStatus_ = false;
                statusText_ = formatDefaultCaptionListeningStatus(cfg, src, paused_.load(std::memory_order_acquire));
            } else if (!repairedRes.errorMessage.empty() && repairedRes.errorMessage != "Cancelled") {
                isErrorStatus_ = true;
                statusText_ = repairedRes.errorMessage;
            }
        }
        if (notifyContext) contextAccumulator_.notifyFinalizedSegment(gen);
        notifyUpdated();
        if (!asyncTransActions.empty()) {
            submitTranslationActions(gen, cfg, route, dispMode, asyncTransActions);
        }
    };
    fcbs.querySceneContext = [this]() { return contextAccumulator_.currentContext(); };
    fcbs.notifyUi = [this]() { notifyUpdated(); };
    fallbackPipeline_.setCallbacks(std::move(fcbs));
}

void CaptionOrchestrator::wireLocalSpeechCallbacks() {
    LocalSpeechStream::Callbacks lcbs;
    lcbs.onInterimTranscript = [this](uint64_t gen, const std::string& t) { handleRealtimeInterim(gen, t); };
    lcbs.onFinalTranscript = [this](uint64_t gen, const std::string& t) { handleRealtimeFinal(gen, t); };
    lcbs.onStatus = [this](uint64_t gen, bool warming, bool isErr, const std::string& st, bool resetListening) {
        if (gen != sessionGen_.load(std::memory_order_acquire)) return;
        const auto src = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
        const bool isP = paused_.load(std::memory_order_acquire);
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            warmingUp_ = warming;
            isErrorStatus_ = isErr;
            if (resetListening) {
                statusText_ = formatDefaultCaptionListeningStatus(cfgSnap_, src, isP);
            } else if (!st.empty()) {
                statusText_ = st;
            }
        }
        notifyUpdated();
    };
    lcbs.queryContext = [this](uint64_t gen, std::string& outAsrHint, std::string& outPriorTail) {
        outAsrHint.clear();
        outPriorTail.clear();
        if (shuttingDown_.load(std::memory_order_acquire) || gen != sessionGen_.load(std::memory_order_acquire)) return;
        outAsrHint = contextAccumulator_.currentContext().formatForAsrPrompt();
        std::lock_guard<std::mutex> lk(stateMu_);
        outPriorTail = reconciler_.buildAsrContinuationPrompt(160);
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
            if (useLocalSpeech_.load(std::memory_order_acquire)) {
                localSpeechStream_.updatePromptHint(ctx.formatForAsrPrompt());
            }
        });
}

void CaptionOrchestrator::pushRealtimeContext(const CaptionSessionContext& ctx) {
    bool isGemini = false;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        isGemini = (cachedRoute_.kind == CaptionRouteKind::RealtimeGeminiLive);
    }
    if (!useRealtimeWs_.load(std::memory_order_acquire)) return;
    // Always keep `languageCodes: []` (automatic 88-language detection & code-switching) on Gemini Live:
    // locking `languageCodes` to a guessed subset causes Gemini Live to cross-lingually translate any
    // non-listed language (e.g. a Spanish speaker in a Chinese vlog) into the locked language!
    // Guide hearing accuracy across ALL languages cleanly via rich `customVocabulary` instead.
    if (isGemini) {
        realtimeSession_.updateSessionContext(ctx.formatForCloudVocabulary(), {});
    } else {
        realtimeSession_.updateSessionContext(ctx.formatForAsrPrompt(), {});
    }
}

void CaptionOrchestrator::configureTranslationPoolLocked() {
    CaptionTranslateCallbacks tcbs;
    tcbs.prepareLocalLlm = prepareLocalLlm_;
    tcbs.onPartial = [this](uint64_t sessGen, uint64_t segId, const std::string& partialTrans, bool /*isFinalJob*/) {
        if (shuttingDown_.load(std::memory_order_acquire) ||
            sessGen != sessionGen_.load(std::memory_order_acquire) ||
            !active_.load(std::memory_order_acquire)) return;
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            warmingUp_ = false;
            const std::string curOrig = reconciler_.segmentOriginal(segId);
            if (!curOrig.empty() && captionTextAlreadyPureTargetLang(curOrig, cfgSnap_.targetLanguage)) {
                reconciler_.clearSegmentTranslationAndFinish(segId);
            } else {
                changed = reconciler_.updateSegmentTranslation(segId, partialTrans, /*isFinalTranslation=*/false,
                                                               platform::monotonicMs());
            }
        }
        if (changed) notifyUpdated();
    };
    tcbs.onFinished = [this](uint64_t sessGen, uint64_t segId, bool ok, const std::string& finalTrans,
                             bool isFinalJob, const std::string& err) {
        if (shuttingDown_.load(std::memory_order_acquire) ||
            sessGen != sessionGen_.load(std::memory_order_acquire) ||
            !active_.load(std::memory_order_acquire)) return;
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            warmingUp_ = false;
            const std::string curOrig = reconciler_.segmentOriginal(segId);
            if (!curOrig.empty() && captionTextAlreadyPureTargetLang(curOrig, cfgSnap_.targetLanguage)) {
                reconciler_.clearSegmentTranslationAndFinish(segId);
                changed = true;
            } else if (ok && !finalTrans.empty()) {
                changed = reconciler_.updateSegmentTranslation(segId, finalTrans, /*isFinalTranslation=*/isFinalJob,
                                                               platform::monotonicMs());
            } else if (ok) {
                reconciler_.clearSegmentTranslationAndFinish(segId);
                changed = true;
            } else if (isFinalJob) {
                reconciler_.markSegmentTranslationDone(segId);
                changed = true;
                if (!err.empty() && err != "Cancelled") {
                    isErrorStatus_ = true;
                    statusText_ = err;
                }
            }
        }
        if (isFinalJob) contextAccumulator_.notifyFinalizedSegment(sessGen);
        if (changed) notifyUpdated();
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

void CaptionOrchestrator::submitTranslationActions(uint64_t gen,
                                                   const AppConfig& cfg,
                                                   const ResolvedCaptionRoute& route,
                                                   CaptionDisplayMode mode,
                                                   const std::vector<RealtimeSegmentAction>& actions) {
    if (dispatchCaptionTranslationActions(gen, cfg, route, mode, actions, stateMu_, reconciler_,
                                          specGate_, translationPool_, contextAccumulator_)) {
        notifyUpdated();
    }
}

void CaptionOrchestrator::handleRealtimeInterim(uint64_t gen, const std::string& interimText) {
    if (gen != sessionGen_.load(std::memory_order_acquire) ||
        !active_.load(std::memory_order_acquire) ||
        paused_.load(std::memory_order_acquire)) return;
    const auto mode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    const std::string glossary = contextAccumulator_.currentContext().glossary;
    const std::string repairedInterim = glossary.empty()
        ? interimText
        : applyGlossaryAsrTrapRepairs(interimText, glossary);

    AppConfig cfg;
    ResolvedCaptionRoute route;
    std::vector<RealtimeSegmentAction> actions;
    bool changed = false;
    double committedRatio = 0.0;
    const bool trackLocalCommit = useLocalSpeech_.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        cfg = cfgSnap_;
        route = cachedRoute_;
        warmingUp_ = false;
        isErrorStatus_ = false;
        changed = reconciler_.applyRealtimeInterim(
            repairedInterim, platform::monotonicMs(), routeSupportsTranslation(mode, routeResolved_, route), actions);
        if (trackLocalCommit) {
            committedRatio = reconciler_.computeTurnCommittedRatio(repairedInterim);
        }
    }
    if (trackLocalCommit) {
        localSpeechStream_.reportCommittedPrefixRatio(gen, committedRatio);
    }
    if (!changed) return;

    notifyUpdated();
    submitTranslationActions(gen, cfg, route, mode, actions);
}

void CaptionOrchestrator::handleRealtimeFinal(uint64_t gen, const std::string& finalText) {
    if (gen != sessionGen_.load(std::memory_order_acquire) ||
        !active_.load(std::memory_order_acquire) ||
        paused_.load(std::memory_order_acquire)) return;
    const auto mode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    const CaptionSessionContext ctxSnap = contextAccumulator_.currentContext();
    const std::string repairedFinal = ctxSnap.glossary.empty()
        ? finalText
        : applyGlossaryAsrTrapRepairs(finalText, ctxSnap.glossary);

    AppConfig cfg;
    ResolvedCaptionRoute route;
    std::vector<RealtimeSegmentAction> actions;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        cfg = cfgSnap_;
        route = cachedRoute_;
        warmingUp_ = false;
        isErrorStatus_ = false;
        const auto src = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
        statusText_ = formatDefaultCaptionListeningStatus(cfg, src, paused_.load(std::memory_order_acquire));
        actions = reconciler_.commitRealtimeFinal(
            repairedFinal, platform::monotonicMs(), routeSupportsTranslation(mode, routeResolved_, route));
    }
    if (actions.empty()) return;

    notifyUpdated();
    submitTranslationActions(gen, cfg, route, mode, actions);
}

void CaptionOrchestrator::handleRealtimeSessionBoundary(uint64_t gen) {
    if (gen != sessionGen_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire)) return;
    const auto mode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    AppConfig cfg;
    ResolvedCaptionRoute route;
    std::vector<RealtimeSegmentAction> sealed;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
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
    useRealtimeWs_.store(false, std::memory_order_release);
    fallbackPipeline_.resetVad();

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
    signalCtrlWorker();
    notifyUpdated();
    if (!sealed.empty()) {
        submitTranslationActions(gen, cfg, route, mode, sealed);
    }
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
        routeResolved_ = false;
        wsFallbackForced_ = false;
        reconciler_.sealSessionForStop(platform::monotonicMs());
        specGate_.clear();
        isErrorStatus_ = false;
        warmingUp_ = false;
        statusText_ = formatDefaultCaptionListeningStatus(cfg, src, false);
        configureTranslationPoolLocked();
    }
    translationPool_.resetSession(newGen);
    contextAccumulator_.startSession(newGen, cfg, src);
    fallbackPipeline_.resetForNewSession(newGen);
    localSpeechStream_.resetWindow();

    source_.store(static_cast<uint8_t>(src), std::memory_order_release);
    displayMode_.store(static_cast<uint8_t>(mode), std::memory_order_release);
    paused_.store(false, std::memory_order_release);
    useRealtimeWs_.store(false, std::memory_order_release);
    useLocalSpeech_.store(false, std::memory_order_release);
    hearingSpeech_.store(false, std::memory_order_release);
    active_.store(true, std::memory_order_release);
    signalCtrlWorker();
    notifyUpdated();
}

void CaptionOrchestrator::stopAsync() {
    const bool wasActive = active_.exchange(false, std::memory_order_acq_rel);
    paused_.store(false, std::memory_order_release);
    useRealtimeWs_.store(false, std::memory_order_release);
    useLocalSpeech_.store(false, std::memory_order_release);
    hearingSpeech_.store(false, std::memory_order_release);
    const uint64_t newGen = sessionGen_.fetch_add(1, std::memory_order_acq_rel) + 1;
    translationPool_.resetSession(newGen);
    contextAccumulator_.stopSession(newGen);
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        if (sessionCancel_) sessionCancel_->store(true, std::memory_order_release);
        reconciler_.sealSessionForStop(platform::monotonicMs());
        specGate_.clear();
        warmingUp_ = false;
    }
    fallbackPipeline_.stopSession(newGen);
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

    if (paused) {
        hearingSpeech_.store(false, std::memory_order_release);
        if (useRealtimeWs_.load(std::memory_order_acquire)) {
            realtimeSession_.setPaused(true);
            handleRealtimeSessionBoundary(sessionGen_.load(std::memory_order_acquire));
        } else if (useLocalSpeech_.load(std::memory_order_acquire)) {
            localSpeechStream_.setPaused(true);
            handleRealtimeSessionBoundary(sessionGen_.load(std::memory_order_acquire));
        } else {
            fallbackPipeline_.flushVadToQueue();
        }
    } else if (useRealtimeWs_.load(std::memory_order_acquire)) {
        realtimeSession_.setPaused(false);
    } else if (useLocalSpeech_.load(std::memory_order_acquire)) {
        localSpeechStream_.setPaused(false);
    } else {
        fallbackPipeline_.resetVad();
    }

    contextAccumulator_.setPaused(paused);
    const auto src = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        cfgSnap_ = cfg;
        if (!paused && routeResolved_ && cachedRoute_.kind == CaptionRouteKind::Unconfigured) {
            isErrorStatus_ = true;
            statusText_ = std::string(trUtf8(resolveUiLanguage(cfg.uiLanguage), StrId::CapStatusNeedAiOrModel));
        } else {
            isErrorStatus_ = false;
            statusText_ = formatDefaultCaptionListeningStatus(cfg, src, paused);
        }
    }
    signalCtrlWorker();
    notifyUpdated();
}

void CaptionOrchestrator::setSource(AudioCaptureSource source, const AppConfig& cfg) {
    source_.store(static_cast<uint8_t>(source), std::memory_order_release);
    contextAccumulator_.setSource(source);
    hearingSpeech_.store(false, std::memory_order_release);
    if (useRealtimeWs_.load(std::memory_order_acquire)) {
        realtimeSession_.flushActiveSpeech();
        pushRealtimeContext(CaptionSessionContext{});
        handleRealtimeSessionBoundary(sessionGen_.load(std::memory_order_acquire));
    } else if (useLocalSpeech_.load(std::memory_order_acquire)) {
        localSpeechStream_.flushActiveSpeech();
        handleRealtimeSessionBoundary(sessionGen_.load(std::memory_order_acquire));
    }
    fallbackPipeline_.resetVad();
    const bool isP = paused_.load(std::memory_order_acquire);
    if (active_.load(std::memory_order_acquire)) {
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            cfgSnap_ = cfg;
            if (!warmingUp_) { isErrorStatus_ = false; statusText_ = formatDefaultCaptionListeningStatus(cfg, source, isP); }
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
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        cfgSnap_ = cfg;
        cfgSnap = cfgSnap_;
        routeSnap = cachedRoute_;
        if (mode == CaptionDisplayMode::OriginalOnly) {
            specGate_.clear();
            reconciler_.finishNonActiveStreamingSegments();
        } else if (prev == CaptionDisplayMode::OriginalOnly && isAct) {
            backfill = reconciler_.collectUntranslatedRecent(4);
        }
    }
    if (mode == CaptionDisplayMode::OriginalOnly) {
        translationPool_.resetSession(gen);
    } else if (!backfill.empty()) {
        submitTranslationActions(gen, cfgSnap, routeSnap, mode, backfill);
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

    bool aiChanged = false;
    bool targetLangChanged = false;
    bool srcLangsChanged = false;
    bool uiLangChanged = false;
    std::vector<RealtimeSegmentAction> backfill;
    ResolvedCaptionRoute routeSnap;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        aiChanged = (cfg.ai != cfgSnap_.ai);
        targetLangChanged = (cfg.targetLanguage != cfgSnap_.targetLanguage);
        srcLangsChanged = (cfg.sourceLanguages != cfgSnap_.sourceLanguages);
        uiLangChanged = (cfg.uiLanguage != cfgSnap_.uiLanguage);
        cfgSnap_ = cfg;

        if (aiChanged) {
            routeResolved_ = false;
            wsFallbackForced_ = false;
            specGate_.clear();
        }
        if (aiChanged || targetLangChanged || srcLangsChanged) {
            configureTranslationPoolLocked();
        }
        if (uiLangChanged && isAct && !warmingUp_ && !isErrorStatus_) {
            statusText_ = formatDefaultCaptionListeningStatus(cfg, wantSrc, paused_.load(std::memory_order_acquire));
        }
        routeSnap = cachedRoute_;
        if (isAct && targetLangChanged && !modeChanged && wantMode != CaptionDisplayMode::OriginalOnly) {
            specGate_.clear();
            backfill = reconciler_.collectUntranslatedRecent(4);
        }
    }

    contextAccumulator_.updateConfig(cfg);

    const uint64_t gen = sessionGen_.load(std::memory_order_acquire);
    if (isAct && targetLangChanged) {
        translationPool_.resetSession(gen);
    }
    if (srcChanged) setSource(wantSrc, cfg);
    if (modeChanged) setDisplayMode(wantMode, cfg);

    if (isAct && targetLangChanged && !modeChanged && !backfill.empty() && !aiChanged) {
        submitTranslationActions(gen, cfg, routeSnap, wantMode, backfill);
    }
    if (isAct && aiChanged) {
        signalCtrlWorker();
    }
    if ((aiChanged || targetLangChanged || srcLangsChanged || uiLangChanged) && !srcChanged && !modeChanged) {
        notifyUpdated();
    }
}

void CaptionOrchestrator::clearTranscript() {
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        reconciler_.clear();
        specGate_.clear();
    }
    contextAccumulator_.clearContext();
    if (useRealtimeWs_.load(std::memory_order_acquire)) {
        realtimeSession_.updateSessionContext({}, {});
    }
    notifyUpdated();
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
            if (capRunning) { capture_.stop(); capRunning = false; }
            if (rtRunning) {
                useRealtimeWs_.store(false, std::memory_order_release);
                realtimeSession_.stop();
                rtRunning = false;
                rtSig.clear();
            }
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
                if (gen == sessionGen_.load(std::memory_order_acquire) &&
                    active_.load(std::memory_order_acquire)) {
                    const bool wantLocalSpeech = (route.kind == CaptionRouteKind::TwoStageLocalSpeech);
                    const bool needWarmup = wantLocalSpeech && !localSpeechStream_.isSpeechRuntimeRunning();
                    {
                        std::lock_guard<std::mutex> lk(stateMu_);
                        cachedRoute_ = route;
                        routeResolved_ = true;
                        fallbackPipeline_.setLocalOnly(isLocalFallbackCaptionRoute(route.kind));
                        providerBadge_ = route.providerBadge;
                        isErrorStatus_ = (route.kind == CaptionRouteKind::Unconfigured);
                        warmingUp_ = needWarmup;
                        if (isErrorStatus_) {
                            statusText_ = std::string(
                                trUtf8(resolveUiLanguage(cfg.uiLanguage), StrId::CapStatusNeedAiOrModel));
                        } else if (needWarmup) {
                            statusText_ = trFmtUtf8(resolveUiLanguage(cfg.uiLanguage),
                                                    StrId::CapStatusWarmingModelFmt,
                                                    route.localSpeechModel.displayName);
                        } else {
                            statusText_ = formatDefaultCaptionListeningStatus(cfg, wantSource, wantPaused);
                        }
                    }
                    if (wantLocalSpeech) {
                        localSpeechStream_.configureSession(gen, cfg, route.localSpeechModel, cancelSnap, needWarmup);
                        localSpeechStream_.updatePromptHint(contextAccumulator_.currentContext().formatForAsrPrompt());
                        localSpeechStream_.setPaused(wantPaused);
                        useLocalSpeech_.store(true, std::memory_order_release);
                    } else if (useLocalSpeech_.exchange(false, std::memory_order_acq_rel)) {
                        localSpeechStream_.requestStopAndUnload(gen);
                    }
                    notifyUpdated();
                }
            } else if (route.kind == CaptionRouteKind::TwoStageLocalSpeech &&
                       active_.load(std::memory_order_acquire) &&
                       gen == sessionGen_.load(std::memory_order_acquire)) {
                localSpeechStream_.configureSession(gen, cfg, route.localSpeechModel, cancelSnap, /*requestWarmup=*/false);
                localSpeechStream_.setPaused(wantPaused);
                useLocalSpeech_.store(true, std::memory_order_release);
            } else if (useLocalSpeech_.exchange(false, std::memory_order_acq_rel)) {
                localSpeechStream_.requestStopAndUnload(gen);
            }

            const bool wantRealtime = !forcedFallback && isRealtimeRouteKind(route.kind);
            const std::string wantRtSig = wantRealtime
                ? (std::to_string(static_cast<int>(route.kind)) + "|" + route.primaryEndpoint + "|" + route.primaryApiKey)
                : std::string{};

            if (wantRealtime && active_.load(std::memory_order_acquire) &&
                gen == sessionGen_.load(std::memory_order_acquire)) {
                if (!rtRunning || rtGen != gen || rtSig != wantRtSig) {
                    if (rtRunning) {
                        useRealtimeWs_.store(false, std::memory_order_release);
                        realtimeSession_.stop();
                        rtRunning = false;
                    }
                    const CaptionSessionContext initCtx = contextAccumulator_.currentContext();
                    RealtimeSessionConfig rcfg;
                    rcfg.kind = (route.kind == CaptionRouteKind::RealtimeGeminiLive)
                        ? RealtimeStreamKind::GeminiLiveTranscribe
                        : RealtimeStreamKind::OpenAiRealtimeTranscribe;
                    rcfg.endpoint = route.primaryEndpoint;
                    rcfg.apiKey = route.primaryApiKey;
                    if (rcfg.kind == RealtimeStreamKind::GeminiLiveTranscribe) {
                        rcfg.initialPromptHint = initCtx.formatForCloudVocabulary();
                    } else {
                        rcfg.initialPromptHint = initCtx.formatForAsrPrompt();
                    }

                    RealtimeCaptionCallbacks rcbs;
                    rcbs.onInterimTranscript = [this, gen](const std::string& t) { handleRealtimeInterim(gen, t); };
                    rcbs.onFinalTranscript   = [this, gen](const std::string& t) { handleRealtimeFinal(gen, t); };
                    rcbs.onStatus = [this, gen](const std::string& st, bool isErr) {
                        if (gen != sessionGen_.load(std::memory_order_acquire)) return;
                        {
                            std::lock_guard<std::mutex> lk(stateMu_);
                            isErrorStatus_ = isErr;
                            if (!st.empty()) statusText_ = st;
                        }
                        notifyUpdated();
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
                    useRealtimeWs_.store(true, std::memory_order_release);
                }
            } else if (rtRunning) {
                useRealtimeWs_.store(false, std::memory_order_release);
                realtimeSession_.stop();
                rtRunning = false;
                rtSig.clear();
            }

            if (active_.load(std::memory_order_acquire) &&
                gen == sessionGen_.load(std::memory_order_acquire)) {
                if (!capRunning) {
                    capRunning = capture_.start(
                        wantSource,
                        [this](const int16_t* pcm, size_t count, float /*meter*/) {
                            if (!active_.load(std::memory_order_acquire) ||
                                paused_.load(std::memory_order_acquire)) return;
                            if (useRealtimeWs_.load(std::memory_order_acquire)) {
                                realtimeSession_.pushPcm16(pcm, count);
                                hearingSpeech_.store(realtimeSession_.isHearingSpeech(), std::memory_order_release);
                                return;
                            }
                            const bool accept = active_.load(std::memory_order_acquire) &&
                                                !paused_.load(std::memory_order_acquire);
                            if (useLocalSpeech_.load(std::memory_order_acquire)) {
                                hearingSpeech_.store(localSpeechStream_.pushPcm16(pcm, count, accept),
                                                     std::memory_order_release);
                                return;
                            }
                            hearingSpeech_.store(fallbackPipeline_.feedPcm16(pcm, count, accept),
                                                 std::memory_order_release);
                        },
                        [this](const std::string& errMsg) {
                            { std::lock_guard<std::mutex> lk(stateMu_); statusText_ = errMsg; isErrorStatus_ = true; }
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
