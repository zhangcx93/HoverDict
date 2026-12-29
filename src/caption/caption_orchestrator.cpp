#include "caption/caption_orchestrator.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"
#include "common/fs_utils.h"
#include "common/i18n.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <chrono>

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
std::vector<RealtimeSegmentAction> collectAndMarkBackfill(CaptionReconciler& rec, CaptionDisplayMode mode,
                                                          const ResolvedCaptionRoute& route) {
    auto out = rec.collectUntranslatedRecent(6);
    if (routeSupportsTranslation(mode, true, route))
        for (const auto& act : out) rec.markSegmentStreaming(act.segId);
    return out;
}

} // namespace

CaptionOrchestrator::CaptionOrchestrator() {
    sessionCancel_ = std::make_shared<std::atomic<bool>>(false);
    clearCancel_ = std::make_shared<std::atomic<bool>>(false);
    wireWorkerRetirementCallbacks();
    wireFallbackCallbacks();
    wireLocalSpeechCallbacks();
}

void CaptionOrchestrator::wireWorkerRetirementCallbacks() {
    auto onRetire = [this]() {
        subEngineRetireSeq_.fetch_add(1, std::memory_order_acq_rel);
        { std::lock_guard<std::mutex> clk(ctrlMu_); }
        ctrlCv_.notify_all();
    };
    translationPool_.setOnWorkerRetired(onRetire); contextAccumulator_.setOnWorkerRetired(onRetire);
    localSpeechStream_.setOnWorkerRetired(onRetire); fallbackPipeline_.setOnWorkerRetired(onRetire);
}
void CaptionOrchestrator::reapCtrlRetired() { reapRetiredCaptionThreads(ctrlMu_, ctrlRetired_); }
void CaptionOrchestrator::reapAllSubEngines() {
    translationPool_.reapRetiredThreads(); contextAccumulator_.reapRetiredThreads();
    localSpeechStream_.reapRetiredThreads(); fallbackPipeline_.reapRetiredThreads();
}
bool CaptionOrchestrator::hasLiveSubEngineWorkers() const {
    return translationPool_.liveWorkerCount() > 0 || contextAccumulator_.hasLiveWorkers() ||
           localSpeechStream_.hasLiveWorkers() || fallbackPipeline_.hasLiveWorkers();
}
bool CaptionOrchestrator::hasUnreapedSubEngineWorkers() const {
    return translationPool_.hasUnreapedWorkers() || contextAccumulator_.hasUnreapedWorkers() ||
           localSpeechStream_.hasUnreapedWorkers() || fallbackPipeline_.hasUnreapedWorkers();
}
size_t CaptionOrchestrator::debugTotalLiveThreadsForTests() const {
    size_t n = 0;
    { std::lock_guard<std::mutex> clk(ctrlMu_); if (ctrlWorkerRunning_) ++n; }
    return n + translationPool_.liveWorkerCount() + fallbackPipeline_.liveWorkerCount() +
           (contextAccumulator_.hasLiveWorkers() ? 1u : 0u) +
           (localSpeechStream_.hasLiveWorkers() ? 1u : 0u) + (realtimeSession_.isRunning() ? 1u : 0u);
}
void CaptionOrchestrator::routeCapturedPcm(const int16_t* pcm, size_t count) {
    if (!pcm || count == 0 || !active_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) return;
    const auto sink = static_cast<ActiveAudioSink>(audioSink_.load(std::memory_order_acquire));
    if (sink == ActiveAudioSink::RealtimeWs) {
        realtimeSession_.pushPcm16(pcm, count);
        hearingSpeech_.store(realtimeSession_.isHearingSpeech(), std::memory_order_release);
    } else if (sink == ActiveAudioSink::LocalSpeech) {
        hearingSpeech_.store(localSpeechStream_.pushPcm16(pcm, count, true), std::memory_order_release);
    } else if (sink == ActiveAudioSink::Fallback) {
        hearingSpeech_.store(fallbackPipeline_.feedPcm16(pcm, count, true), std::memory_order_release);
    }
}
void CaptionOrchestrator::rotateClearCancelLocked() {
    clearEpoch_.fetch_add(1, std::memory_order_acq_rel);
    if (clearCancel_) clearCancel_->store(true, std::memory_order_release);
    clearCancel_ = std::make_shared<std::atomic<bool>>(false);
}

bool CaptionOrchestrator::canAcceptTranslationCallback(uint64_t sessGen) const {
    return !shuttingDown_.load(std::memory_order_acquire) && sessGen == sessionGen_.load(std::memory_order_acquire) &&
           active_.load(std::memory_order_acquire) &&
           static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire)) != CaptionDisplayMode::OriginalOnly;
}
bool CaptionOrchestrator::unloadIdleSpeechRuntime(uint64_t idleTimeoutMs) {
    bool ctrlRunning = false;
    { std::lock_guard<std::mutex> clk(ctrlMu_); ctrlRunning = ctrlWorkerRunning_; }
    if (!ctrlRunning) { reapCtrlRetired(); reapAllSubEngines(); }
    const bool triggered = localSpeechStream_.unloadIfIdle(idleTimeoutMs);
    if (triggered && !active_.load(std::memory_order_acquire)) signalCtrlWorker(true);
    return triggered;
}

