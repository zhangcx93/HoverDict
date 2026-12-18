#include "caption/caption_fallback_pipeline.h"
#include "common/i18n.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstring>

namespace hoverdict {

bool isLocalFallbackCaptionRoute(CaptionRouteKind k) {
    return k == CaptionRouteKind::SinglePassLocalOmni || k == CaptionRouteKind::TwoStageLocalSpeech;
}

void applyForcedRestCaptionFallback(ResolvedCaptionRoute& route) {
    if (route.kind == CaptionRouteKind::RealtimeGeminiLive) {
        route.kind = CaptionRouteKind::SinglePassCloudAudio;
        route.providerBadge = "Gemini Audio";
    } else if (route.kind == CaptionRouteKind::RealtimeOpenAi) {
        route.kind = CaptionRouteKind::TwoStageOpenAiCloud;
        route.providerBadge = "OpenAI Transcribe";
    }
}

CaptionTranslateTarget buildCaptionTranslateTarget(const AppConfig& cfg, const ResolvedCaptionRoute& route) {
    CaptionTranslateTarget t;
    t.endpoint = route.translateEndpoint;
    t.model = route.translateModel;
    t.interimModel = route.translateInterimModel;
    t.fallbackModel = route.translateFallbackModel;
    t.apiKey = route.translateApiKey;
    t.isDedicatedMt = route.translateIsDedicatedMt;
    t.isBuiltinLocal = (cfg.ai.effectiveProvider() == AiProvider::BuiltinLocal);
    t.targetLanguage = cfg.targetLanguage;
    t.sourceLanguages = cfg.sourceLanguages;
    return t;
}

std::string formatDefaultCaptionListeningStatus(const AppConfig& cfg, AudioCaptureSource src, bool isPaused) {
    const UiLang lang = resolveUiLanguage(cfg.uiLanguage);
    if (isPaused) return std::string(trUtf8(lang, StrId::CapStatusPaused));
    switch (src) {
        case AudioCaptureSource::Microphone: return std::string(trUtf8(lang, StrId::CapStatusListeningMic));
        case AudioCaptureSource::Both:       return std::string(trUtf8(lang, StrId::CapStatusListeningBoth));
        case AudioCaptureSource::System:
        default:                             return std::string(trUtf8(lang, StrId::CapStatusListeningSys));
    }
}

void reconcileCompletedFallbackChunk(CaptionReconciler& reconciler,
                                     uint64_t segId,
                                     bool isCont,
                                     bool extendingExisting,
                                     CaptionDisplayMode dispMode,
                                     const ResolvedCaptionRoute& route,
                                     const CaptionTurnOutcome& res,
                                     uint64_t nowMs,
                                     std::vector<RealtimeSegmentAction>& outAsyncTransActions,
                                     bool& outNotifyContext) {
    outAsyncTransActions.clear();
    outNotifyContext = false;
    if (!res.ok) {
        if (!extendingExisting) reconciler.discardSegment(segId);
        return;
    }

    const bool isTwoStageDecoupled = (route.kind == CaptionRouteKind::TwoStageLocalSpeech ||
                                      route.kind == CaptionRouteKind::TwoStageOpenAiCloud);
    const bool needAsyncTrans = isTwoStageDecoupled &&
                                dispMode != CaptionDisplayMode::OriginalOnly &&
                                !res.finalTurn.explicitlyEmpty &&
                                !res.finalTurn.original.empty() &&
                                !route.translateEndpoint.empty() &&
                                !route.translateModel.empty();
    if (needAsyncTrans) {
        reconciler.upsertSegmentOriginalDraft(segId, isCont, res.finalTurn.original,
                                              /*stillStreaming=*/true, nowMs);
        outAsyncTransActions.push_back(RealtimeSegmentAction{
            segId, res.finalTurn.original, reconciler.buildPriorDialogueContext(segId), {}, true
        });
    } else {
        reconciler.finalizeSegment(segId, res.finalTurn, nowMs,
                                   isCont, /*allowPostHocSplit=*/false,
                                   /*preserveExistingOnSilence=*/extendingExisting);
        outNotifyContext = (!res.finalTurn.explicitlyEmpty && !res.finalTurn.original.empty());
    }
}

size_t CaptionSpeculativeGate::countSpeechUnits(const std::string& text) {
    if (text.empty()) return 0;
    if (isCjkDominantUtf8(text)) {
        size_t cps = 0, i = 0;
        while (i < text.size()) {
            if (decodeUtf8Codepoint(text, i) > 0x20u) ++cps;
        }
        return cps;
    }
    size_t words = 0;
    bool inWord = false;
    for (char c : text) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') inWord = false;
        else if (!inWord) { inWord = true; ++words; }
    }
    return words;
}

