#include "caption/caption_translator.h"
#include "ai/ai_chat_transport.h"
#include "common/cancel_signal.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <chrono>
#include <utility>

namespace hoverdict {

namespace {

thread_local const CaptionTranslationPool* g_activeCbEmitPool = nullptr;

struct ScopedPoolCallbackEmit {
    std::unique_lock<std::mutex> lock;
    const CaptionTranslationPool* prevPool = g_activeCbEmitPool;
    ScopedPoolCallbackEmit(const CaptionTranslationPool* pool, std::mutex& mu) {
        if (g_activeCbEmitPool != pool) lock = std::unique_lock<std::mutex>(mu);
        g_activeCbEmitPool = pool;
    }
    ~ScopedPoolCallbackEmit() { g_activeCbEmitPool = prevPool; }
};

bool isModelUnavailableError(const std::string& err) {
    const std::string lo = toLowerAscii(err);
    if (lo.find("http 404") != std::string::npos || lo.find("model_not_found") != std::string::npos ||
        lo.find("invalid model") != std::string::npos) return true;
    if (lo.find("model") == std::string::npos) return false;
    return lo.find("not found") != std::string::npos || lo.find("not supported") != std::string::npos ||
           lo.find("does not exist") != std::string::npos || lo.find("unknown model") != std::string::npos ||
           lo.find("unavailable") != std::string::npos;
}

std::string effectiveTargetLanguage(const CaptionTranslateTarget& t, const CaptionLlmEffect& eff) {
    if (!t.targetLanguage.empty()) return t.targetLanguage;
    if (!eff.targetLanguage().empty()) return eff.targetLanguage();
    return "Simplified Chinese";
}

bool isLocalTranslateTarget(const CaptionTranslateTarget& t) {
    return t.isLocalServer || ai_detail::isLocalEndpointUrl(t.endpoint);
}

std::string buildDedicatedMtUserPrompt(const std::string& activeModel,
                                       const std::string& destLang,
                                       const std::string& sceneContextBlock,
                                       const std::string& sourceText) {
    const bool barePromptOnly = (toLowerAscii(activeModel).find("translategemma") != std::string::npos);
    std::string out;
    if (!barePromptOnly && !trimAscii(sceneContextBlock).empty()) {
        out += trimAscii(sceneContextBlock) + "\n";
    }
    std::string notes = "if already completely in " + destLang + ", output [SAME]; keep any " + destLang + " words as-is";
    if (!barePromptOnly) {
        if (!out.empty()) notes = "use <scene> for terminology only; never repeat it; " + notes;
        notes += "; omit a trailing period if the sentence is unfinished";
    }
    out += "Translate ONLY the following spoken subtitle into natural " + destLang +
           " (" + notes + "):\n" + sourceText;
    return out;
}

CaptionLlmProposalCompleted makeFailedProposal(const CaptionLlmEffect& eff,
                                               bool isFinalJob,
                                               uint64_t effRev,
                                               const std::string& targetLang,
                                               const std::string& model,
                                               uint64_t nowMs) {
    CaptionLlmProposalCompleted ev;
    ev.epoch = eff.epoch;
    ev.jobId = eff.jobId;
    ev.pieceId = eff.pieceId;
    ev.basedOnSourceRev = effRev;
    ev.sentSource = eff.sourceText();
    ev.ok = false;
    ev.isFinalJob = isFinalJob;
    ev.targetLanguage = targetLang;
    ev.model = model;
    ev.nowMs = nowMs;
    return ev;
}

} // namespace

CaptionTranslateJob CaptionTranslateJob::fromSinglePiece(uint64_t sessionGen,
                                                         uint64_t pieceId,
                                                         const std::string& sourceText,
                                                         bool isFinal,
                                                         const CaptionTranslateTarget& target,
                                                         uint64_t epoch,
                                                         uint64_t jobId,
                                                         uint64_t sourceRev) {
    CaptionTranslateJob job;
    job.sessionGen = sessionGen;
    job.target = target;
    job.effect.kind = CaptionLlmEffectKind::Submit;
    job.effect.epoch = epoch;
    job.effect.jobId = jobId;
    job.effect.pieceId = pieceId;
    job.effect.basedOnSourceRev = sourceRev;
    job.effect.isFinal = isFinal;
    job.effect.window.targetLanguage = target.targetLanguage.empty() ? "Simplified Chinese" : target.targetLanguage;
    job.effect.window.focusId = pieceId;
    job.effect.window.focusSourceRev = sourceRev;
    job.effect.window.focusIsFinal = isFinal;
    job.effect.window.pieces.push_back(CaptionLlmPieceView{ pieceId, isFinal, sourceText, false, {} });
    return job;
}

CaptionTranslationPool::CaptionTranslationPool() = default;

void CaptionTranslationPool::wakeIdleWorkersLocked(size_t count) {
    while (count > 0 && !idleWorkers_.empty()) {
        WorkerNode* top = idleWorkers_.back();
        idleWorkers_.pop_back();
        if (top) top->cv.notify_one();
        --count;
    }
}

void CaptionTranslationPool::wakeAllIdleWorkersLocked() {
    wakeIdleWorkersLocked(idleWorkers_.size());
}

CaptionTranslationPool::~CaptionTranslationPool() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        exit_ = true;
        sessionActive_ = false;
        resetQueueAndCachesLocked();
        wakeAllIdleWorkersLocked();
    }
    shutdownBlocking();
    for (auto& n : workers_) if (n && n->thread.joinable()) n->thread.join();
}