CaptionOrchestrator::~CaptionOrchestrator() {
    shuttingDown_.store(true, std::memory_order_release);
    shutdownBlocking();
    { std::lock_guard<std::mutex> clk(ctrlMu_); ctrlExit_ = true; }
    ctrlCv_.notify_all();
    { std::unique_lock<std::mutex> clk(ctrlMu_); ctrlDoneCv_.wait(clk, [&]() { return !ctrlWorkerRunning_; }); }
    reapCtrlRetired();
    if (ctrlWorker_.joinable()) ctrlWorker_.join();
    fallbackPipeline_.shutdownWorkers();
    localSpeechStream_.shutdownWorker();
    reapAllSubEngines();
    translationPool_.setOnWorkerRetired({}); contextAccumulator_.setOnWorkerRetired({});
    localSpeechStream_.setOnWorkerRetired({}); fallbackPipeline_.setOnWorkerRetired({});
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
            errorState_.recordAsr(st, false); isErrorStatus_ = true; statusText_ = st;
        } else {
            errorState_.clearAsr(); isErrorStatus_ = false;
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
        std::lock_guard<std::mutex> lk(stateMu_);
        out.gen = sessionGen_.load(std::memory_order_acquire);
        out.clearEpoch = clearEpoch_.load(std::memory_order_acquire);
        out.active = active_.load(std::memory_order_acquire);
        out.displayMode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
        out.cfg = cfgSnap_; out.modelMgr = modelMgr_; out.prepareLocalLlm = prepareLocalLlm_;
        out.cancelFlag = clearCancel_; out.routeResolved = routeResolved_;
        if (routeResolved_) out.route = cachedRoute_;
        return true;
    };
    fcbs.cacheResolvedRoute = [this](uint64_t gen, const ResolvedCaptionRoute& resolved) {
        ResolvedCaptionRoute route = resolved;
        std::lock_guard<std::mutex> lk(stateMu_);
        if (gen != sessionGen_.load(std::memory_order_acquire)) return;
        if (wsFallbackForced_) applyForcedRestCaptionFallback(route);
        cachedRoute_ = route; routeResolved_ = true;
        fallbackPipeline_.setLocalOnly(isLocalFallbackCaptionRoute(route.kind));
        providerBadge_ = route.providerBadge;
    };
    fcbs.withReconciler = [this](uint64_t gen, bool clearWarmingUp, const std::function<void(CaptionReconciler&)>& fn) {
        std::lock_guard<std::mutex> lk(stateMu_);
        if (gen != sessionGen_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire) ||
            fallbackPipeline_.isCurrentCallbackCancelled(clearEpoch_.load(std::memory_order_acquire))) return false;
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
            if (fallbackPipeline_.isCurrentCallbackCancelled(clearEpoch_.load(std::memory_order_acquire))) return;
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
                    route.kind == CaptionRouteKind::SinglePassLocalOmni) errorState_.clearTranslation();
                isErrorStatus_ = false;
                statusText_ = formatDefaultCaptionListeningStatus(cfg, src, paused_.load(std::memory_order_acquire));
            } else if (!res.errorMessage.empty() && res.errorMessage != "Cancelled") {
                errorState_.recordAsr(res.errorMessage, false);
                isErrorStatus_ = true; statusText_ = res.errorMessage;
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
        outAsrHint.clear(); outPriorTail.clear();
        if (shuttingDown_.load(std::memory_order_acquire) || gen != sessionGen_.load(std::memory_order_acquire)) return;
        outAsrHint = contextAccumulator_.currentContext().formatForAsrPrompt();
        std::lock_guard<std::mutex> lk(stateMu_);
        outPriorTail = reconciler_.buildAsrContinuationPrompt(160, 0, platform::monotonicMs());
    };
    localSpeechStream_.setCallbacks(std::move(lcbs));
}

void CaptionOrchestrator::attach(ModelManager* modelMgr, PrepareLocalLlmFn prepareLocalLlm,
                                 SnapshotUpdatedFn onUpdated, IScreenCapture* screenCapture) {
    { std::lock_guard<std::mutex> nlk(notifyCbMu_); onUpdated_ = std::move(onUpdated); }
    PrepareLocalLlmFn ctxPrep;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        modelMgr_ = modelMgr; ctxPrep = prepareLocalLlm_ = std::move(prepareLocalLlm);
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
                   (translationPool_.hasActiveWork() || fallbackPipeline_.hasActiveWork() || localSpeechStream_.hasActiveWork());
        },
        [this](uint64_t sessGen, const CaptionSessionContext& ctx) {
            if (!shuttingDown_.load(std::memory_order_acquire) && sessGen == sessionGen_.load(std::memory_order_acquire))
                pushRealtimeContext(ctx);
        });
}

void CaptionOrchestrator::pushRealtimeContext(const CaptionSessionContext& ctx) {
    if (static_cast<ActiveAudioSink>(audioSink_.load(std::memory_order_acquire)) != ActiveAudioSink::RealtimeWs) return;
    bool isGemini = false, liveTrans = false;
    { std::lock_guard<std::mutex> lk(stateMu_); isGemini = (cachedRoute_.kind == CaptionRouteKind::RealtimeGeminiLive); liveTrans = cfgSnap_.captionUseLiveTranslate; }
    // Keep pre-speech VisualWarmup strictly in Stage-2 `<scene>`; bias Stage-1 ASR only once speech-grounded.
    if (isGemini)
        realtimeSession_.updateSessionContext((ctx.speechGrounded || liveTrans) ? ctx.formatForCloudVocabulary() : std::string{}, {}, buildLiveTranslateContextInstruction(ctx));
    else if (ctx.speechGrounded)
        realtimeSession_.updateSessionContext(ctx.formatForAsrPrompt(), {});
}

void CaptionOrchestrator::configureTranslationPoolLocked() {
    const uint64_t cbEpoch = ++translationEpoch_;
    CaptionTranslateCallbacks tcbs;
    tcbs.prepareLocalLlm = prepareLocalLlm_;
    tcbs.onPartial = [this, cbEpoch](uint64_t sessGen, uint64_t segId, const std::string& partialTrans, bool isFinalJob) {
        if (!canAcceptTranslationCallback(sessGen)) return;
        const uint64_t rev = translationPool_.currentCallbackRevision();
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            if (cbEpoch != translationEpoch_) return;
            warmingUp_ = streamSameLang_ = false;
            changed = errorState_.clearTranslation() ||
                      reconciler_.updateSegmentTranslation(segId, partialTrans, isFinalJob, platform::monotonicMs(),
                                                           false, true, rev);
        }
        if (changed) notifyUpdated();
    };
    tcbs.onFinished = [this, cbEpoch](uint64_t sessGen, uint64_t segId, bool ok, const std::string& finalTrans,
                                      bool isFinalJob, const std::string& err) {
        if (!canAcceptTranslationCallback(sessGen)) return;
        const uint64_t rev = translationPool_.currentCallbackRevision();
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            if (cbEpoch != translationEpoch_) return;
            warmingUp_ = false;
            if (ok && !finalTrans.empty()) {
                streamSameLang_ = false;
                changed = errorState_.clearTranslation() ||
                          reconciler_.updateSegmentTranslation(segId, finalTrans, isFinalJob, platform::monotonicMs(),
                                                               true, false, rev);
            } else if (ok && err == "suppressed_echo") {
                streamSameLang_ = false; errorState_.clearTranslation();
                if (isFinalJob) reconciler_.markSegmentTranslationDone(segId);
                changed = true;
            } else if (ok) {
                streamSameLang_ = true; errorState_.clearTranslation();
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
    tcbs.onCommittedSplit = [this, cbEpoch](uint64_t sessGen, uint64_t segId, uint64_t prevMergeSegId,
                                            const std::string& prevMergeOrig, bool mergePrev,
                                            const std::vector<CaptionCommittedLine>& completed,
                                            const std::string& sentFullOrig, const std::string& sentTailOrig,
                                            const std::string& liveTrans, bool liveSameLang, bool isFinalJob,
                                            const std::string& targetLang, const std::string& model) {
        if (!canAcceptTranslationCallback(sessGen)) return;
        const uint64_t splitRev = translationPool_.currentCallbackRevision();
        AppConfig cfgSnap; ResolvedCaptionRoute routeSnap;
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
        if (!catchUpActions.empty())
            submitTranslationActions(sessGen, cfgSnap, routeSnap,
                                     static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire)),
                                     catchUpActions);
    };
    translationPool_.configure(cfgSnap_, std::move(tcbs));
}