bool CaptionSpeculativeGate::endsWithClauseBoundaryPunct(const std::string& s) {
    const std::string t = trimAscii(s);
    if (t.empty()) return false;
    const char c = t.back();
    if (c == ',' || c == ';' || c == ':' || c == '.' || c == '?' || c == '!') return true;
    for (const char* p : { "\xEF\xBC\x8C", "\xE3\x80\x81", "\xEF\xBC\x9B", "\xE3\x80\x82", "\xEF\xBC\x9F", "\xEF\xBC\x81" }) {
        const size_t n = std::strlen(p);
        if (t.size() >= n && t.compare(t.size() - n, n, p) == 0) return true;
    }
    return false;
}

bool CaptionSpeculativeGate::shouldSubmit(uint64_t segId,
                                          const std::string& text,
                                          CaptionDisplayMode mode,
                                          uint64_t nowMs) {
    const bool cjk = isCjkDominantUtf8(text);
    const bool transOnly = (mode == CaptionDisplayMode::TranslationOnly);
    const size_t units = countSpeechUnits(text);
    const size_t minStart = cjk ? (transOnly ? 6u : 8u) : (transOnly ? 3u : 4u);
    const size_t minStep  = cjk ? 11u : 7u;
    if (units < minStart) return false;

    auto& st = stateBySeg_[segId];
    if (st.lastText == text) return false;

    const bool firstForSeg = (st.lastSubmitMs == 0);
    const bool grewEnough = (units >= st.lastUnits + minStep);
    const bool hitClausePunct = endsWithClauseBoundaryPunct(text) && (units >= st.lastUnits + (cjk ? 5u : 4u));
    const uint64_t timerGapMs = transOnly ? 950ULL : 1350ULL;
    const bool timerElapsed = (nowMs >= st.lastSubmitMs + timerGapMs) && (units >= st.lastUnits + (cjk ? 5u : 4u));

    if (!firstForSeg && !grewEnough && !hitClausePunct && !timerElapsed) {
        return false;
    }

    st.lastUnits = units;
    st.lastSubmitMs = nowMs;
    st.lastText = text;
    if (stateBySeg_.size() > 64) {
        const uint64_t keepFrom = (segId > 32) ? (segId - 32) : 0;
        for (auto it = stateBySeg_.begin(); it != stateBySeg_.end(); ) {
            if (it->first < keepFrom) it = stateBySeg_.erase(it);
            else ++it;
        }
    }
    return true;
}