void CaptionTranslationPool::shutdownBlocking() {
    {
        std::unique_lock<std::mutex> lk(mu_);
        sessionActive_ = false;
        resetQueueAndCachesLocked();
        wakeAllIdleWorkersLocked();
        retiredCv_.wait(lk, [&]() { return liveWorkers_ == 0; });
    }
    reapRetiredThreads();
}

void CaptionTranslationPool::reapRetiredThreads() {
    reapRetiredCaptionThreads(mu_, retiredWorkers_);
}

size_t CaptionTranslationPool::liveWorkerCount() const {
    std::lock_guard<std::mutex> lk(mu_);
    return liveWorkers_;
}

bool CaptionTranslationPool::hasUnreapedWorkers() const {
    std::lock_guard<std::mutex> lk(mu_);
    return !retiredWorkers_.empty();
}

void CaptionTranslationPool::setIdleTimeoutMsForTests(uint32_t ms) {
    std::lock_guard<std::mutex> lk(mu_);
    idleTimeoutMs_ = ms;
    wakeAllIdleWorkersLocked();
}

void CaptionTranslationPool::setForceCloudConcurrencyForTests(bool force) {
    std::lock_guard<std::mutex> lk(mu_);
    forceCloudConcurrencyForTests_ = force;
}

void CaptionTranslationPool::setOnWorkerRetired(std::function<void()> fn) {
    std::lock_guard<std::mutex> lk(mu_);
    onWorkerRetired_ = std::move(fn);
}

int CaptionTranslationPool::findBestRunnablePendingLocked() const {
    int bestIdx = -1;
    for (size_t i = 0; i < pending_.size(); ++i) {
        const auto& cand = pending_[i];
        if (cand.job.sessionGen != activeSessionGen_ || cand.poolEpoch != poolEpoch_) continue;
        const bool isLocal = forceCloudConcurrencyForTests_ ? cand.job.target.isLocalServer
                                                            : isLocalTranslateTarget(cand.job.target);
        if (isLocal && activeLocalCount_ >= 1) continue;

        bool segBusy = false;
        for (const auto& slot : inFlight_) {
            if (slot.segId == cand.job.effect.pieceId &&
                (isLocal || !slot.cancel || !slot.cancel->load(std::memory_order_acquire))) {
                segBusy = true;
                break;
            }
        }
        if (segBusy) continue;

        if (bestIdx < 0) {
            bestIdx = static_cast<int>(i);
        } else {
            const auto& cur = pending_[static_cast<size_t>(bestIdx)];
            const bool candFin = cand.job.effect.isFinal;
            const bool curFin = cur.job.effect.isFinal;
            if ((candFin && !curFin) ||
                (candFin == curFin &&
                 (candFin ? (cand.job.effect.pieceId < cur.job.effect.pieceId)
                          : (cand.job.effect.pieceId > cur.job.effect.pieceId)))) {
                bestIdx = static_cast<int>(i);
            }
        }
    }
    return bestIdx;
}

size_t CaptionTranslationPool::countRunnablePendingLocked() const {
    size_t count = 0;
    bool localAvail = (activeLocalCount_ == 0);
    for (const auto& cand : pending_) {
        if (cand.job.sessionGen != activeSessionGen_ || cand.poolEpoch != poolEpoch_) continue;
        const bool isLocal = forceCloudConcurrencyForTests_ ? cand.job.target.isLocalServer
                                                            : isLocalTranslateTarget(cand.job.target);
        if (isLocal && !localAvail) continue;

        bool segBusy = false;
        for (const auto& slot : inFlight_) {
            if (slot.segId == cand.job.effect.pieceId &&
                (isLocal || !slot.cancel || !slot.cancel->load(std::memory_order_acquire))) {
                segBusy = true;
                break;
            }
        }
        if (segBusy) continue;

        if (isLocal) localAvail = false;
        ++count;
    }
    return count;
}

