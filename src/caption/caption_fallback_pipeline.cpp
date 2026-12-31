#include "caption/caption_fallback_pipeline.h"
#include "ai/ai_chat_transport.h"
#include "caption/caption_text_format.h"
#include "common/cancel_signal.h"
#include "common/i18n.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <chrono>

namespace hoverdict {

namespace {

thread_local const CaptionFallbackPipeline* g_activeFbPipe = nullptr;
thread_local const std::atomic<bool>* g_activeFbCancel = nullptr;
thread_local uint64_t g_activeFbClearEpoch = 0;

struct ScopedFallbackCbEmit {
    const CaptionFallbackPipeline* prevPipe = g_activeFbPipe;
    const std::atomic<bool>* prevCancel = g_activeFbCancel;
    uint64_t prevEpoch = g_activeFbClearEpoch;
    ScopedFallbackCbEmit(const CaptionFallbackPipeline* p, const std::atomic<bool>* c, uint64_t ep) {
        g_activeFbPipe = p; g_activeFbCancel = c; g_activeFbClearEpoch = ep;
    }
    ~ScopedFallbackCbEmit() {
        g_activeFbPipe = prevPipe; g_activeFbCancel = prevCancel; g_activeFbClearEpoch = prevEpoch;
    }
};

} // namespace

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
    } else if (route.kind == CaptionRouteKind::RealtimeBailian) {
        route.kind = CaptionRouteKind::TwoStageOpenAiCloud;
        route.providerBadge = "Bailian ASR";
    }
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

void reconcileCompletedFallbackChunk(CaptionCenter& center,
                                     const CaptionTurnReservation& resv,
                                     bool isCont,
                                     CaptionDisplayMode dispMode,
                                     const ResolvedCaptionRoute& route,
                                     const CaptionTurnOutcome& res,
                                     uint64_t nowMs,
                                     const std::string& targetLanguage) {
    if (!res.ok) {
        if (!resv.extendedExisting) center.discardReservedPiece(resv.pieceId, nowMs);
        return;
    }

    const std::string effTarget = targetLanguage.empty() ? center.targetLanguage() : targetLanguage;
    const bool hasTranslateRoute = !route.translateEndpoint.empty() && !route.translateModel.empty();
    center.configure(effTarget, dispMode, hasTranslateRoute, nowMs);

    const bool isTwoStageDecoupled = (route.kind == CaptionRouteKind::TwoStageLocalSpeech ||
                                      route.kind == CaptionRouteKind::TwoStageOpenAiCloud);
    const ParsedCaptionTurn& finalTurn = res.finalTurn;
    const std::string cleanOrig = trimCaptionWhitespace(finalTurn.original);

    if (finalTurn.explicitlyEmpty || cleanOrig.empty()) {
        if (isTwoStageDecoupled) {
            if (resv.extendedExisting && !resv.existingSource.empty()) {
                CaptionAsrTurnUpdated ev;
                ev.turnId = resv.turnId;
                ev.text = resv.existingSource;
                ev.isFinal = true;
                ev.nowMs = nowMs;
                center.onAsrUpdated(ev);
            } else {
                center.discardReservedPiece(resv.pieceId, nowMs);
                center.onAsrRetracted(CaptionAsrTurnRetracted{ resv.turnId, true, nowMs });
            }
        } else {
            CaptionNativeTurnUpdated ev;
            ev.turnId = resv.turnId;
            ev.sourceFinal = true;
            ev.translationFinal = true;
            ev.preserveOnEmpty = resv.extendedExisting;
            ev.nowMs = nowMs;
            center.onNativeTurnUpdated(ev);
        }
        return;
    }

    if (isTwoStageDecoupled) {
        CaptionAsrTurnUpdated ev;
        ev.turnId = resv.turnId;
        ev.text = cleanOrig;
        ev.isFinal = true;
        ev.stablePrefix = cleanOrig;
        ev.nowMs = nowMs;
        center.onAsrUpdated(ev);
        return;
    }

    CaptionNativeTurnUpdated ev;
    ev.turnId = resv.turnId;
    ev.sourceText = cleanOrig;
    ev.translationText = trimCaptionWhitespace(finalTurn.translation);
    ev.sameLanguage = finalTurn.explicitSameLanguage;
    ev.sourceFinal = true;
    ev.translationFinal = true;
    ev.isContinuation = isCont;
    ev.preserveOnEmpty = resv.extendedExisting;
    ev.nowMs = nowMs;

    CaptionSegment probeSeg;
    probeSeg.original = ev.sourceText;
    probeSeg.translation = ev.translationText;
    probeSeg.sameLanguage = ev.sameLanguage;
    const auto nlParts = splitModelNewlineSegments(probeSeg);
    if (nlParts.size() >= 2u) {
        ev.segments.reserve(nlParts.size());
        for (const auto& sp : nlParts) {
            ev.segments.push_back(CaptionTranslatedSegment{
                sp.original, sp.translation, sp.sameLanguage || ev.sameLanguage
            });
        }
    }
    center.onNativeTurnUpdated(ev);
}