bool dispatchCaptionTranslationActions(uint64_t gen,
                                       const AppConfig& cfg,
                                       const ResolvedCaptionRoute& route,
                                       CaptionDisplayMode mode,
                                       const std::vector<RealtimeSegmentAction>& actions,
                                       std::mutex& stateMu,
                                       CaptionReconciler& reconciler,
                                       CaptionSpeculativeGate& specGate,
                                       CaptionTranslationPool& translationPool,
                                       CaptionContextAccumulator& contextAccumulator) {
    if (mode == CaptionDisplayMode::OriginalOnly || route.translateEndpoint.empty() || route.translateModel.empty()) {
        bool finishedAny = false;
        {
            std::lock_guard<std::mutex> lk(stateMu);
            for (const auto& act : actions) {
                if (act.isFinal && act.segId != 0) {
                    reconciler.markSegmentTranslationDone(act.segId);
                    finishedAny = true;
                }
            }
        }
        for (const auto& act : actions) {
            if (act.isFinal && act.segId != 0 && !act.original.empty()) {
                contextAccumulator.notifyFinalizedSegment(gen);
            }
        }
        return finishedAny && mode != CaptionDisplayMode::OriginalOnly;
    }

    const CaptionTranslateTarget target = buildCaptionTranslateTarget(cfg, route);
    const std::string effTargetLang = target.targetLanguage.empty() ? "Simplified Chinese" : target.targetLanguage;
    const std::string sceneBlock = contextAccumulator.currentContext().formatForTranslationSystemPrompt();
    const uint64_t nowMs = platform::monotonicMs();
    bool clearedPureTarget = false;

    for (const auto& act : actions) {
        if (act.segId == 0 || trimAscii(act.original).empty()) continue;
        if (captionTextAlreadyPureTargetLang(act.original, effTargetLang)) {
            {
                std::lock_guard<std::mutex> lk(stateMu);
                specGate.erase(act.segId);
                reconciler.clearSegmentTranslationAndFinish(act.segId);
            }
            if (act.isFinal) contextAccumulator.notifyFinalizedSegment(gen);
            clearedPureTarget = true;
            continue;
        }
        {
            std::lock_guard<std::mutex> lk(stateMu);
            if (!act.isFinal) {
                if (!specGate.shouldSubmit(act.segId, act.original, mode, nowMs)) continue;
            } else {
                specGate.erase(act.segId);
            }
        }
        CaptionTranslateJob job;
        job.segId = act.segId;
        job.sessionGen = gen;
        job.originalText = act.original;
        job.priorContextSentence = act.priorContext;
        job.sceneContextBlock = sceneBlock;
        job.existingTranslationDraft = act.existingTranslation;
        job.isFinal = act.isFinal;
        job.target = target;
        translationPool.submit(std::move(job));
    }
    return clearedPureTarget;
}

bool CaptionFallbackPipeline::coalesceQueuedAudioChunk(SpeechAudioChunk& tail,
                                                       SpeechAudioChunk&& incoming,
                                                       size_t maxCoalescedSamples) {
    if (incoming.pcm16Mono.empty()) return true;
    const size_t stripOverlap = (incoming.leadingOverlapSamples > 0 &&
                                 incoming.pcm16Mono.size() > incoming.leadingOverlapSamples)
        ? incoming.leadingOverlapSamples
        : 0;
    const size_t addCount = incoming.pcm16Mono.size() - stripOverlap;
    if (tail.pcm16Mono.size() + addCount > maxCoalescedSamples) {
        return false;
    }
    tail.pcm16Mono.insert(tail.pcm16Mono.end(),
                          incoming.pcm16Mono.begin() + static_cast<std::ptrdiff_t>(stripOverlap),
                          incoming.pcm16Mono.end());
    tail.endedWithFullPause = incoming.endedWithFullPause;
    return true;
}

CaptionFallbackPipeline::CaptionFallbackPipeline() = default;

void CaptionFallbackPipeline::ensureWorkersStartedLocked() {
    if (workerExit_ || workers_[0].joinable()) return;
    workers_[0] = std::thread([this]() { workerLoop(0); });
    workers_[1] = std::thread([this]() { workerLoop(1); });
}

CaptionFallbackPipeline::~CaptionFallbackPipeline() {
    shutdownBlocking();
    shutdownWorkers();
}

void CaptionFallbackPipeline::setCallbacks(Callbacks cbs) {
    std::lock_guard<std::mutex> lk(cbMu_);
    cbs_ = std::move(cbs);
}

CaptionFallbackPipeline::Callbacks CaptionFallbackPipeline::copyCallbacks() const {
    std::lock_guard<std::mutex> lk(cbMu_);
    return cbs_;
}

bool CaptionFallbackPipeline::feedPcm16(const int16_t* pcm, size_t count, bool acceptChunks) {
    std::vector<SpeechAudioChunk> emitted;
    bool inSpeech = false;
    {
        std::lock_guard<std::mutex> vlk(vadMu_);
        vad_.feedPcm16(pcm, count, [&emitted](SpeechAudioChunk&& ch) {
            emitted.push_back(std::move(ch));
        });
        inSpeech = vad_.isInSpeech();
    }
    if (acceptChunks) {
        for (auto& ch : emitted) {
            enqueueChunk(std::move(ch));
        }
    }
    return inSpeech;
}

