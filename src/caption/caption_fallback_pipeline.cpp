#include "caption/caption_fallback_pipeline.h"
#include "ai/ai_chat_transport.h"
#include "caption/caption_stream_align.h"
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
    const AiProvider prov = cfg.ai.effectiveProvider();
    t.isBuiltinLocal = (prov == AiProvider::BuiltinLocal);
    const bool isLocalProvider = (prov == AiProvider::BuiltinLocal || prov == AiProvider::ExternalLocal);
    t.useLocalLinesSchema = isLocalProvider && !route.translateIsDedicatedMt &&
                            ai_detail::isLocalEndpointUrl(route.translateEndpoint) &&
                            (ai_detail::detectCloudConnector(route.translateEndpoint) !=
                             ai_detail::CloudConnectorKind::OllamaNative);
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
            segId, res.finalTurn.original, reconciler.buildPriorDialogueContext(segId),
            {}, true
        });
    } else {
        reconciler.finalizeSegment(segId, res.finalTurn, nowMs,
                                   isCont, /*allowPostHocSplit=*/true,
                                   /*preserveExistingOnSilence=*/extendingExisting);
        outNotifyContext = (!res.finalTurn.explicitlyEmpty && !res.finalTurn.original.empty());
    }
}

bool CaptionSpeculativeGate::shouldSubmit(uint64_t segId,
                                          const std::string& text,
                                          CaptionDisplayMode mode,
                                          uint64_t nowMs,
                                          bool isLocalEndpoint,
                                          bool forceImmediate) {
    if (text.empty()) return false;
    auto& st = stateBySeg_[segId];
    if (st.lastText == text) return false;

    // Zero content-based judgement (no word counting, script branching, comma parsing, or token diffing):
    // - `forceImmediate`: Stage-1 model already closed an earlier sentence inside a multi-sentence turn.
    // - Live pacing (both Bilingual and TranslationOnly): pure wall-clock timing so translation streams
    //   in real time while the speaker talks instead of stalling until a pause.
    if (!forceImmediate) {
        const uint64_t firstDelayMs = isLocalEndpoint ? 700ULL : 300ULL;
        const uint64_t cadenceMs = isLocalEndpoint ? 1600ULL : 1050ULL;
        if (st.firstSeenMs == 0) {
            st.firstSeenMs = nowMs;
            return false;
        }
        if (st.lastSubmitMs == 0) {
            if (nowMs < st.firstSeenMs + firstDelayMs) return false;
        } else if (nowMs < st.lastSubmitMs + cadenceMs) {
            return false;
        }
    }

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
        for (const auto& act : actions) {
            if (act.cancelOnly && act.segId != 0) {
                translationPool.cancelSegment(gen, act.segId, act.isFinal);
            }
        }
        {
            std::lock_guard<std::mutex> lk(stateMu);
            for (const auto& act : actions) {
                if (act.cancelOnly) {
                    if (act.segId != 0) specGate.erase(act.segId);
                    continue;
                }
                if (act.isFinal && act.segId != 0) {
                    reconciler.markSegmentTranslationDone(act.segId);
                    finishedAny = true;
                }
            }
        }
        for (const auto& act : actions) {
            if (!act.cancelOnly && act.isFinal && act.segId != 0 && !act.original.empty()) {
                contextAccumulator.notifyFinalizedSegment(gen);
            }
        }
        return finishedAny && mode != CaptionDisplayMode::OriginalOnly;
    }

    const CaptionTranslateTarget target = buildCaptionTranslateTarget(cfg, route);
    const bool isLocalTransEndpoint = ai_detail::isLocalEndpointUrl(target.endpoint);
    const bool isGeminiLiveDelta = (ai_detail::detectCloudConnector(target.endpoint) == ai_detail::CloudConnectorKind::GeminiNative) &&
                                   !target.isDedicatedMt;
    const bool usesNativeSameLang = isGeminiLiveDelta || target.useLocalLinesSchema;
    // Use native multi-turn `historyTurns` only for plain/dedicated-MT local models; `CaptionLocalLines`
    // uses read-only `<ctx>` so a 1-line prior assistant JSON turn never biases 4B models into collapsing
    // multi-sentence or Q&A speech into a single line.
    const bool useNativeHistoryTurns = !target.useLocalLinesSchema &&
                                       isLocalTransEndpoint &&
                                       (cfg.ai.effectiveProvider() == AiProvider::BuiltinLocal ||
                                        cfg.ai.effectiveProvider() == AiProvider::ExternalLocal);
    const std::string effTargetLang = target.targetLanguage.empty() ? "Simplified Chinese" : target.targetLanguage;
    const std::string sceneBlock = contextAccumulator.currentContext().formatForTranslationSystemPrompt();
    const uint64_t nowMs = platform::monotonicMs();
    bool clearedPureTarget = false;

    for (const auto& act : actions) {
        if (act.cancelOnly) {
            if (act.segId != 0) {
                translationPool.cancelSegment(gen, act.segId, act.isFinal);
                std::lock_guard<std::mutex> lk(stateMu);
                specGate.erase(act.segId);
            }
            continue;
        }
        if (act.segId == 0 || trimAscii(act.original).empty()) continue;
        if (!usesNativeSameLang && captionTextAlreadyPureTargetLang(act.original, effTargetLang)) {
            // Cancel any queued or in-flight speculative translation jobs for this segment immediately
            // so a late draft from an earlier interim wording can never overwrite the same-language row.
            translationPool.cancelSegment(gen, act.segId, act.isFinal);
            {
                std::lock_guard<std::mutex> lk(stateMu);
                specGate.erase(act.segId);
                reconciler.clearSegmentTranslationAndFinish(act.segId);
            }
            if (act.isFinal) contextAccumulator.notifyFinalizedSegment(gen);
            clearedPureTarget = true;
            continue;
        }
        // Build adaptive rolling dialogue context tuned per route:
        // - `CaptionLocalLines` (local 4B LLM): compact 2-line prior context (omitted when `<prev>` is supplied)
        // - Online cloud: compact 2-turn orig-only interim, 3-turn bilingual final
        // - Offline plain/MT: 2-turn interim, richer 5-turn bilingual final
        const size_t ctxMaxTurns = target.useLocalLinesSchema ? 2u
                                 : (isLocalTransEndpoint ? (act.isFinal ? 5u : 2u) : (act.isFinal ? 3u : 2u));
        const size_t ctxMaxBytes = target.useLocalLinesSchema ? 220u
                                 : (isLocalTransEndpoint ? (act.isFinal ? 580u : 220u) : (act.isFinal ? 320u : 160u));
        const uint64_t ctxMaxAgeMs = isLocalTransEndpoint ? (act.isFinal ? 45000ULL : 35000ULL)
                                                          : (act.isFinal ? 30000ULL : 25000ULL);
        const bool ctxIncludeTrans = target.useLocalLinesSchema ? false : (isLocalTransEndpoint || act.isFinal);

        std::string rollingCtx;
        std::vector<CaptionCommittedLine> priorPairs;
        uint64_t prevMergeSegId = 0;
        std::string prevMergeOriginal;
        {
            std::lock_guard<std::mutex> lk(stateMu);
            if (!act.isFinal) {
                if (!specGate.shouldSubmit(act.segId, act.original, mode, nowMs,
                                           isLocalTransEndpoint, act.forceSpeculative)) {
                    continue;
                }
            } else {
                specGate.erase(act.segId);
            }
            if (!reconciler.segments().empty()) {
                // Run LLM-driven mid-sentence pause merge (`<prev>`) on both live and final cloud Gemini turns
                // (so dangling cut phrases merge immediately without waiting for long turns to finalize or split),
                // while keeping small local 4B LLMs (`useLocalLinesSchema`) on finalized turns only.
                if (isGeminiLiveDelta || (target.useLocalLinesSchema && act.isFinal)) {
                    reconciler.queryMergePrevCandidate(act.segId, nowMs, 12000ULL, prevMergeSegId, prevMergeOriginal);
                }
                if (useNativeHistoryTurns) {
                    priorPairs = reconciler.collectRecentFinalizedPairs(act.segId, 3u, nowMs, 45000ULL);
                } else if (!target.useLocalLinesSchema) {
                    // Omit `<ctx>` for local `CaptionLocalLines` (4B models readily confuse read-only `<ctx>`
                    // with `<prev>` and echo prior rows into `lines[]`; `<scene>` already carries topic/glossary).
                    const uint64_t ctxExcludeId = (prevMergeSegId != 0) ? prevMergeSegId : act.segId;
                    rollingCtx = reconciler.buildPriorDialogueContext(
                        ctxExcludeId, ctxMaxTurns, ctxMaxBytes, nowMs, ctxMaxAgeMs, ctxIncludeTrans);
                }
            } else {
                if (!target.useLocalLinesSchema) {
                    rollingCtx = act.priorContext;
                }
            }
        }
        CaptionTranslateJob job;
        job.segId = act.segId;
        job.sessionGen = gen;
        job.originalText = act.original;
        job.priorContextSentence = std::move(rollingCtx);
        job.priorDialoguePairs = std::move(priorPairs);
        job.sceneContextBlock = sceneBlock;
        job.existingTranslationDraft = act.existingTranslation;
        job.isFinal = act.isFinal;
        job.target = target;
        job.prevMergeSegId = prevMergeSegId;
        job.prevMergeOriginal = std::move(prevMergeOriginal);
        translationPool.submit(std::move(job));
    }
    return clearedPureTarget;
}