uint64_t CaptionOrchestrator::signalCtrlWorker(bool spawnIfNeeded) {
    reapCtrlRetired();
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> clk(ctrlMu_);
        if (!ctrlWorkerRunning_) {
            if (!spawnIfNeeded || ctrlExit_) return ctrlAckSeq_;
            if (ctrlWorker_.joinable()) ctrlRetired_.push_back(std::move(ctrlWorker_));
            ctrlWorkerRunning_ = true;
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

void CaptionOrchestrator::notifyCtrlIfSpecPending() {
    if (!active_.load(std::memory_order_acquire)) return;
    bool pending = false;
    { std::lock_guard<std::mutex> lk(stateMu_); pending = (specGate_.nextPendingDueMs() != 0); }
    if (pending) ctrlCv_.notify_one();
}

void CaptionOrchestrator::submitTranslationActions(uint64_t gen, const AppConfig& cfg,
                                                   const ResolvedCaptionRoute& route, CaptionDisplayMode mode,
                                                   const std::vector<RealtimeSegmentAction>& actions) {
    if (dispatchCaptionTranslationActions(gen, cfg, route, mode, actions, stateMu_, reconciler_,
                                          specGate_, translationPool_, contextAccumulator_)) notifyUpdated();
    notifyCtrlIfSpecPending();
}

void CaptionOrchestrator::flushDueSpeculativeTranslations() {
    if (!active_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) return;
    const auto mode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    if (mode == CaptionDisplayMode::OriginalOnly) return;
    uint64_t gen = 0; AppConfig cfg; ResolvedCaptionRoute route;
    std::vector<RealtimeSegmentAction> dueActions;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        if (!routeResolved_ || !routeSupportsTranslation(mode, true, cachedRoute_)) return;
        const auto dueIds = specGate_.collectDueSegments(platform::monotonicMs());
        if (dueIds.empty()) return;
        gen = sessionGen_.load(std::memory_order_acquire); cfg = cfgSnap_; route = cachedRoute_;
        for (uint64_t sid : dueIds) {
            bool matched = false;
            for (const auto& s : reconciler_.segments()) {
                if (s.id != sid) continue;
                matched = true;
                if (s.streaming && !s.sameLanguage && !s.original.empty())
                    dueActions.push_back(RealtimeSegmentAction{ sid, s.original, {}, s.translation, false });
                else specGate_.erase(sid);
                break;
            }
            if (!matched) specGate_.erase(sid);
        }
    }
    if (!dueActions.empty()) submitTranslationActions(gen, cfg, route, mode, dueActions);
}

void CaptionOrchestrator::handleTurnUpdate(uint64_t gen, const CaptionTurnUpdate& update) {
    const auto mode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    AppConfig cfg; ResolvedCaptionRoute route;
    std::vector<RealtimeSegmentAction> actions;
    std::vector<uint64_t> sameLangCancelIds;
    bool stateMutated = false, turnSameLang = false;
    const std::string glossary = contextAccumulator_.currentContext().glossary;
    const uint64_t locEp = localSpeechStream_.activeCallbackEpoch();
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        if (gen != sessionGen_.load(std::memory_order_acquire) || (locEp != 0 && locEp < minLocalWindowEpoch_) ||
            !active_.load(std::memory_order_acquire) || paused_.load(std::memory_order_acquire)) return;
        cfg = cfgSnap_; route = cachedRoute_; warmingUp_ = false;
        const bool clearedErr = errorState_.clearAsr() ||
                                (update.hasNativeTranslation && errorState_.clearTranslation());
        isErrorStatus_ = false;
        if (update.isFinal)
            statusText_ = formatDefaultCaptionListeningStatus(
                cfg, static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire)), false);
        if (mode != CaptionDisplayMode::OriginalOnly) {
            const std::string probe = sanitizeCaptionTranscript(update.fullText, !update.isFinal, false, true);
            if (!probe.empty())
                turnSameLang = evaluateCaptionTurnSameLanguage(
                    update.detectedLanguageCode, cfg.targetLanguage,
                    reconciler_.withActiveMergedTurnPrefix(update.turnId, probe), update.isFinal, streamSameLang_);
            if (update.hasNativeTranslation && !trimAscii(update.nativeTranslation).empty())
                turnSameLang = streamSameLang_ = false;
        }
        const uint64_t nowMs = platform::monotonicMs();
        const size_t prevSegs = reconciler_.segments().size();
        const bool prevTailStreaming = !reconciler_.segments().empty() && reconciler_.segments().back().streaming;
        const bool canTranslate = !turnSameLang && routeSupportsTranslation(mode, routeResolved_, route);
        const bool changed = reconciler_.applyTurnUpdate(update, nowMs, canTranslate, actions, glossary, turnSameLang);
        if (turnSameLang) {
            for (const auto& act : actions)
                if (act.segId != 0) { specGate_.erase(act.segId); sameLangCancelIds.push_back(act.segId); }
            actions.clear();
        } else if (canTranslate) {
            for (uint64_t sid : specGate_.collectDueSegments(nowMs)) {
                bool queued = false;
                for (const auto& a : actions) if (a.segId == sid) { queued = true; break; }
                if (!queued) {
                    const std::string curOrig = reconciler_.segmentOriginal(sid);
                    if (!curOrig.empty()) actions.push_back(RealtimeSegmentAction{ sid, curOrig, {}, {}, false });
                }
            }
        }
        const bool curTailStreaming = !reconciler_.segments().empty() && reconciler_.segments().back().streaming;
        stateMutated = clearedErr || changed || !actions.empty() || !sameLangCancelIds.empty() ||
                       reconciler_.segments().size() != prevSegs || prevTailStreaming != curTailStreaming;
    }
    if (!stateMutated) return;

    for (uint64_t sid : sameLangCancelIds) translationPool_.cancelSegment(gen, sid, update.isFinal);
    if ((update.hasNativeTranslation || turnSameLang) && update.isFinal)
        contextAccumulator_.notifyFinalizedSegment(gen);
    const bool notifiedByTrans = !actions.empty() &&
        dispatchCaptionTranslationActions(gen, cfg, route, mode, actions, stateMu_, reconciler_,
                                          specGate_, translationPool_, contextAccumulator_);
    if (!actions.empty()) notifyCtrlIfSpecPending();
    if (!notifiedByTrans) notifyUpdated();
}