void CaptionTranslationPool::scaleWorkersLocked() {
    if (exit_ || !sessionActive_) return;
    const size_t runnablePending = countRunnablePendingLocked();
    if (runnablePending == 0) return;
    const size_t selfCallbackDiscount = (g_activeCbEmitPool == this && busyWorkers_ > 0) ? 1u : 0u;
    const size_t occupied = busyWorkers_ - selfCallbackDiscount;
    const size_t desired = std::min(kPoolThreads, occupied + runnablePending);
    while (liveWorkers_ < desired) {
        auto node = std::make_unique<WorkerNode>();
        WorkerNode* raw = node.get();
        ++liveWorkers_;
        workers_.push_back(std::move(node));
        raw->thread = std::thread([this, raw]() { workerMain(raw); });
    }
}

std::string CaptionTranslationPool::resolveEffectiveModelLocked(const std::string& endpoint,
                                                                const std::string& requestedModel) const {
    auto it = activeModelFallback_.find(endpoint + "|" + requestedModel);
    return (it != activeModelFallback_.end() && !it->second.empty()) ? it->second : requestedModel;
}

void CaptionTranslationPool::resetQueueAndCachesLocked() {
    ++poolEpoch_;
    pending_.clear();
    latestSeqBySeg_.clear();
    latestFinalSeqBySeg_.clear();
    latestAppliedSeqBySeg_.clear();
    for (auto& slot : inFlight_) if (slot.cancel) signalCancel(*slot.cancel);
}

void CaptionTranslationPool::configure(const AppConfig& cfg, CaptionTranslateCallbacks cbs) {
    reapRetiredThreads();
    bool wake = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const bool aiChanged = (cfgSnap_.ai != cfg.ai);
        const bool langChanged = (cfgSnap_.targetLanguage != cfg.targetLanguage);
        if (aiChanged) activeModelFallback_.clear();
        if (aiChanged || langChanged) { resetQueueAndCachesLocked(); wake = true; }
        cfgSnap_ = cfg;
        cbs_ = std::move(cbs);
        if (!pending_.empty()) {
            sessionActive_ = true;
            scaleWorkersLocked();
            wake = true;
        }
        if (wake) wakeAllIdleWorkersLocked();
    }
}

void CaptionTranslationPool::resetSession(uint64_t newSessionGen) {
    std::lock_guard<std::mutex> lk(mu_);
    activeSessionGen_ = newSessionGen;
    sessionActive_ = true;
    resetQueueAndCachesLocked();
    wakeAllIdleWorkersLocked();
}

void CaptionTranslationPool::stopSession(uint64_t newSessionGen) {
    std::lock_guard<std::mutex> lk(mu_);
    activeSessionGen_ = newSessionGen;
    sessionActive_ = false;
    resetQueueAndCachesLocked();
    wakeAllIdleWorkersLocked();
}

void CaptionTranslationPool::promoteToFinal(uint64_t sessionGen,
                                            uint64_t pieceId,
                                            uint64_t jobId,
                                            uint64_t newSourceRev) {
    if (pieceId == 0) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (exit_ || sessionGen != activeSessionGen_) return;
    for (auto& slot : inFlight_) {
        if (slot.segId == pieceId && (jobId == 0 || slot.externalJobId == jobId) &&
            slot.cancel && !slot.cancel->load(std::memory_order_acquire)) {
            slot.isFinal = true;
            if (slot.promotedFinal) slot.promotedFinal->store(true, std::memory_order_release);
            if (slot.promotedSourceRev && newSourceRev > 0) {
                slot.promotedSourceRev->store(newSourceRev, std::memory_order_release);
            }
            if (slot.seq > latestSeqBySeg_[pieceId]) latestSeqBySeg_[pieceId] = slot.seq;
            latestFinalSeqBySeg_[pieceId] = slot.seq;
        }
    }
    for (auto& q : pending_) {
        if (q.job.effect.pieceId == pieceId && (jobId == 0 || q.job.effect.jobId == jobId)) {
            q.job.effect.isFinal = true;
            if (newSourceRev > 0) {
                q.job.effect.basedOnSourceRev = newSourceRev;
                q.job.effect.window.focusSourceRev = newSourceRev;
                q.job.effect.window.focusIsFinal = true;
                for (auto& pv : q.job.effect.window.pieces) {
                    if (pv.id == pieceId) pv.isFinal = true;
                }
            }
            latestFinalSeqBySeg_[pieceId] = q.seq;
        }
    }
}