void CaptionFallbackPipeline::enqueueChunk(SpeechAudioChunk&& chunk) {
    if (chunk.pcm16Mono.empty()) return;
    {
        std::lock_guard<std::mutex> lk(queueMu_);
        if (workerExit_) return;
        ensureWorkersStartedLocked();
        if (!chunkQueue_.empty()) {
            if (coalesceQueuedAudioChunk(chunkQueue_.back(), std::move(chunk), kMaxCoalescedSamples)) {
                queueCv_.notify_one();
                return;
            }
        }
        while (chunkQueue_.size() >= kMaxQueuedChunks) {
            chunkQueue_.pop_front();
        }
        chunkQueue_.push_back(std::move(chunk));
    }
    queueCv_.notify_one();
}

void CaptionFallbackPipeline::resetVad() {
    std::lock_guard<std::mutex> vlk(vadMu_);
    vad_.reset();
}

void CaptionFallbackPipeline::flushVadToQueue() {
    std::vector<SpeechAudioChunk> flushed;
    {
        std::lock_guard<std::mutex> vlk(vadMu_);
        vad_.flush([&](SpeechAudioChunk&& ch) { flushed.push_back(std::move(ch)); });
    }
    for (auto& ch : flushed) {
        enqueueChunk(std::move(ch));
    }
}

void CaptionFallbackPipeline::requestWarmup(uint64_t gen) {
    {
        std::lock_guard<std::mutex> lk(queueMu_);
        if (workerExit_) return;
        ensureWorkersStartedLocked();
        warmupPending_ = true;
        warmupReqGen_ = gen;
    }
    queueCv_.notify_one();
}

void CaptionFallbackPipeline::resetForNewSession(uint64_t newGen) {
    resetVad();
    {
        std::lock_guard<std::mutex> lk(queueMu_);
        activeQueueGen_ = newGen;
        chunkQueue_.clear();
        unloadSpeechRequested_ = false;
        warmupPending_ = false;
    }
    queueCv_.notify_all();
}

void CaptionFallbackPipeline::requestStopAndUnload(uint64_t newGen) {
    speechRuntime_.requestAbort();
    resetVad();
    {
        std::lock_guard<std::mutex> lk(queueMu_);
        activeQueueGen_ = newGen;
        unloadReqGen_ = newGen;
        chunkQueue_.clear();
        warmupPending_ = false;
        if (workers_[0].joinable() || speechRuntime_.isRunning()) {
            unloadSpeechRequested_ = true;
        }
    }
    queueCv_.notify_all();
}

void CaptionFallbackPipeline::shutdownBlocking() {
    speechRuntime_.requestAbort();
    resetVad();
    {
        std::unique_lock<std::mutex> lk(queueMu_);
        chunkQueue_.clear();
        warmupPending_ = false;
        unloadSpeechRequested_ = false;
        queueCv_.notify_all();
        idleCv_.wait(lk, [&]() {
            return busyWorkers_ == 0 && chunkQueue_.empty() && !warmupPending_ && !unloadSpeechRequested_;
        });
    }
    speechRuntime_.stopImmediate();
}

void CaptionFallbackPipeline::shutdownWorkers() {
    speechRuntime_.requestAbort();
    {
        std::lock_guard<std::mutex> lk(queueMu_);
        workerExit_ = true;
        chunkQueue_.clear();
        warmupPending_ = false;
        unloadSpeechRequested_ = false;
    }
    queueCv_.notify_all();
    for (auto& w : workers_) {
        if (w.joinable()) w.join();
    }
    setCallbacks({});
}

bool CaptionFallbackPipeline::hasActiveWork() const {
    if (inFlightChunks_.load(std::memory_order_acquire) > 0) return true;
    std::lock_guard<std::mutex> lk(queueMu_);
    return !chunkQueue_.empty();
}