void CaptionOrchestrator::handleRealtimeSessionBoundary(uint64_t gen) {
    const auto mode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    AppConfig cfg; ResolvedCaptionRoute route;
    std::vector<RealtimeSegmentAction> sealed;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        if (gen != sessionGen_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire)) return;
        cfg = cfgSnap_; route = cachedRoute_;
        sealed = reconciler_.sealOpenRealtimeTurn(
            platform::monotonicMs(), routeSupportsTranslation(mode, routeResolved_, route));
    }
    if (!sealed.empty()) { notifyUpdated(); submitTranslationActions(gen, cfg, route, mode, sealed); }
}

void CaptionOrchestrator::handleRealtimeFallbackToRest(uint64_t gen, const std::string& reason) {
    if (gen != sessionGen_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire)) return;
    audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::None), std::memory_order_release);
    fallbackPipeline_.resetVad();
    const std::vector<int16_t> rescuedPcm = realtimeSession_.drainPendingPcm16();

    const auto mode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    AppConfig cfg; ResolvedCaptionRoute route;
    std::vector<RealtimeSegmentAction> sealed;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        wsFallbackForced_ = true;
        applyForcedRestCaptionFallback(cachedRoute_);
        providerBadge_ = cachedRoute_.providerBadge;
        fallbackPipeline_.setLocalOnly(isLocalFallbackCaptionRoute(cachedRoute_.kind));
        cfg = cfgSnap_; route = cachedRoute_;
        sealed = reconciler_.sealOpenRealtimeTurn(platform::monotonicMs(), routeSupportsTranslation(mode, true, route));
        logInfo("CaptionOrchestrator: switched to pipelined REST fallback [" + providerBadge_ + "] (" + reason + ")");
    }
    if (!rescuedPcm.empty()) fallbackPipeline_.feedPcm16(rescuedPcm.data(), rescuedPcm.size(), true);
    audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::Fallback), std::memory_order_release);
    signalCtrlWorker();
    notifyUpdated();
    if (!sealed.empty()) submitTranslationActions(gen, cfg, route, mode, sealed);
}

void CaptionOrchestrator::start(const AppConfig& cfg) {
    const AudioCaptureSource src = parseAudioCaptureSource(cfg.captionSource);
    const CaptionDisplayMode mode = parseCaptionDisplayMode(cfg.captionDisplayMode);
    const uint64_t newGen = sessionGen_.fetch_add(1, std::memory_order_acq_rel) + 1;
    localSpeechStream_.resetWindow();

    auto newCancel = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        if (sessionCancel_) sessionCancel_->store(true, std::memory_order_release);
        sessionCancel_ = newCancel;
        rotateClearCancelLocked();
        minLocalWindowEpoch_ = localSpeechStream_.currentWindowEpoch();
        cfgSnap_ = cfg;
        routeResolved_ = wsFallbackForced_ = forceAsrReconnect_ = false;
        pendingBackfillOnRouteResolve_ = streamSameLang_ = isErrorStatus_ = warmingUp_ = false;
        reconciler_.sealSessionForStop(platform::monotonicMs());
        specGate_.clear(); mergeRetrySegIds_.clear(); errorState_.clearAll();
        statusText_ = formatDefaultCaptionListeningStatus(cfg, src, false);
        configureTranslationPoolLocked();
    }
    translationPool_.resetSession(newGen);
    contextAccumulator_.startSession(newGen, cfg, src);
    fallbackPipeline_.resetSession(newGen);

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
    localSpeechStream_.requestStopAndUnload(newGen);
    translationPool_.stopSession(newGen);
    contextAccumulator_.stopSession(newGen);
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        if (sessionCancel_) sessionCancel_->store(true, std::memory_order_release);
        rotateClearCancelLocked();
        minLocalWindowEpoch_ = localSpeechStream_.currentWindowEpoch();
        forceAsrReconnect_ = pendingBackfillOnRouteResolve_ = streamSameLang_ = warmingUp_ = false;
        reconciler_.sealSessionForStop(platform::monotonicMs());
        specGate_.clear(); mergeRetrySegIds_.clear();
    }
    fallbackPipeline_.stopSession(newGen);
    bool ctrlRunning = false;
    { std::lock_guard<std::mutex> clk(ctrlMu_); ctrlRunning = ctrlWorkerRunning_; }
    const bool needCtrl = ctrlRunning || hasLiveSubEngineWorkers() || hasUnreapedSubEngineWorkers() ||
                          capture_.isRunning() || realtimeSession_.isRunning();
    signalCtrlWorker(needCtrl);
    if (wasActive) notifyUpdated();
}

void CaptionOrchestrator::shutdownBlocking() {
    stopAsync();
    { std::unique_lock<std::mutex> clk(ctrlMu_); ctrlDoneCv_.wait(clk, [&]() { return !ctrlWorkerRunning_; }); }
    reapCtrlRetired();
    capture_.stop(); realtimeSession_.stop();
    translationPool_.shutdownBlocking(); contextAccumulator_.shutdownBlocking();
    fallbackPipeline_.shutdownBlocking(); localSpeechStream_.shutdownBlocking();
    reapAllSubEngines();
}