void CaptionTranslationPool::cancelJob(uint64_t sessionGen, uint64_t pieceId, uint64_t jobId) {
    if (pieceId == 0) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (exit_ || sessionGen != activeSessionGen_) return;
    if (jobId == 0) {
        const uint64_t seq = ++nextJobSeq_;
        latestSeqBySeg_[pieceId] = latestAppliedSeqBySeg_[pieceId] = seq;
        latestFinalSeqBySeg_.erase(pieceId);
    }
    pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [&](const QueuedEntry& e) {
        return e.job.effect.pieceId == pieceId && (jobId == 0 || e.job.effect.jobId == jobId);
    }), pending_.end());
    for (auto& slot : inFlight_) {
        if (slot.segId == pieceId && (jobId == 0 || slot.externalJobId == jobId) && slot.cancel) {
            signalCancel(*slot.cancel);
        }
    }
}

bool CaptionTranslationPool::isSegmentInFlight(uint64_t segId) const {
    if (segId == 0) return false;
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& slot : inFlight_) {
        if (slot.segId == segId && (!slot.cancel || !slot.cancel->load(std::memory_order_acquire))) return true;
    }
    return false;
}

bool CaptionTranslationPool::hasActiveWork() const {
    std::lock_guard<std::mutex> lk(mu_);
    return !pending_.empty() || !inFlight_.empty();
}

void CaptionTranslationPool::submit(CaptionTranslateJob job) {
    const uint64_t segId = job.effect.pieceId;
    if (segId == 0 || !job.effect.window.valid() || trimAscii(job.effect.sourceText()).empty() ||
        job.target.endpoint.empty() || job.target.model.empty()) {
        return;
    }

    reapRetiredThreads();
    const std::string effTargetLang = effectiveTargetLanguage(job.target, job.effect);
    std::vector<CaptionTranslateJob> evictedFinals;
    CaptionTranslateCallbacks evictedCbs;
    bool notifyWorker = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (exit_ || job.sessionGen != activeSessionGen_) return;
        sessionActive_ = true;
        if (!job.effect.isFinal && latestFinalSeqBySeg_.find(segId) != latestFinalSeqBySeg_.end()) return;
        if (!job.effect.isFinal && (forceCloudConcurrencyForTests_ ? job.target.isLocalServer
                                                                   : isLocalTranslateTarget(job.target))) {
            size_t queuedFinals = 0;
            for (const auto& q : pending_) if (q.job.effect.isFinal) ++queuedFinals;
            if (queuedFinals >= 2u) return;
        }

        const uint64_t seq = ++nextJobSeq_;
        if (job.effect.jobId == 0) job.effect.jobId = seq;
        latestSeqBySeg_[segId] = seq;
        if (job.effect.isFinal) latestFinalSeqBySeg_[segId] = seq;

        if (latestSeqBySeg_.size() > 256) {
            const uint64_t minKeep = (segId > 128) ? (segId - 128) : 0;
            auto prune = [minKeep](auto& mp) {
                for (auto it = mp.begin(); it != mp.end(); ) it = (it->first < minKeep) ? mp.erase(it) : std::next(it);
            };
            prune(latestSeqBySeg_); prune(latestFinalSeqBySeg_); prune(latestAppliedSeqBySeg_);
        }

        const std::string wantModel = resolveEffectiveModelLocked(job.target.endpoint, job.target.model);
        for (auto& slot : inFlight_) {
            if (slot.segId != segId || slot.seq >= seq || !slot.cancel ||
                slot.cancel->load(std::memory_order_acquire)) continue;
            if (job.effect.isFinal || slot.targetLang != effTargetLang || slot.model != wantModel) {
                signalCancel(*slot.cancel);
            }
        }

        bool coalesced = false;
        for (auto& q : pending_) {
            if (q.job.effect.pieceId == segId) {
                if (q.job.effect.isFinal && !job.effect.isFinal) return;
                q.job = std::move(job);
                q.seq = seq;
                q.poolEpoch = poolEpoch_;
                coalesced = notifyWorker = true;
                break;
            }
        }
        if (!coalesced) {
            while (pending_.size() >= 10) {
                auto specIt = std::find_if(pending_.begin(), pending_.end(),
                                           [](const QueuedEntry& e) { return !e.job.effect.isFinal; });
                if (specIt != pending_.end()) {
                    pending_.erase(specIt);
                } else {
                    if (evictedFinals.empty()) evictedCbs = cbs_;
                    evictedFinals.push_back(std::move(pending_.front().job));
                    pending_.pop_front();
                }
            }
            pending_.push_back(QueuedEntry{ std::move(job), seq, poolEpoch_ });
            notifyWorker = true;
        }
        if (notifyWorker) {
            scaleWorkersLocked();
            wakeIdleWorkersLocked(countRunnablePendingLocked());
        }
    }
    if (!evictedFinals.empty() && evictedCbs.onProposalCompleted) {
        ScopedPoolCallbackEmit emitScope(this, cbEmitMu_);
        const uint64_t nowMs = platform::monotonicMs();
        for (const auto& ev : evictedFinals) {
            const std::string lang = effectiveTargetLanguage(ev.target, ev.effect);
            evictedCbs.onProposalCompleted(
                ev.sessionGen,
                makeFailedProposal(ev.effect, true, ev.effect.basedOnSourceRev, lang, ev.target.model, nowMs),
                "Translation backlog evicted");
        }
    }
}