void CaptionFallbackPipeline::workerLoop(size_t workerIdx) {
    while (true) {
        SpeechAudioChunk chunk;
        bool hasChunk = false;
        bool doUnload = false;
        bool doWarmup = false;
        uint64_t unloadGen = 0;
        uint64_t warmupGen = 0;

        {
            std::unique_lock<std::mutex> qlk(queueMu_);
            queueCv_.wait(qlk, [&]() {
                if (workerExit_) return true;
                if (workerIdx == 0 && (unloadSpeechRequested_ || warmupPending_)) return true;
                if (chunkQueue_.empty()) return false;
                if (workerIdx > 0 && localOnly_.load(std::memory_order_acquire)) return false;
                return true;
            });
            if (workerExit_) break;

            if (workerIdx == 0 && unloadSpeechRequested_) {
                unloadSpeechRequested_ = false;
                unloadGen = unloadReqGen_;
                doUnload = true;
            } else if (workerIdx == 0 && warmupPending_) {
                warmupPending_ = false;
                warmupGen = warmupReqGen_;
                doWarmup = true;
            } else if (!chunkQueue_.empty()) {
                chunk = std::move(chunkQueue_.front());
                chunkQueue_.pop_front();
                hasChunk = true;
            } else {
                continue;
            }
            ++busyWorkers_;
        }

        struct ScopedBusyGuard {
            CaptionFallbackPipeline* self = nullptr;
            size_t idx = 0;
            ~ScopedBusyGuard() {
                bool notifyIdle = false;
                {
                    std::lock_guard<std::mutex> lk(self->queueMu_);
                    self->workerOwnedSegId_[idx] = 0;
                    if (self->busyWorkers_ > 0) --self->busyWorkers_;
                    notifyIdle = (self->busyWorkers_ == 0 && self->chunkQueue_.empty() &&
                                  !self->warmupPending_ && !self->unloadSpeechRequested_);
                }
                if (notifyIdle) self->idleCv_.notify_all();
            }
        } busyGuard{ this, workerIdx };

        if (doUnload) {
            bool stillUnload = false;
            {
                std::lock_guard<std::mutex> lk(queueMu_);
                stillUnload = (activeQueueGen_ == unloadGen);
            }
            if (stillUnload) {
                speechRuntime_.stopImmediate();
            }
            continue;
        }

        const Callbacks cbs = copyCallbacks();
        if (!cbs.querySession) continue;

        SessionContextSnapshot sess;
        if (!cbs.querySession(sess) || !sess.active || !sess.modelMgr ||
            !sess.cancelFlag || sess.cancelFlag->load(std::memory_order_acquire)) {
            continue;
        }

        if (!sess.routeResolved) {
            sess.route = resolveCaptionRoute(sess.cfg, *sess.modelMgr);
            sess.routeResolved = true;
            if (cbs.cacheResolvedRoute) cbs.cacheResolvedRoute(sess.gen, sess.route);
        }

        if (doWarmup) {
            if (warmupGen == sess.gen && sess.route.kind == CaptionRouteKind::TwoStageLocalSpeech) {
                std::string ep, alias, err;
                const bool ok = speechRuntime_.ensureReady(
                    sess.cfg, sess.route.localSpeechModel, sess.cancelFlag.get(),
                    [&](const std::string& st) {
                        if (cbs.onStatus) cbs.onStatus(sess.gen, /*warming=*/true, /*isErr=*/false, st, false);
                    }, ep, alias, err);
                if (cbs.onStatus) {
                    if (ok) cbs.onStatus(sess.gen, /*warming=*/false, /*isErr=*/false, {}, /*resetListening=*/true);
                    else if (err != "Cancelled") cbs.onStatus(sess.gen, /*warming=*/false, /*isErr=*/true, err, false);
                    else cbs.onStatus(sess.gen, /*warming=*/false, /*isErr=*/false, {}, false);
                }
            }
            continue;
        }

        if (!hasChunk) continue;
        if (sess.route.kind == CaptionRouteKind::Unconfigured) {
            const std::string msg(trUtf8(resolveUiLanguage(sess.cfg.uiLanguage), StrId::CapStatusNeedAiOrModel));
            if (cbs.onStatus) cbs.onStatus(sess.gen, /*warming=*/false, /*isErr=*/true, msg, false);
            continue;
        }

        bool peerHasInFlightSeg = false;
        {
            std::lock_guard<std::mutex> lk(queueMu_);
            peerHasInFlightSeg = (workerOwnedSegId_[workerIdx == 0 ? 1 : 0] != 0);
        }

        PreparedCaptionTurn prep;
        if (!cbs.withReconciler ||
            !cbs.withReconciler(sess.gen, false, [&](CaptionReconciler& rec) {
                prep = rec.prepareTurnContext(chunk.isContinuation, platform::monotonicMs(), !peerHasInFlightSeg);
            })) {
            continue;
        }
        const uint64_t segId = prep.targetSegmentId;
        const bool extendingExisting = prep.extendingExistingSegment;
        {
            std::lock_guard<std::mutex> lk(queueMu_);
            workerOwnedSegId_[workerIdx] = segId;
        }

        inFlightChunks_.fetch_add(1, std::memory_order_acq_rel);
        struct ScopedInFlight {
            std::atomic<int>* counter;
            ~ScopedInFlight() { counter->fetch_sub(1, std::memory_order_acq_rel); }
        } inFlightGuard{ &inFlightChunks_ };

        const auto dispMode = sess.displayMode;
        const bool isTwoStageDecoupled = (sess.route.kind == CaptionRouteKind::TwoStageLocalSpeech ||
                                          sess.route.kind == CaptionRouteKind::TwoStageOpenAiCloud);
        uint64_t lastUiEmitMs = 0;
        bool emittedFirstVisible = false;
        const bool isCont = chunk.isContinuation;

        CaptionTurnCallbacks turnCbs;
        turnCbs.onStatus = [&](const std::string& st) {
            if (cbs.onStatus) cbs.onStatus(sess.gen, /*warming=*/true, /*isErr=*/false, st, false);
        };
        turnCbs.onOriginalDraft = [&](const std::string& draft) {
            bool changed = false;
            if (cbs.withReconciler) {
                cbs.withReconciler(sess.gen, true, [&](CaptionReconciler& rec) {
                    changed = rec.upsertSegmentOriginalDraft(
                        segId, isCont, draft, dispMode != CaptionDisplayMode::OriginalOnly, platform::monotonicMs());
                });
            }
            if (changed) {
                emittedFirstVisible = true;
                if (cbs.notifyUi) cbs.notifyUi();
            }
        };
        turnCbs.onStreamingUpdate = [&](const ParsedCaptionTurn& partial) {
            const uint64_t now = platform::monotonicMs();
            bool changed = false;
            if (cbs.withReconciler) {
                cbs.withReconciler(sess.gen, true, [&](CaptionReconciler& rec) {
                    changed = rec.upsertStreamingSegment(segId, isCont, partial, now);
                });
            }
            if (!changed) return;
            if (!emittedFirstVisible || now - lastUiEmitMs >= 16ULL) {
                emittedFirstVisible = true;
                lastUiEmitMs = now;
                if (cbs.notifyUi) cbs.notifyUi();
            }
        };

        const CaptionSessionContext ctxSnap = cbs.querySceneContext ? cbs.querySceneContext() : CaptionSessionContext{};
        CaptionTurnOutcome res = executeCaptionChunk(
            sess.cfg, sess.route, chunk, dispMode, prep.rollingContextBlock, prep.asrContinuationPrompt,
            &speechRuntime_, sess.prepareLocalLlm, turnCbs, sess.cancelFlag.get(),
            prep.activeOriginalPrefix, prep.activeTranslationPrefix,
            /*skipStage2Translation=*/isTwoStageDecoupled,
            ctxSnap.formatForTranslationSystemPrompt(), ctxSnap.formatForAsrPrompt());

        if (sess.cancelFlag->load(std::memory_order_acquire)) {
            if (!extendingExisting && cbs.withReconciler) {
                cbs.withReconciler(sess.gen, false, [&](CaptionReconciler& rec) { rec.discardSegment(segId); });
            }
            continue;
        }

        if (cbs.onChunkFinished) {
            cbs.onChunkFinished(sess.gen, segId, isCont, extendingExisting, dispMode, sess.cfg, sess.route, res);
        }
    }
}

} // namespace hoverdict