bool CaptionFallbackPipeline::coalesceQueuedAudioChunk(SpeechAudioChunk& tail,
                                                       SpeechAudioChunk&& incoming,
                                                       size_t maxCoalescedSamples) {
    if (incoming.pcm16Mono.empty()) return true;
    // Never merge a brand-new utterance across a completed full-pause utterance boundary.
    if (tail.endedWithFullPause && !incoming.isContinuation) {
        return false;
    }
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

bool CaptionFallbackPipeline::peerOwnsLatestTurnLocked(size_t selfIdx) const {
    const size_t peer = (selfIdx == 0) ? 1u : 0u;
    if (workerPreparingTurn_[peer]) return true;
    return workerOwnedSegId_[peer] != 0 && workerOwnedSegId_[peer] >= latestAllocatedSegId_;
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
    {
        std::lock_guard<std::mutex> vlk(vadMu_);
        vad_.reset();
    }
    std::lock_guard<std::mutex> qlk(queueMu_);
    omniAccumSegId_ = 0;
    omniAccumPcm_.clear();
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

void CaptionFallbackPipeline::resetForNewSession(uint64_t newGen) {
    resetVad();
    {
        std::lock_guard<std::mutex> lk(queueMu_);
        activeQueueGen_ = newGen;
        chunkQueue_.clear();
        latestAllocatedSegId_ = 0;
        omniAccumSegId_ = 0;
        omniAccumPcm_.clear();
    }
    queueCv_.notify_all();
}

void CaptionFallbackPipeline::stopSession(uint64_t newGen) {
    resetVad();
    {
        std::lock_guard<std::mutex> lk(queueMu_);
        activeQueueGen_ = newGen;
        chunkQueue_.clear();
        latestAllocatedSegId_ = 0;
        omniAccumSegId_ = 0;
        omniAccumPcm_.clear();
    }
    queueCv_.notify_all();
}

void CaptionFallbackPipeline::shutdownBlocking() {
    resetVad();
    {
        std::unique_lock<std::mutex> lk(queueMu_);
        chunkQueue_.clear();
        latestAllocatedSegId_ = 0;
        omniAccumSegId_ = 0;
        omniAccumPcm_.clear();
        queueCv_.notify_all();
        idleCv_.wait(lk, [&]() {
            return busyWorkers_ == 0 && chunkQueue_.empty();
        });
    }
}

void CaptionFallbackPipeline::shutdownWorkers() {
    {
        std::lock_guard<std::mutex> lk(queueMu_);
        workerExit_ = true;
        chunkQueue_.clear();
        omniAccumSegId_ = 0;
        omniAccumPcm_.clear();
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
        bool hadPeerOwningLatest = false;

        {
            std::unique_lock<std::mutex> qlk(queueMu_);
            queueCv_.wait(qlk, [&]() {
                if (workerExit_) return true;
                if (chunkQueue_.empty()) return false;
                if (workerIdx > 0 && localOnly_.load(std::memory_order_acquire)) return false;
                // Serialize mid-sentence continuation slices behind the worker owning the latest utterance
                // segment (without head-of-line stalling behind a slower older utterance on the peer worker).
                if (chunkQueue_.front().isContinuation && peerOwnsLatestTurnLocked(workerIdx)) return false;
                return true;
            });
            if (workerExit_) break;

            if (!chunkQueue_.empty()) {
                chunk = std::move(chunkQueue_.front());
                chunkQueue_.pop_front();
                hasChunk = true;
            } else {
                continue;
            }
            hadPeerOwningLatest = peerOwnsLatestTurnLocked(workerIdx);
            workerPreparingTurn_[workerIdx] = true;
            ++busyWorkers_;
        }

        struct ScopedBusyGuard {
            CaptionFallbackPipeline* self = nullptr;
            size_t idx = 0;
            ~ScopedBusyGuard() {
                bool notifyIdle = false;
                bool notifyNext = false;
                {
                    std::lock_guard<std::mutex> lk(self->queueMu_);
                    self->workerPreparingTurn_[idx] = false;
                    self->workerOwnedSegId_[idx] = 0;
                    if (self->busyWorkers_ > 0) --self->busyWorkers_;
                    notifyIdle = (self->busyWorkers_ == 0 && self->chunkQueue_.empty());
                    notifyNext = !self->chunkQueue_.empty();
                }
                if (notifyNext) self->queueCv_.notify_one();
                if (notifyIdle) self->idleCv_.notify_all();
            }
        } busyGuard{ this, workerIdx };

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

        if (!hasChunk) continue;
        if (sess.route.kind == CaptionRouteKind::Unconfigured) {
            const std::string msg(trUtf8(resolveUiLanguage(sess.cfg.uiLanguage), StrId::CapStatusNeedAiOrModel));
            if (cbs.onStatus) cbs.onStatus(sess.gen, /*warming=*/false, /*isErr=*/true, msg, false);
            continue;
        }

        const bool peerHasInFlightSeg = hadPeerOwningLatest;

        PreparedCaptionTurn prep;
        if (!cbs.withReconciler ||
            !cbs.withReconciler(sess.gen, false, [&](CaptionReconciler& rec) {
                // Allow extending a tail whose `streaming` flag is set only because Stage-2 async translation
                // is still in flight whenever no peer ASR worker owns the latest active segment.
                prep = rec.prepareTurnContext(chunk.isContinuation, platform::monotonicMs(),
                                              /*allowExtendTail=*/!peerHasInFlightSeg,
                                              /*allowExtendStreamingTail=*/!peerHasInFlightSeg);
            })) {
            continue;
        }
        const uint64_t segId = prep.targetSegmentId;
        const bool extendingExisting = prep.extendingExistingSegment;
        SpeechAudioChunk effectiveChunk = std::move(chunk);
        bool wakeWaitingPeer = false;
        {
            std::lock_guard<std::mutex> lk(queueMu_);
            workerOwnedSegId_[workerIdx] = segId;
            if (segId > latestAllocatedSegId_) latestAllocatedSegId_ = segId;
            workerPreparingTurn_[workerIdx] = false;
            wakeWaitingPeer = !chunkQueue_.empty();
            if (sess.route.kind == CaptionRouteKind::SinglePassLocalOmni) {
                if (!extendingExisting || omniAccumSegId_ != segId) {
                    omniAccumSegId_ = segId;
                    omniAccumPcm_ = effectiveChunk.pcm16Mono;
                } else if (omniEmaDecodeMs_ <= 1800.0 && !omniAccumPcm_.empty()) {
                    const size_t strip = (effectiveChunk.leadingOverlapSamples > 0 &&
                                          effectiveChunk.pcm16Mono.size() > effectiveChunk.leadingOverlapSamples)
                        ? effectiveChunk.leadingOverlapSamples : 0;
                    const size_t addN = effectiveChunk.pcm16Mono.size() - strip;
                    if (omniAccumPcm_.size() + addN <= kMaxLocalOmniWindowSamples) {
                        omniAccumPcm_.insert(omniAccumPcm_.end(),
                                             effectiveChunk.pcm16Mono.begin() + static_cast<std::ptrdiff_t>(strip),
                                             effectiveChunk.pcm16Mono.end());
                        effectiveChunk.pcm16Mono = omniAccumPcm_;
                        normalizeSpeechPcm16Chunk(effectiveChunk.pcm16Mono);
                        effectiveChunk.leadingOverlapSamples = 0;
                        effectiveChunk.isFullUtteranceWindow = true;
                    } else {
                        omniAccumSegId_ = 0;
                        omniAccumPcm_.clear();
                    }
                }
            }
        }
        if (wakeWaitingPeer) queueCv_.notify_one();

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
        const bool isCont = effectiveChunk.isContinuation;
        const bool endedFullPause = effectiveChunk.endedWithFullPause;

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
        const uint64_t tExec0 = platform::monotonicMs();
        CaptionTurnOutcome res = executeCaptionChunk(
            sess.cfg, sess.route, effectiveChunk, dispMode, prep.rollingContextBlock, prep.asrContinuationPrompt,
            nullptr, sess.prepareLocalLlm, turnCbs, sess.cancelFlag.get(),
            prep.activeOriginalPrefix, prep.activeTranslationPrefix,
            /*skipStage2Translation=*/isTwoStageDecoupled,
            ctxSnap.formatForTranslationSystemPrompt(), ctxSnap.formatForAsrPrompt());

        if (sess.route.kind == CaptionRouteKind::SinglePassLocalOmni) {
            const double dMs = static_cast<double>(platform::monotonicMs() - tExec0);
            std::lock_guard<std::mutex> lk(queueMu_);
            omniEmaDecodeMs_ = (omniEmaDecodeMs_ <= 1.0) ? dMs : (omniEmaDecodeMs_ * 0.65 + dMs * 0.35);
            if (endedFullPause && omniAccumSegId_ == segId) {
                omniAccumSegId_ = 0;
                omniAccumPcm_.clear();
            }
        }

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