void CaptionOrchestrator::setPaused(bool paused, const AppConfig& cfg) {
    if (!active_.load(std::memory_order_acquire) || paused_.exchange(paused, std::memory_order_acq_rel) == paused) return;
    const auto sink = static_cast<ActiveAudioSink>(audioSink_.load(std::memory_order_acquire));
    if (paused) {
        hearingSpeech_.store(false, std::memory_order_release);
        if (sink == ActiveAudioSink::RealtimeWs) {
            realtimeSession_.setPaused(true); handleRealtimeSessionBoundary(sessionGen_.load(std::memory_order_acquire));
        } else if (sink == ActiveAudioSink::LocalSpeech) {
            localSpeechStream_.setPaused(true); handleRealtimeSessionBoundary(sessionGen_.load(std::memory_order_acquire));
        } else if (sink == ActiveAudioSink::Fallback) fallbackPipeline_.flushVadToQueue();
    } else if (sink == ActiveAudioSink::RealtimeWs) realtimeSession_.setPaused(false);
    else if (sink == ActiveAudioSink::LocalSpeech) localSpeechStream_.setPaused(false);
    else if (sink == ActiveAudioSink::Fallback) fallbackPipeline_.resetVad();

    contextAccumulator_.setPaused(paused);
    const auto src = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        cfgSnap_ = cfg;
        if (!paused && routeResolved_ && cachedRoute_.kind == CaptionRouteKind::Unconfigured) {
            statusText_ = std::string(trUtf8(resolveUiLanguage(cfg.uiLanguage), StrId::CapStatusNeedAiOrModel));
            isErrorStatus_ = true; errorState_.recordAsr(statusText_, true);
        } else {
            if (!errorState_.asrUnconfigured) errorState_.clearAsr();
            isErrorStatus_ = false; statusText_ = formatDefaultCaptionListeningStatus(cfg, src, paused);
        }
    }
    signalCtrlWorker();
    notifyUpdated();
}

void CaptionOrchestrator::setSource(AudioCaptureSource source, const AppConfig& cfg) {
    const auto prevSrc = static_cast<AudioCaptureSource>(
        source_.exchange(static_cast<uint8_t>(source), std::memory_order_acq_rel));
    if (prevSrc == source) { std::lock_guard<std::mutex> lk(stateMu_); cfgSnap_ = cfg; return; }

    contextAccumulator_.setSource(source);
    hearingSpeech_.store(false, std::memory_order_release);
    const auto sink = static_cast<ActiveAudioSink>(audioSink_.load(std::memory_order_acquire));
    if (sink == ActiveAudioSink::RealtimeWs) {
        realtimeSession_.flushActiveSpeech(); pushRealtimeContext(CaptionSessionContext{});
    } else if (sink == ActiveAudioSink::LocalSpeech) localSpeechStream_.flushActiveSpeech();
    else if (sink == ActiveAudioSink::Fallback) fallbackPipeline_.flushVadToQueue();
    else fallbackPipeline_.resetVad();

    if (active_.load(std::memory_order_acquire)) {
        const bool isP = paused_.load(std::memory_order_acquire);
        {
            std::lock_guard<std::mutex> lk(stateMu_);
            cfgSnap_ = cfg; streamSameLang_ = false;
            if (!warmingUp_) {
                if (!errorState_.asrUnconfigured) errorState_.clearAsr();
                isErrorStatus_ = false; statusText_ = formatDefaultCaptionListeningStatus(cfg, source, isP);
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
    AppConfig cfgSnap; ResolvedCaptionRoute routeSnap;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        cfgSnap = cfgSnap_ = cfg; routeSnap = cachedRoute_;
        if (mode == CaptionDisplayMode::OriginalOnly) {
            pendingBackfillOnRouteResolve_ = false;
            errorState_.clearTranslation(); specGate_.clear();
            reconciler_.finishNonActiveStreamingSegments();
        } else if (prev == CaptionDisplayMode::OriginalOnly && isAct) {
            if (!routeResolved_) {
                if (!reconciler_.collectUntranslatedRecent(6).empty()) pendingBackfillOnRouteResolve_ = true;
            } else {
                backfill = collectAndMarkBackfill(reconciler_, mode, routeSnap);
            }
        }
    }
    if (mode == CaptionDisplayMode::OriginalOnly) translationPool_.stopSession(gen);
    else if (!backfill.empty()) submitTranslationActions(gen, cfgSnap, routeSnap, mode, backfill);
    if (isAct && routeSnap.kind == CaptionRouteKind::RealtimeGeminiLive && cfgSnap.captionUseLiveTranslate &&
        (prev == CaptionDisplayMode::OriginalOnly) != (mode == CaptionDisplayMode::OriginalOnly)) signalCtrlWorker();
    notifyUpdated();
}

void CaptionOrchestrator::updateConfig(const AppConfig& cfg) {
    const AudioCaptureSource wantSrc = parseAudioCaptureSource(cfg.captionSource);
    const CaptionDisplayMode wantMode = parseCaptionDisplayMode(cfg.captionDisplayMode);
    const auto curSrc = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
    const auto curMode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    const bool srcChanged = (wantSrc != curSrc), modeChanged = (wantMode != curMode);
    const bool isAct = active_.load(std::memory_order_acquire);

    bool aiChanged = false, targetLangChanged = false, srcLangsChanged = false;
    bool uiLangChanged = false, liveTranslateChanged = false, routeReadySnap = false;
    const bool setDisplayModeWillBackfill = modeChanged && (curMode == CaptionDisplayMode::OriginalOnly);
    std::vector<RealtimeSegmentAction> backfill;
    ResolvedCaptionRoute routeSnap;
    const uint64_t gen = sessionGen_.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        const bool activeSpeechDeleted = isAct && routeResolved_ &&
            cachedRoute_.kind == CaptionRouteKind::TwoStageLocalSpeech &&
            cachedRoute_.externalSpeechEndpoint.empty() && !cachedRoute_.localSpeechModel.modelPath.empty() &&
            !fileExistsUtf8(resolvePathUtf8(cachedRoute_.localSpeechModel.modelPath));
        aiChanged = (cfg.ai != cfgSnap_.ai) || activeSpeechDeleted;
        targetLangChanged = (cfg.targetLanguage != cfgSnap_.targetLanguage);
        srcLangsChanged = (cfg.sourceLanguages != cfgSnap_.sourceLanguages);
        uiLangChanged = (cfg.uiLanguage != cfgSnap_.uiLanguage);
        liveTranslateChanged = (cfg.captionUseLiveTranslate != cfgSnap_.captionUseLiveTranslate);
        cfgSnap_ = cfg;

        if (aiChanged || liveTranslateChanged) errorState_.clearAll();
        if (aiChanged || targetLangChanged) streamSameLang_ = false;
        if (aiChanged) {
            routeResolved_ = wsFallbackForced_ = false; specGate_.clear();
            if (isAct && wantMode != CaptionDisplayMode::OriginalOnly) pendingBackfillOnRouteResolve_ = true;
        }
        if (aiChanged || targetLangChanged || srcLangsChanged) configureTranslationPoolLocked();
        if (isAct && (aiChanged || targetLangChanged)) translationPool_.resetSession(gen);
        if (uiLangChanged && isAct && !warmingUp_ && !isErrorStatus_)
            statusText_ = formatDefaultCaptionListeningStatus(cfg, wantSrc, paused_.load(std::memory_order_acquire));

        routeSnap = cachedRoute_; routeReadySnap = routeResolved_;
        if (targetLangChanged) {
            specGate_.clear();
            const bool backfillHere = isAct && !setDisplayModeWillBackfill && (wantMode != CaptionDisplayMode::OriginalOnly);
            const bool canStreamTrans = backfillHere && routeReadySnap && routeSupportsTranslation(wantMode, true, routeSnap);
            backfill = reconciler_.prepareTargetLanguageRetranslate(backfillHere ? 6u : 0u, canStreamTrans);
            if (backfillHere && !routeReadySnap) { pendingBackfillOnRouteResolve_ = true; backfill.clear(); }
        }
    }

    contextAccumulator_.updateConfig(cfg);
    if (isAct && aiChanged) fallbackPipeline_.resetSession(gen);
    if (srcChanged) setSource(wantSrc, cfg);
    if (modeChanged) setDisplayMode(wantMode, cfg);

    if (isAct && targetLangChanged && !setDisplayModeWillBackfill && !backfill.empty() && routeReadySnap)
        submitTranslationActions(gen, cfg, routeSnap, wantMode, backfill);
    if (isAct && (aiChanged || ((liveTranslateChanged || (targetLangChanged && cfg.captionUseLiveTranslate)) &&
                                routeSnap.kind == CaptionRouteKind::RealtimeGeminiLive))) signalCtrlWorker();
    if ((aiChanged || liveTranslateChanged || targetLangChanged || srcLangsChanged || uiLangChanged) &&
        !srcChanged && !modeChanged) notifyUpdated();
}

void CaptionOrchestrator::clearTranscript() {
    const uint64_t gen = sessionGen_.load(std::memory_order_acquire);
    const auto src = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
    const bool isP = paused_.load(std::memory_order_acquire);
    localSpeechStream_.resetWindow();
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        rotateClearCancelLocked();
        minLocalWindowEpoch_ = localSpeechStream_.currentWindowEpoch();
        pendingBackfillOnRouteResolve_ = streamSameLang_ = false;
        reconciler_.clear(); specGate_.clear(); mergeRetrySegIds_.clear();
        errorState_.clearTranslation(); errorState_.suppressedKey.clear();
        if (!errorState_.asrUnconfigured) {
            errorState_.clearAsr(); isErrorStatus_ = false;
            statusText_ = formatDefaultCaptionListeningStatus(cfgSnap_, src, isP);
        }
    }
    realtimeSession_.discardOpenTurn();
    translationPool_.resetSession(gen);
    fallbackPipeline_.resetSession(gen);
    contextAccumulator_.clearContext();
    if (static_cast<ActiveAudioSink>(audioSink_.load(std::memory_order_acquire)) == ActiveAudioSink::RealtimeWs)
        realtimeSession_.updateSessionContext({}, {});
    notifyUpdated();
}