bool CaptionTranslationPool::popNextJob(WorkerNode* selfNode,
                                        bool& inOutWasBusy,
                                        QueuedEntry& outEntry,
                                        std::shared_ptr<std::atomic<bool>>& outCancel,
                                        std::shared_ptr<std::atomic<bool>>& outPromotedFinal,
                                        std::shared_ptr<std::atomic<uint64_t>>& outPromotedRev) {
    std::unique_lock<std::mutex> lk(mu_);
    if (inOutWasBusy) {
        if (busyWorkers_ > 0) --busyWorkers_;
        inOutWasBusy = false;
    }
    auto retireSelfLocked = [&]() -> bool {
        if (liveWorkers_ > 0) --liveWorkers_;
        if (selfNode && selfNode->thread.joinable()) retiredWorkers_.push_back(std::move(selfNode->thread));
        auto it = std::find_if(workers_.begin(), workers_.end(),
                               [selfNode](const std::unique_ptr<WorkerNode>& n) { return n.get() == selfNode; });
        if (it != workers_.end()) workers_.erase(it);
        retiredCv_.notify_all();
        auto onRetire = onWorkerRetired_;
        lk.unlock();
        if (onRetire) onRetire();
        return false;
    };

    bool timedOut = false;
    bool hasIdleDeadline = false;
    uint32_t armedIdleTimeoutMs = 0;
    std::chrono::steady_clock::time_point idleDeadline{};
    while (true) {
        if (exit_) return retireSelfLocked();
        const int bestIdx = findBestRunnablePendingLocked();
        if (bestIdx >= 0) {
            outEntry = std::move(pending_[static_cast<size_t>(bestIdx)]);
            pending_.erase(pending_.begin() + bestIdx);
            outCancel = std::make_shared<std::atomic<bool>>(false);
            outPromotedFinal = std::make_shared<std::atomic<bool>>(outEntry.job.effect.isFinal);
            outPromotedRev = std::make_shared<std::atomic<uint64_t>>(outEntry.job.effect.basedOnSourceRev);
            const std::string effLang = effectiveTargetLanguage(outEntry.job.target, outEntry.job.effect);
            const std::string slotModel = resolveEffectiveModelLocked(outEntry.job.target.endpoint, outEntry.job.target.model);
            inFlight_.push_back(InFlightSlot{
                outEntry.job.effect.pieceId,
                outEntry.job.effect.jobId,
                outEntry.seq,
                outEntry.job.effect.isFinal,
                effLang,
                slotModel,
                outCancel,
                outPromotedFinal,
                outPromotedRev
            });
            if (forceCloudConcurrencyForTests_ ? outEntry.job.target.isLocalServer
                                               : isLocalTranslateTarget(outEntry.job.target)) {
                ++activeLocalCount_;
            }
            ++busyWorkers_;
            inOutWasBusy = true;
            return true;
        }

        pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [&](const QueuedEntry& e) {
            return e.job.sessionGen != activeSessionGen_ || e.poolEpoch != poolEpoch_;
        }), pending_.end());
        if (!sessionActive_ || timedOut || idleTimeoutMs_ == 0) return retireSelfLocked();
        if (!hasIdleDeadline || armedIdleTimeoutMs != idleTimeoutMs_) {
            armedIdleTimeoutMs = idleTimeoutMs_;
            idleDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(armedIdleTimeoutMs);
            hasIdleDeadline = true;
        }
        idleWorkers_.push_back(selfNode);
        const auto waitRes = selfNode->cv.wait_until(lk, idleDeadline);
        auto idleIt = std::find(idleWorkers_.begin(), idleWorkers_.end(), selfNode);
        if (idleIt != idleWorkers_.end()) idleWorkers_.erase(idleIt);
        if (waitRes == std::cv_status::timeout) timedOut = true;
    }
}