bool CaptionFallbackPipeline::coalesceQueuedAudioChunk(SpeechAudioChunk& tail,
                                                       SpeechAudioChunk&& incoming,
                                                       size_t maxCoalescedSamples) {
    if (incoming.pcm16Mono.empty()) return true;
    if (tail.endedWithFullPause && !incoming.isContinuation) return false;
    const size_t stripOverlap = (incoming.leadingOverlapSamples > 0 &&
                                 incoming.pcm16Mono.size() > incoming.leadingOverlapSamples)
        ? incoming.leadingOverlapSamples : 0;
    const size_t addCount = incoming.pcm16Mono.size() - stripOverlap;
    if (tail.pcm16Mono.size() + addCount > maxCoalescedSamples) return false;
    tail.pcm16Mono.insert(tail.pcm16Mono.end(),
                          incoming.pcm16Mono.begin() + static_cast<std::ptrdiff_t>(stripOverlap),
                          incoming.pcm16Mono.end());
    tail.endedWithFullPause = incoming.endedWithFullPause;
    return true;
}

CaptionFallbackPipeline::CaptionFallbackPipeline() {
    decodeCancel_ = std::make_shared<std::atomic<bool>>(false);
}

void CaptionFallbackPipeline::rotateQueueEpochLocked() {
    ++queueEpoch_;
    if (decodeCancel_) signalCancel(*decodeCancel_);
    decodeCancel_ = std::make_shared<std::atomic<bool>>(false);
}

bool CaptionFallbackPipeline::isChunkEpochCurrent(uint64_t gen, uint64_t epoch) const {
    std::lock_guard<std::mutex> lk(queueMu_);
    return !workerExit_ && gen == activeQueueGen_ && epoch == queueEpoch_;
}

void CaptionFallbackPipeline::spawnSlotLocked(size_t idx) {
    if (workerExit_ || idx >= 2u || slotLive_[idx]) return;
    if (workers_[idx].joinable()) retiredWorkers_.push_back(std::move(workers_[idx]));
    slotLive_[idx] = true;
    workers_[idx] = std::thread([this, idx]() { workerLoop(idx); });
}

void CaptionFallbackPipeline::scaleWorkersLocked() {
    if (workerExit_ || !sessionActive_ || chunkQueue_.empty()) return;
    const bool locOnly = localOnly_.load(std::memory_order_acquire);
    if (!slotLive_[0] && (!slotLive_[1] || locOnly)) spawnSlotLocked(0);
    if (locOnly || (slotLive_[0] && slotLive_[1]) || busyWorkers_ < 1) return;
    const size_t idleIdx = slotLive_[0] ? 1u : 0u;
    const auto& front = chunkQueue_.front().chunk;
    if (!front.isContinuation || !peerOwnsLatestTurnLocked(idleIdx)) spawnSlotLocked(idleIdx);
}

void CaptionFallbackPipeline::reapRetiredThreads() { reapRetiredCaptionThreads(queueMu_, retiredWorkers_); }