void CaptionOrchestrator::retryAfterError(const AppConfig& cfg) {
    const uint64_t gen = sessionGen_.load(std::memory_order_acquire);
    const bool isAct = active_.load(std::memory_order_acquire);
    const auto src = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
    const auto mode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    std::vector<RealtimeSegmentAction> backfill;
    AppConfig cfgSnap; ResolvedCaptionRoute routeSnap;
    bool needCtrl = false;
    {
        std::lock_guard<std::mutex> lk(stateMu_);
        cfgSnap = cfgSnap_ = cfg;
        const bool hadAsrErr = !errorState_.asrError.empty() || isErrorStatus_;
        const bool hadTransErr = !errorState_.translationError.empty();
        errorState_.clearAll(); isErrorStatus_ = false;
        statusText_ = formatDefaultCaptionListeningStatus(cfgSnap_, src, paused_.load(std::memory_order_acquire));
        routeSnap = cachedRoute_;
        if (isAct && !hadAsrErr && hadTransErr && routeResolved_ && routeSupportsTranslation(mode, true, routeSnap)) {
            specGate_.clear();
            backfill = collectAndMarkBackfill(reconciler_, mode, routeSnap);
        } else if (isAct && (hadAsrErr || !routeResolved_)) {
            routeResolved_ = wsFallbackForced_ = false; forceAsrReconnect_ = needCtrl = true;
            specGate_.clear();
            if (mode != CaptionDisplayMode::OriginalOnly) pendingBackfillOnRouteResolve_ = true;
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
                                        localSpeechStream_.hasActiveWork() || fallbackPipeline_.hasActiveWork());
    snap.source = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
    snap.displayMode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
    snap.meterLevel = (snap.active && !snap.paused) ? capture_.currentMeterLevel() : 0.0f;

    std::lock_guard<std::mutex> lk(stateMu_);
    snap.warmingUp = warmingUp_; snap.statusText = statusText_; snap.isErrorStatus = isErrorStatus_;
    errorState_.applyToSnapshot(snap, formatDefaultCaptionListeningStatus(cfgSnap_, snap.source, snap.paused));
    snap.providerBadge = providerBadge_; snap.lastSpeechMs = reconciler_.lastActivityMs();
    snap.segments.assign(reconciler_.segments().begin(), reconciler_.segments().end());
    return snap;
}

void CaptionOrchestrator::ctrlWorkerLoop() {
    bool capRunning = false, rtRunning = false;
    AudioCaptureSource capSource = AudioCaptureSource::System;
    uint64_t rtGen = 0;
    std::string rtSig;

    while (true) {
        uint64_t targetSeq = 0;
        bool specTimerWake = false;
        {
            uint64_t nextSpecDue = 0;
            if (active_.load(std::memory_order_acquire) && !paused_.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lk(stateMu_);
                nextSpecDue = specGate_.nextPendingDueMs();
            }
            std::unique_lock<std::mutex> clk(ctrlMu_);
            if (nextSpecDue > 0 && !ctrlExit_ && ctrlAckSeq_ >= ctrlReqSeq_) {
                const uint64_t now = platform::monotonicMs();
                if (now < nextSpecDue)
                    ctrlCv_.wait_for(clk, std::chrono::milliseconds(nextSpecDue - now),
                                     [&]() { return ctrlExit_ || ctrlAckSeq_ < ctrlReqSeq_; });
                if (!ctrlExit_ && ctrlAckSeq_ >= ctrlReqSeq_) specTimerWake = true;
            } else {
                ctrlCv_.wait(clk, [&]() { return ctrlExit_ || ctrlAckSeq_ < ctrlReqSeq_; });
            }
            if (ctrlExit_) break;
            targetSeq = ctrlReqSeq_;
        }
        if (specTimerWake) { flushDueSpeculativeTranslations(); continue; }

        const bool wantActive = active_.load(std::memory_order_acquire);
        const bool wantPaused = paused_.load(std::memory_order_acquire);
        const auto wantSource = static_cast<AudioCaptureSource>(source_.load(std::memory_order_acquire));
        const uint64_t gen = sessionGen_.load(std::memory_order_acquire);

        if (!wantActive) {
            audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::None), std::memory_order_release);
            if (capRunning) { capture_.stop(); capRunning = false; }
            if (rtRunning) { realtimeSession_.stop(); rtRunning = false; rtSig.clear(); }
        } else {
            AppConfig cfg; ModelManager* mgr = nullptr;
            bool needRoute = false, forcedFallback = false, forceReconnect = false;
            ResolvedCaptionRoute route;
            std::shared_ptr<std::atomic<bool>> cancelSnap;
            {
                std::lock_guard<std::mutex> lk(stateMu_);
                cfg = cfgSnap_; mgr = modelMgr_;
                needRoute = !routeResolved_; forcedFallback = wsFallbackForced_;
                forceReconnect = forceAsrReconnect_; forceAsrReconnect_ = false;
                route = cachedRoute_; cancelSnap = sessionCancel_;
            }

            bool needLocalWarmup = false;
            if (needRoute && mgr) {
                route = resolveCaptionRoute(cfg, *mgr);
                if (forcedFallback) applyForcedRestCaptionFallback(route);
                if (gen == sessionGen_.load(std::memory_order_acquire) && active_.load(std::memory_order_acquire)) {
                    needLocalWarmup = (route.kind == CaptionRouteKind::TwoStageLocalSpeech) &&
                                      route.externalSpeechEndpoint.empty() &&
                                      (forceReconnect || !localSpeechStream_.isSpeechRuntimeRunning());
                    const auto curDispMode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
                    std::vector<RealtimeSegmentAction> deferredBackfill;
                    {
                        std::lock_guard<std::mutex> lk(stateMu_);
                        cachedRoute_ = route; routeResolved_ = true;
                        fallbackPipeline_.setLocalOnly(isLocalFallbackCaptionRoute(route.kind));
                        providerBadge_ = route.providerBadge; warmingUp_ = needLocalWarmup;
                        if (route.kind == CaptionRouteKind::Unconfigured) {
                            statusText_ = std::string(trUtf8(resolveUiLanguage(cfg.uiLanguage), StrId::CapStatusNeedAiOrModel));
                            isErrorStatus_ = true; errorState_.recordAsr(statusText_, true);
                        } else {
                            errorState_.clearAsr(); isErrorStatus_ = false;
                            statusText_ = needLocalWarmup
                                ? trFmtUtf8(resolveUiLanguage(cfg.uiLanguage), StrId::CapStatusWarmingModelFmt, route.localSpeechModel.displayName)
                                : formatDefaultCaptionListeningStatus(cfg, wantSource, wantPaused);
                        }
                        if (pendingBackfillOnRouteResolve_) {
                            pendingBackfillOnRouteResolve_ = false;
                            if (curDispMode != CaptionDisplayMode::OriginalOnly)
                                deferredBackfill = collectAndMarkBackfill(reconciler_, curDispMode, route);
                        }
                    }
                    if (!deferredBackfill.empty()) submitTranslationActions(gen, cfg, route, curDispMode, deferredBackfill);
                    notifyUpdated();
                }
            }

            if (route.kind == CaptionRouteKind::TwoStageLocalSpeech &&
                active_.load(std::memory_order_acquire) && gen == sessionGen_.load(std::memory_order_acquire)) {
                localSpeechStream_.configureSession(gen, cfg, route.localSpeechModel, cancelSnap, needLocalWarmup,
                                                    route.externalSpeechEndpoint, route.externalSpeechModel, route.externalSpeechApiKey);
                localSpeechStream_.setPaused(wantPaused);
                audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::LocalSpeech), std::memory_order_release);
                if (forceReconnect && !route.externalSpeechEndpoint.empty()) {
                    std::string extErr;
                    if (!testExternalAsrConnection(cfg, extErr, cancelSnap ? cancelSnap.get() : nullptr, 6000)) {
                        if (extErr != "Cancelled") applyStatusUpdate(gen, false, true, extErr, false);
                    } else applyStatusUpdate(gen, false, false, {}, true);
                }
            } else {
                const bool wasLocalSink =
                    (static_cast<ActiveAudioSink>(audioSink_.load(std::memory_order_acquire)) == ActiveAudioSink::LocalSpeech);
                if (wasLocalSink || localSpeechStream_.isSpeechRuntimeRunning()) {
                    if (wasLocalSink) audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::None), std::memory_order_release);
                    localSpeechStream_.requestStopAndUnload(gen);
                    if (wasLocalSink) handleRealtimeSessionBoundary(gen);
                }
            }

            const bool wantRealtime = !forcedFallback && isRealtimeRouteKind(route.kind);
            const auto curDispMode = static_cast<CaptionDisplayMode>(displayMode_.load(std::memory_order_acquire));
            const std::string targetBcp47 = (wantRealtime && route.kind == CaptionRouteKind::RealtimeGeminiLive &&
                                             curDispMode != CaptionDisplayMode::OriginalOnly)
                ? mapTargetLanguageToBcp47(cfg.targetLanguage) : std::string{};
            const bool wantLiveTr = wantRealtime && route.kind == CaptionRouteKind::RealtimeGeminiLive &&
                                    cfg.captionUseLiveTranslate && curDispMode != CaptionDisplayMode::OriginalOnly &&
                                    !targetBcp47.empty();
            const RealtimeStreamKind wantRtKind = !wantRealtime ? RealtimeStreamKind::None
                : (wantLiveTr ? RealtimeStreamKind::GeminiLiveTranslate
                              : (route.kind == CaptionRouteKind::RealtimeGeminiLive
                                     ? RealtimeStreamKind::GeminiLiveTranscribe
                                     : RealtimeStreamKind::OpenAiRealtimeTranscribe));
            const std::string wantRtSig = wantRealtime
                ? (std::to_string(static_cast<int>(wantRtKind)) + "|" + targetBcp47 + "|" +
                   route.primaryEndpoint + "|" + route.primaryApiKey) : std::string{};

            if (wantRealtime && active_.load(std::memory_order_acquire) &&
                gen == sessionGen_.load(std::memory_order_acquire)) {
                if (forceReconnect || !rtRunning || rtGen != gen || rtSig != wantRtSig) {
                    if (rtRunning) {
                        audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::None), std::memory_order_release);
                        realtimeSession_.stop(); rtRunning = false; handleRealtimeSessionBoundary(gen);
                    }
                    const CaptionSessionContext initCtx = contextAccumulator_.currentContext();
                    RealtimeSessionConfig rcfg;
                    rcfg.kind = wantRtKind; rcfg.endpoint = route.primaryEndpoint; rcfg.apiKey = route.primaryApiKey;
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
                    rcbs.onStatus = [this, gen](const std::string& st, bool isErr) { applyStatusUpdate(gen, false, isErr, st, false); };
                    rcbs.onSessionBoundary = [this, gen]() { handleRealtimeSessionBoundary(gen); };
                    rcbs.onFatalFallbackToRest = [this, gen](const std::string& reason) { handleRealtimeFallbackToRest(gen, reason); };

                    realtimeSession_.start(rcfg, std::move(rcbs));
                    if (paused_.load(std::memory_order_acquire)) realtimeSession_.setPaused(true);
                    rtRunning = true; rtGen = gen; rtSig = wantRtSig;
                    audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::RealtimeWs), std::memory_order_release);
                }
            } else {
                if (rtRunning) {
                    audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::None), std::memory_order_release);
                    realtimeSession_.stop(); rtRunning = false; rtSig.clear();
                }
                if (route.kind != CaptionRouteKind::TwoStageLocalSpeech && route.kind != CaptionRouteKind::Unconfigured)
                    audioSink_.store(static_cast<uint8_t>(ActiveAudioSink::Fallback), std::memory_order_release);
            }

            if (active_.load(std::memory_order_acquire) && gen == sessionGen_.load(std::memory_order_acquire)) {
                if (disableHwCaptureForTests_.load(std::memory_order_acquire)) {
                    capRunning = true; capSource = wantSource;
                } else if (!capRunning) {
                    capRunning = capture_.start(
                        wantSource,
                        [this](const int16_t* pcm, size_t count, float /*meter*/) { routeCapturedPcm(pcm, count); },
                        [this](const std::string& errMsg) {
                            { std::lock_guard<std::mutex> lk(stateMu_); errorState_.recordAsr(errMsg, false); statusText_ = errMsg; isErrorStatus_ = true; }
                            notifyUpdated();
                        });
                    capSource = wantSource; capture_.setPaused(wantPaused);
                } else {
                    if (capSource != wantSource) { capture_.switchSource(wantSource); capSource = wantSource; }
                    capture_.setPaused(wantPaused);
                }
            }
        }
        reapAllSubEngines();
        { std::lock_guard<std::mutex> clk(ctrlMu_); ctrlAckSeq_ = std::max(ctrlAckSeq_, targetSeq); }
        ctrlDoneCv_.notify_all();

        while (!active_.load(std::memory_order_acquire) && !capRunning && !rtRunning) {
            const uint64_t seenRetire = subEngineRetireSeq_.load(std::memory_order_acquire);
            reapAllSubEngines();
            const bool subBusy = hasLiveSubEngineWorkers() || hasUnreapedSubEngineWorkers();
            std::unique_lock<std::mutex> clk(ctrlMu_);
            if (ctrlExit_ || ctrlAckSeq_ < ctrlReqSeq_ || active_.load(std::memory_order_acquire)) break;
            if (!subBusy) {
                if (subEngineRetireSeq_.load(std::memory_order_acquire) != seenRetire ||
                    hasLiveSubEngineWorkers() || hasUnreapedSubEngineWorkers()) continue;
                ctrlWorkerRunning_ = false;
                if (ctrlWorker_.joinable()) ctrlRetired_.push_back(std::move(ctrlWorker_));
                ctrlDoneCv_.notify_all();
                return;
            }
            ctrlCv_.wait(clk, [&]() { return ctrlExit_ || ctrlAckSeq_ < ctrlReqSeq_ || subEngineRetireSeq_.load(std::memory_order_acquire) != seenRetire; });
            if (ctrlExit_ || ctrlAckSeq_ < ctrlReqSeq_) break;
        }
    }
    if (capRunning) capture_.stop();
    if (rtRunning) realtimeSession_.stop();
    reapAllSubEngines();
    { std::lock_guard<std::mutex> clk(ctrlMu_); ctrlWorkerRunning_ = false; if (ctrlWorker_.joinable()) ctrlRetired_.push_back(std::move(ctrlWorker_)); }
    ctrlDoneCv_.notify_all();
}

} // namespace hoverdict