void CaptionTranslationPool::workerMain(WorkerNode* selfNode) {
    bool wasBusy = false;
    while (true) {
        QueuedEntry entry;
        std::shared_ptr<std::atomic<bool>> cancel, promotedFinal;
        std::shared_ptr<std::atomic<uint64_t>> promotedRev;
        if (!popNextJob(selfNode, wasBusy, entry, cancel, promotedFinal, promotedRev)) break;

        const uint64_t segId = entry.job.effect.pieceId;
        bool isLocal = false;
        AppConfig cfg;
        CaptionTranslateCallbacks cbs;
        std::string activeModel;
        const std::string fallbackKey = entry.job.target.endpoint + "|" + entry.job.target.model;
        {
            std::lock_guard<std::mutex> lk(mu_);
            isLocal = forceCloudConcurrencyForTests_ ? entry.job.target.isLocalServer
                                                     : isLocalTranslateTarget(entry.job.target);
            cfg = cfgSnap_;
            cbs = cbs_;
            activeModel = resolveEffectiveModelLocked(entry.job.target.endpoint, entry.job.target.model);
        }
        const std::string targetLang = effectiveTargetLanguage(entry.job.target, entry.job.effect);

        auto checkCurrentLocked = [&](bool effFinal) -> bool {
            if (cancel->load(std::memory_order_acquire) || exit_ ||
                entry.job.sessionGen != activeSessionGen_ || entry.poolEpoch != poolEpoch_) return false;
            auto fit = latestFinalSeqBySeg_.find(segId);
            if (fit != latestFinalSeqBySeg_.end() && fit->second > entry.seq) return false;
            auto ait = latestAppliedSeqBySeg_.find(segId);
            if (ait != latestAppliedSeqBySeg_.end() && ait->second >= entry.seq) return false;
            if (effFinal) {
                auto it = latestSeqBySeg_.find(segId);
                return it != latestSeqBySeg_.end() && it->second == entry.seq;
            }
            return true;
        };
        auto isStillCurrent = [&]() -> bool {
            if (cancel->load(std::memory_order_acquire)) return false;
            std::lock_guard<std::mutex> lk(mu_);
            return checkCurrentLocked(entry.job.effect.isFinal || promotedFinal->load(std::memory_order_acquire));
        };
        auto releaseAndEmit = [&](bool jobOk, auto&& emitFn) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                for (auto it = inFlight_.begin(); it != inFlight_.end(); ++it) {
                    if (it->cancel == cancel) { inFlight_.erase(it); break; }
                }
                if (isLocal && activeLocalCount_ > 0) --activeLocalCount_;
                const size_t runnable = countRunnablePendingLocked();
                if (runnable > 0) wakeIdleWorkersLocked(runnable);
            }

            ScopedPoolCallbackEmit emitScope(this, cbEmitMu_);
            bool stillCurrent = false, effFinal = false;
            uint64_t effRev = entry.job.effect.basedOnSourceRev;
            {
                std::lock_guard<std::mutex> lk(mu_);
                effFinal = entry.job.effect.isFinal || promotedFinal->load(std::memory_order_acquire);
                const uint64_t pr = promotedRev->load(std::memory_order_acquire);
                if (pr > effRev) effRev = pr;
                stillCurrent = checkCurrentLocked(effFinal);
                if (stillCurrent && !jobOk && !effFinal) {
                    auto lit = latestSeqBySeg_.find(segId);
                    if (lit != latestSeqBySeg_.end() && lit->second > entry.seq) stillCurrent = false;
                }
                if (stillCurrent && jobOk) {
                    auto& applied = latestAppliedSeqBySeg_[segId];
                    if (entry.seq > applied) applied = entry.seq;
                }
            }
            if (stillCurrent) emitFn(effFinal, effRev);
        };

        std::shared_ptr<void> localGuard;
        if (entry.job.target.isBuiltinLocal && cbs.prepareLocalLlm) {
            std::string wakeErr;
            if (!cbs.prepareLocalLlm(cfg, cancel.get(), localGuard, wakeErr)) {
                releaseAndEmit(false, [&](bool effFinal, uint64_t effRev) {
                    if (cbs.onProposalCompleted) {
                        cbs.onProposalCompleted(
                            entry.job.sessionGen,
                            makeFailedProposal(entry.job.effect, effFinal, effRev, targetLang, activeModel, platform::monotonicMs()),
                            wakeErr);
                    }
                });
                continue;
            }
        }

        const bool isDedicatedMt = entry.job.target.isDedicatedMt;
        ai_detail::ChatCallRequest req;
        req.endpoint = entry.job.target.endpoint;
        req.apiKey = entry.job.target.apiKey;
        req.schema = isDedicatedMt ? ai_detail::AiJsonSchemaKind::None : ai_detail::AiJsonSchemaKind::Toon;
        req.preferLowThinking = false;
        req.timeoutMs = isLocal ? 9000 : (entry.job.effect.isFinal ? 7500 : 6500);
        req.cancelFlag = cancel.get();
        req.allowLocalTransientRetry = isLocal;
        req.allowHedge = !isLocal && (entry.job.effect.isFinal || promotedFinal->load(std::memory_order_acquire));

        auto configureRequestBody = [&]() {
            req.model = activeModel;
            if (isDedicatedMt) {
                req.maxTokens = 320;
                req.systemPrompt.clear();
                req.userText = buildDedicatedMtUserPrompt(
                    activeModel, targetLang, entry.job.sceneContextBlock, entry.job.effect.sourceText());
            } else {
                req.maxTokens = 512;
                req.systemPrompt = buildCaptionToonSystemPrompt(targetLang, entry.job.sceneContextBlock);
                req.userText = entry.job.effect.window.toToon();
            }
        };
        configureRequestBody();

        const uint64_t t0 = platform::monotonicMs();
        std::string acc;
        uint64_t lastEmitMs = 0;

        auto emitPartialChecked = [&](const std::string& partialText) {
            if (!cbs.onStreamDelta || partialText.empty()) return;
            ScopedPoolCallbackEmit emitScope(this, cbEmitMu_);
            bool okCur = false, effFinal = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                effFinal = entry.job.effect.isFinal || promotedFinal->load(std::memory_order_acquire);
                okCur = checkCurrentLocked(effFinal);
            }
            if (okCur) {
                cbs.onStreamDelta(entry.job.sessionGen, CaptionLlmStreamDelta{
                    entry.job.effect.epoch,
                    entry.job.effect.jobId,
                    segId,
                    partialText,
                    effFinal,
                    platform::monotonicMs()
                });
            }
        };

        auto runAttempt = [&]() -> ai_detail::ChatCallResponse {
            acc.clear();
            lastEmitMs = 0;
            return ai_detail::executeChatCompletionStream(req, [&](const std::string& delta) {
                acc += delta;
                if (!isStillCurrent()) { signalCancel(*cancel); return; }
                const uint64_t now = platform::monotonicMs();
                if (lastEmitMs != 0 && now - lastEmitMs < 16ULL) return;
                std::string partialOut;
                const bool hasPreview = isDedicatedMt
                    ? !(partialOut = cleanTranslatedCaptionOutput(acc, /*streamingPartial=*/true)).empty()
                    : decodeCaptionToonStreamPreview(acc, partialOut);
                if (hasPreview) {
                    lastEmitMs = now;
                    emitPartialChecked(partialOut);
                }
            });
        };

        ai_detail::ChatCallResponse resp = runAttempt();
        const bool modelUnavailable = !resp.ok && isModelUnavailableError(resp.error);
        const bool finalCloudFallback = !resp.ok && !isLocal &&
                                        (entry.job.effect.isFinal || promotedFinal->load(std::memory_order_acquire));
        if (!resp.ok && !cancel->load(std::memory_order_acquire) &&
            !entry.job.target.fallbackModel.empty() && activeModel != entry.job.target.fallbackModel &&
            (modelUnavailable || finalCloudFallback)) {
            logWarn("LiveCaption [Translate] model '" + activeModel + "' failed (" + resp.error +
                    ") — falling back to '" + entry.job.target.fallbackModel + "'");
            const std::string prevActive = activeModel;
            activeModel = entry.job.target.fallbackModel;
            if (modelUnavailable) {
                std::lock_guard<std::mutex> lk(mu_);
                activeModelFallback_[fallbackKey] = activeModel;
                for (auto& slot : inFlight_) if (slot.cancel == cancel) { slot.model = activeModel; break; }
            }
            configureRequestBody();
            resp = runAttempt();
            if (!modelUnavailable) activeModel = prevActive;
        }

        const std::string rawResult = ai_detail::stripThinkBlocks(acc.empty() ? resp.assistantText : acc);
        const uint64_t doneMs = platform::monotonicMs();
        const uint64_t elapsedMs = doneMs - t0;

        if (!resp.ok) {
            releaseAndEmit(false, [&](bool effFinal, uint64_t effRev) {
                if (!resp.error.empty() && resp.error != "Cancelled") {
                    logWarn("LiveCaption [Translate " + activeModel + "] piece=" + std::to_string(segId) +
                            " failed in " + std::to_string(elapsedMs) + "ms: " + resp.error);
                }
                if (cbs.onProposalCompleted) {
                    cbs.onProposalCompleted(
                        entry.job.sessionGen,
                        makeFailedProposal(entry.job.effect, effFinal, effRev, targetLang, activeModel, doneMs),
                        resp.error);
                }
            });
            continue;
        }

        if (isDedicatedMt) {
            const bool isSame = isSameLanguageCaptionSentinel(rawResult);
            const std::string cleanTr = isSame ? std::string{} : cleanTranslatedCaptionOutput(rawResult, false);
            const bool okDone = isSame || !cleanTr.empty();
            releaseAndEmit(okDone, [&](bool effFinal, uint64_t effRev) {
                if (!cbs.onProposalCompleted) return;
                if (!okDone) {
                    cbs.onProposalCompleted(
                        entry.job.sessionGen,
                        makeFailedProposal(entry.job.effect, effFinal, effRev, targetLang, activeModel, doneMs),
                        "Empty MT translation");
                    return;
                }
                CaptionLlmProposalCompleted prop;
                prop.epoch = entry.job.effect.epoch;
                prop.jobId = entry.job.effect.jobId;
                prop.pieceId = segId;
                prop.basedOnSourceRev = effRev;
                prop.sentSource = entry.job.effect.sourceText();
                prop.ok = true;
                prop.isFinalJob = effFinal;
                prop.translation = cleanTr;
                prop.sameLanguage = isSame;
                prop.targetLanguage = targetLang;
                prop.model = activeModel;
                prop.nowMs = doneMs;
                cbs.onProposalCompleted(entry.job.sessionGen, prop, {});
            });
            continue;
        }

        CaptionLlmEffect effSnap = entry.job.effect;
        const uint64_t prSnap = promotedRev->load(std::memory_order_acquire);
        if (prSnap > effSnap.basedOnSourceRev) effSnap.basedOnSourceRev = prSnap;
        const bool effFinSnap = effSnap.isFinal || promotedFinal->load(std::memory_order_acquire);

        CaptionLlmProposalCompleted proposal;
        const bool parsedOk = parseCaptionToonWindowResponse(
            rawResult, effSnap, effFinSnap, /*hasFinalOverride=*/true, activeModel, doneMs, proposal);

        releaseAndEmit(parsedOk, [&](bool effFinal, uint64_t effRev) {
            if (!cbs.onProposalCompleted) return;
            if (!parsedOk) {
                logWarn("LiveCaption [TOON " + activeModel + "] piece=" + std::to_string(segId) +
                        " TOON decode failed in " + std::to_string(elapsedMs) + "ms");
                cbs.onProposalCompleted(
                    entry.job.sessionGen,
                    makeFailedProposal(entry.job.effect, effFinal, effRev, targetLang, activeModel, doneMs),
                    "Invalid TOON translation output");
                return;
            }
            proposal.isFinalJob = effFinal;
            proposal.basedOnSourceRev = effRev;
            if (proposal.targetLanguage.empty()) proposal.targetLanguage = targetLang;
            logInfo("LiveCaption [TOON " + activeModel + "] piece=" + std::to_string(segId) +
                    (proposal.mergePrev ? (" merge=" + std::to_string(proposal.prevPieceId)) : "") +
                    (!proposal.segments.empty() ? (" splits=" + std::to_string(proposal.segments.size() + 1u)) : "") +
                    (proposal.sameLanguage ? " [same-lang]" : "") +
                    (effFinal ? " (final)" : " (live)") +
                    " latency=" + std::to_string(elapsedMs) + "ms" +
                    (resp.usageSummary.empty() ? "" : (" (" + resp.usageSummary + ")")));
            cbs.onProposalCompleted(entry.job.sessionGen, proposal, {});
        });
    }
}

} // namespace hoverdict