size_t CaptionFallbackPipeline::liveWorkerCount() const {
    std::lock_guard<std::mutex> lk(queueMu_);
    return (slotLive_[0] ? 1u : 0u) + (slotLive_[1] ? 1u : 0u);
}
bool CaptionFallbackPipeline::hasUnreapedWorkers() const {
    std::lock_guard<std::mutex> lk(queueMu_);
    return !retiredWorkers_.empty();
}
void CaptionFallbackPipeline::setIdleTimeoutMsForTests(uint32_t ms) {
    { std::lock_guard<std::mutex> lk(queueMu_); idleTimeoutMs_ = ms; }
    queueCv_.notify_all();
}
void CaptionFallbackPipeline::setOnWorkerRetired(std::function<void()> fn) {
    std::lock_guard<std::mutex> lk(queueMu_);
    onWorkerRetired_ = std::move(fn);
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

void CaptionFallbackPipeline::setLocalOnly(bool localOnly) {
    localOnly_.store(localOnly, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(queueMu_);
        if (sessionActive_) scaleWorkersLocked();
    }
    queueCv_.notify_all();
}

bool CaptionFallbackPipeline::feedPcm16(const int16_t* pcm, size_t count, bool acceptChunks) {
    std::vector<SpeechAudioChunk> emitted;
    bool inSpeech = false;
    {
        std::lock_guard<std::mutex> vlk(vadMu_);
        levelScratch_.assign(pcm, pcm + count);
        speechLeveler_.processInPlace(levelScratch_.data(), levelScratch_.size());
        vad_.feedPcm16(levelScratch_.data(), levelScratch_.size(),
                       [&emitted](SpeechAudioChunk&& ch) { emitted.push_back(std::move(ch)); });
        inSpeech = vad_.isInSpeech();
    }
    if (acceptChunks) {
        for (auto& ch : emitted) enqueueChunk(std::move(ch));
    }
    return inSpeech;
}

void CaptionFallbackPipeline::enqueueChunk(SpeechAudioChunk&& chunk) {
    if (chunk.pcm16Mono.empty()) return;
    reapRetiredThreads();
    {
        std::lock_guard<std::mutex> lk(queueMu_);
        if (workerExit_) return;
        sessionActive_ = true;
        if (!chunkQueue_.empty() && chunkQueue_.back().gen == activeQueueGen_ &&
            chunkQueue_.back().epoch == queueEpoch_) {
            if (coalesceQueuedAudioChunk(chunkQueue_.back().chunk, std::move(chunk), kMaxCoalescedSamples)) {
                scaleWorkersLocked();
                queueCv_.notify_all();
                return;
            }
        }
        bool droppedFront = false;
        while (chunkQueue_.size() >= kMaxQueuedChunks) {
            chunkQueue_.pop_front();
            droppedFront = true;
        }
        chunkQueue_.push_back(QueuedAudioChunk{ std::move(chunk), activeQueueGen_, queueEpoch_ });
        if (droppedFront) {
            auto& front = chunkQueue_.front().chunk;
            front.isContinuation = false;
            front.leadingOverlapSamples = 0;
            omniAccumSegId_ = 0;
            omniAccumPcm_.clear();
        }
        scaleWorkersLocked();
    }
    queueCv_.notify_all();
}

void CaptionFallbackPipeline::resetVad() {
    { std::lock_guard<std::mutex> vlk(vadMu_); vad_.reset(); speechLeveler_.reset(); }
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
    for (auto& ch : flushed) enqueueChunk(std::move(ch));
}

void CaptionFallbackPipeline::resetQueueSession(uint64_t newGen, bool keepSessionActive) {
    resetVad();
    {
        std::lock_guard<std::mutex> lk(queueMu_);
        sessionActive_ = keepSessionActive;
        activeQueueGen_ = newGen;
        rotateQueueEpochLocked();
        chunkQueue_.clear();
        latestAllocatedSegId_ = omniAccumSegId_ = 0;
        omniAccumPcm_.clear();
    }
    queueCv_.notify_all();
}

void CaptionFallbackPipeline::resetSession(uint64_t newGen) { resetQueueSession(newGen, true); }
void CaptionFallbackPipeline::stopSession(uint64_t newGen) { resetQueueSession(newGen, false); }

void CaptionFallbackPipeline::shutdownBlocking() {
    stopSession(activeQueueGen_);
    {
        std::unique_lock<std::mutex> lk(queueMu_);
        idleCv_.wait(lk, [&]() { return busyWorkers_ == 0 && !slotLive_[0] && !slotLive_[1] && chunkQueue_.empty(); });
    }
    reapRetiredThreads();
}

void CaptionFallbackPipeline::shutdownWorkers() {
    {
        std::unique_lock<std::mutex> lk(queueMu_);
        workerExit_ = true;
        sessionActive_ = false;
        rotateQueueEpochLocked();
        chunkQueue_.clear();
        omniAccumSegId_ = 0;
        omniAccumPcm_.clear();
        queueCv_.notify_all();
        idleCv_.wait(lk, [&]() { return !slotLive_[0] && !slotLive_[1]; });
    }
    reapRetiredThreads();
    for (auto& w : workers_) if (w.joinable()) w.join();
    setCallbacks({});
}

bool CaptionFallbackPipeline::hasActiveWork() const {
    if (inFlightChunks_.load(std::memory_order_acquire) > 0) return true;
    std::lock_guard<std::mutex> lk(queueMu_);
    return !chunkQueue_.empty();
}

bool CaptionFallbackPipeline::isCurrentCallbackCancelled(uint64_t expectedClearEpoch) const {
    if (g_activeFbPipe != this) return false;
    if (g_activeFbCancel && g_activeFbCancel->load(std::memory_order_acquire)) return true;
    return expectedClearEpoch != 0 && g_activeFbClearEpoch != 0 && g_activeFbClearEpoch != expectedClearEpoch;
}

void CaptionFallbackPipeline::workerLoop(size_t workerIdx) {
    while (true) {
        SpeechAudioChunk chunk;
        uint64_t chunkGen = 0;
        uint64_t chunkEpoch = 0;
        std::shared_ptr<std::atomic<bool>> chunkDecodeCancel;
        bool hadPeerOwningLatest = false;

        {
            std::unique_lock<std::mutex> qlk(queueMu_);
            auto retireSlotLocked = [&]() {
                slotLive_[workerIdx] = false;
                if (workers_[workerIdx].joinable()) retiredWorkers_.push_back(std::move(workers_[workerIdx]));
                if (!workerExit_ && sessionActive_ && !chunkQueue_.empty()) scaleWorkersLocked();
                idleCv_.notify_all();
                auto onRetire = onWorkerRetired_;
                qlk.unlock();
                if (onRetire) onRetire();
            };
            bool timedOut = false, hasIdleDeadline = false;
            uint32_t armedIdleMs = 0;
            std::chrono::steady_clock::time_point idleDeadline{};
            while (true) {
                if (workerExit_ || (workerIdx > 0 && localOnly_.load(std::memory_order_acquire))) {
                    retireSlotLocked();
                    return;
                }
                while (!chunkQueue_.empty() &&
                       (chunkQueue_.front().gen != activeQueueGen_ || chunkQueue_.front().epoch != queueEpoch_)) {
                    chunkQueue_.pop_front();
                }
                if (!chunkQueue_.empty() &&
                    !(chunkQueue_.front().chunk.isContinuation && peerOwnsLatestTurnLocked(workerIdx))) {
                    QueuedAudioChunk q = std::move(chunkQueue_.front());
                    chunkQueue_.pop_front();
                    chunk = std::move(q.chunk);
                    chunkGen = q.gen;
                    chunkEpoch = q.epoch;
                    chunkDecodeCancel = decodeCancel_;
                    hadPeerOwningLatest = peerOwnsLatestTurnLocked(workerIdx);
                    workerPreparingTurn_[workerIdx] = true;
                    ++busyWorkers_;
                    break;
                }
                if (!sessionActive_ || timedOut || idleTimeoutMs_ == 0) {
                    retireSlotLocked();
                    return;
                }
                if (!hasIdleDeadline || armedIdleMs != idleTimeoutMs_) {
                    armedIdleMs = idleTimeoutMs_;
                    idleDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(armedIdleMs);
                    hasIdleDeadline = true;
                }
                if (queueCv_.wait_until(qlk, idleDeadline) == std::cv_status::timeout) timedOut = true;
            }
        }

        struct ScopedBusyGuard {
            CaptionFallbackPipeline* self = nullptr;
            size_t idx = 0;
            ~ScopedBusyGuard() {
                bool notifyIdle = false, notifyNext = false;
                {
                    std::lock_guard<std::mutex> lk(self->queueMu_);
                    self->workerPreparingTurn_[idx] = false;
                    self->workerOwnedSegId_[idx] = 0;
                    if (self->busyWorkers_ > 0) --self->busyWorkers_;
                    if (!self->chunkQueue_.empty()) self->scaleWorkersLocked();
                    notifyIdle = (self->busyWorkers_ == 0 && self->chunkQueue_.empty());
                    notifyNext = !self->chunkQueue_.empty();
                }
                if (notifyNext) self->queueCv_.notify_all();
                if (notifyIdle) self->idleCv_.notify_all();
            }
        } busyGuard{ this, workerIdx };

        const Callbacks cbs = copyCallbacks();
        if (!cbs.querySession) continue;

        SessionContextSnapshot sess;
        if (!cbs.querySession(sess) || !sess.active || sess.gen != chunkGen || !sess.modelMgr ||
            !isChunkEpochCurrent(chunkGen, chunkEpoch) ||
            (sess.cancelFlag && sess.cancelFlag->load(std::memory_order_acquire)) ||
            (chunkDecodeCancel && chunkDecodeCancel->load(std::memory_order_acquire))) {
            continue;
        }

        if (!sess.routeResolved) {
            sess.route = resolveCaptionRoute(sess.cfg, *sess.modelMgr);
            sess.routeResolved = true;
            if (cbs.cacheResolvedRoute) cbs.cacheResolvedRoute(sess.gen, sess.route);
        }

        if (sess.route.kind == CaptionRouteKind::Unconfigured) {
            const std::string msg(trUtf8(resolveUiLanguage(sess.cfg.uiLanguage), StrId::CapStatusNeedAiOrModel));
            if (cbs.onStatus) cbs.onStatus(sess.gen, false, true, msg, false);
            continue;
        }

        const std::atomic<bool>* cbCancel = sess.cancelFlag ? sess.cancelFlag.get() : chunkDecodeCancel.get();
        CaptionTurnReservation resv;
        std::string rollingContextBlock;
        std::string asrContinuationPrompt;
        {
            ScopedFallbackCbEmit cbScope(this, cbCancel, sess.clearEpoch);
            if (!cbs.withCenter ||
                !cbs.withCenter(sess.gen, false, [&](CaptionCenter& ct) {
                    const uint64_t now = platform::monotonicMs();
                    resv = ct.reserveTurn(chunk.isContinuation, now,
                                          /*allowExtendTail=*/!hadPeerOwningLatest,
                                          /*allowExtendStreamingTail=*/!hadPeerOwningLatest);
                    rollingContextBlock = ct.buildContextReasonerTranscript(4, 480);
                    asrContinuationPrompt = ct.buildRecentFinalizedSourcePrompt(2, 180, resv.pieceId, now);
                })) {
                continue;
            }
        }
        const uint64_t segId = resv.pieceId;
        const bool extendingExisting = resv.extendedExisting;
        SpeechAudioChunk effectiveChunk = std::move(chunk);
        bool wakeWaitingPeer = false;
        {
            std::lock_guard<std::mutex> lk(queueMu_);
            workerOwnedSegId_[workerIdx] = segId;
            if (segId > latestAllocatedSegId_) latestAllocatedSegId_ = segId;
            workerPreparingTurn_[workerIdx] = false;
            if (!chunkQueue_.empty()) scaleWorkersLocked();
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
                        effectiveChunk.leadingOverlapSamples = 0;
                        effectiveChunk.isFullUtteranceWindow = true;
                    } else {
                        omniAccumSegId_ = 0;
                        omniAccumPcm_.clear();
                    }
                } else {
                    omniAccumSegId_ = 0;
                    omniAccumPcm_.clear();
                }
            }
        }
        if (wakeWaitingPeer) queueCv_.notify_all();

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

        auto isCancelledOrStale = [&]() {
            return (sess.cancelFlag && sess.cancelFlag->load(std::memory_order_acquire)) ||
                   (chunkDecodeCancel && chunkDecodeCancel->load(std::memory_order_acquire)) ||
                   !isChunkEpochCurrent(chunkGen, chunkEpoch);
        };

        CaptionTurnCallbacks turnCbs;
        turnCbs.onStatus = [&](const std::string& st) {
            if (!isCancelledOrStale() && cbs.onStatus) cbs.onStatus(sess.gen, true, false, st, false);
        };
        turnCbs.onOriginalDraft = [&](const std::string& draft) {
            if (isCancelledOrStale() || trimCaptionWhitespace(draft).empty()) return;
            bool changed = false;
            if (cbs.withCenter) {
                ScopedFallbackCbEmit cbScope(this, cbCancel, sess.clearEpoch);
                cbs.withCenter(sess.gen, true, [&](CaptionCenter& ct) {
                    const uint64_t prevVer = ct.version();
                    const uint64_t now = platform::monotonicMs();
                    if (isTwoStageDecoupled) {
                        CaptionAsrTurnUpdated ev;
                        ev.turnId = resv.turnId;
                        ev.text = draft;
                        ev.isFinal = false;
                        ev.nowMs = now;
                        ct.onAsrUpdated(ev);
                    } else {
                        CaptionNativeTurnUpdated ev;
                        ev.turnId = resv.turnId;
                        ev.sourceText = draft;
                        ev.isContinuation = isCont;
                        ev.nowMs = now;
                        ct.onNativeTurnUpdated(ev);
                    }
                    changed = (ct.version() != prevVer);
                });
            }
            if (changed) { emittedFirstVisible = true; if (cbs.notifyUi) cbs.notifyUi(); }
        };
        turnCbs.onStreamingUpdate = [&](const ParsedCaptionTurn& partial) {
            if (isCancelledOrStale() || partial.explicitlyEmpty || trimCaptionWhitespace(partial.original).empty()) return;
            const uint64_t now = platform::monotonicMs();
            bool changed = false;
            if (cbs.withCenter) {
                ScopedFallbackCbEmit cbScope(this, cbCancel, sess.clearEpoch);
                cbs.withCenter(sess.gen, true, [&](CaptionCenter& ct) {
                    const uint64_t prevVer = ct.version();
                    CaptionNativeTurnUpdated ev;
                    ev.turnId = resv.turnId;
                    ev.sourceText = partial.original;
                    ev.translationText = partial.translation;
                    ev.sameLanguage = partial.explicitSameLanguage;
                    ev.isContinuation = isCont;
                    ev.nowMs = now;
                    ct.onNativeTurnUpdated(ev);
                    changed = (ct.version() != prevVer);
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
        const std::atomic<bool>* execCancel = sess.cancelFlag ? sess.cancelFlag.get() : chunkDecodeCancel.get();
        CaptionTurnOutcome res = executeCaptionChunk(
            sess.cfg, sess.route, effectiveChunk, dispMode, rollingContextBlock, asrContinuationPrompt,
            sess.prepareLocalLlm, turnCbs, execCancel,
            resv.existingSource, resv.existingTranslation,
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

        if (isCancelledOrStale()) {
            if (!extendingExisting && isChunkEpochCurrent(chunkGen, chunkEpoch) && cbs.withCenter) {
                cbs.withCenter(sess.gen, false, [&](CaptionCenter& ct) {
                    ct.discardReservedPiece(segId, platform::monotonicMs());
                });
            }
            continue;
        }
        if (cbs.onChunkFinished) {
            ScopedFallbackCbEmit cbScope(this, cbCancel, sess.clearEpoch);
            cbs.onChunkFinished(sess.gen, resv, isCont, dispMode, sess.cfg, sess.route, res);
        }
    }
}

} // namespace hoverdict
