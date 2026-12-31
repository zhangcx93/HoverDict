#include "caption/caption_translator.h"
#include "ai/ai_chat_transport.h"
#include "caption/caption_context.h"
#include "caption/caption_fallback_pipeline.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_stage2_adapter.h"
#include "caption/caption_stream_align.h"
#include "common/cancel_signal.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <utility>

namespace hoverdict {

namespace {

thread_local const CaptionTranslationPool* g_activeCbEmitPool = nullptr;
thread_local uint64_t g_activeCbEmitRev = 0;

struct ScopedPoolCallbackEmit {
    std::unique_lock<std::mutex> lock;
    const CaptionTranslationPool* prevPool = g_activeCbEmitPool;
    uint64_t prevRev = g_activeCbEmitRev;
    ScopedPoolCallbackEmit(const CaptionTranslationPool* pool, std::mutex& mu, uint64_t rev) {
        if (g_activeCbEmitPool != pool) lock = std::unique_lock<std::mutex>(mu);
        g_activeCbEmitPool = pool;
        g_activeCbEmitRev = rev;
    }
    ~ScopedPoolCallbackEmit() { g_activeCbEmitPool = prevPool; g_activeCbEmitRev = prevRev; }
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

bool isClauseOrSentencePunctCp(uint32_t cp) {
    return cp == '.' || cp == ',' || cp == '?' || cp == '!' || cp == ';' || cp == ':' ||
           cp == 0x3002u || cp == 0xFF0Cu || cp == 0xFF1Fu || cp == 0xFF01u ||
           cp == 0x3001u || cp == 0xFF1Bu || cp == 0xFF1Au || cp == 0x2026u;
}

// Preserves presence/position of interior clause/sentence breaks (so unpunctuated -> punctuated finals still
// trigger fresh semantic splits) while ignoring trailing punct, case, and `,` <-> `。` interior upgrades.
std::string stripTrailingSentencePunctKey(const std::string& raw) {
    std::string t = trimAscii(raw);
    while (!t.empty()) {
        size_t i = 0, lastStart = 0;
        uint32_t lastCp = 0;
        while (i < t.size()) { lastStart = i; lastCp = decodeUtf8Codepoint(t, i); }
        if (lastCp <= 0x20u || lastCp == 0x3000u || isClauseOrSentencePunctCp(lastCp)) t.erase(lastStart);
        else break;
    }
    std::string out;
    out.reserve(t.size());
    bool prevSpace = false;
    for (size_t i = 0; i < t.size(); ) {
        const size_t b0 = i;
        const uint32_t cp = decodeUtf8Codepoint(t, i);
        if (cp <= 0x20u || cp == 0x3000u) {
            if (!out.empty() && !prevSpace && out.back() != ',') { out.push_back(' '); prevSpace = true; }
        } else if (isClauseOrSentencePunctCp(cp)) {
            if (!out.empty() && out.back() == ' ') out.pop_back();
            if (out.empty() || out.back() != ',') out.push_back(',');
            prevSpace = false;
        } else {
            prevSpace = false;
            if (cp >= 'A' && cp <= 'Z') out.push_back(static_cast<char>(cp + 32));
            else out.append(t, b0, i - b0);
        }
    }
    return out;
}

std::string effectiveTargetLanguage(const CaptionTranslateTarget& t) {
    return t.targetLanguage.empty() ? "Simplified Chinese" : t.targetLanguage;
}

bool isLocalTranslateTarget(const CaptionTranslateTarget& t) {
    return t.isLocalServer || ai_detail::isLocalEndpointUrl(t.endpoint);
}

} // namespace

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
        if (cand.job.sessionGen != activeSessionGen_ || cand.epoch != poolEpoch_) continue;
        const bool isLocal = forceCloudConcurrencyForTests_ ? cand.job.target.isLocalServer
                                                            : isLocalTranslateTarget(cand.job.target);
        if (isLocal && activeLocalCount_ >= 1) continue;

        // Ignore already-cancelled cloud slots so a FINAL never stalls behind a slow dying speculative socket.
        bool segBusy = false;
        for (const auto& slot : inFlight_) {
            if (slot.segId == cand.job.segId &&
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
            if ((cand.job.isFinal && !cur.job.isFinal) ||
                (cand.job.isFinal == cur.job.isFinal &&
                 (cand.job.isFinal ? (cand.job.segId < cur.job.segId) : (cand.job.segId > cur.job.segId)))) {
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
        if (cand.job.sessionGen != activeSessionGen_ || cand.epoch != poolEpoch_) continue;
        const bool isLocal = forceCloudConcurrencyForTests_ ? cand.job.target.isLocalServer
                                                            : isLocalTranslateTarget(cand.job.target);
        if (isLocal && !localAvail) continue;

        bool segBusy = false;
        for (const auto& slot : inFlight_) {
            if (slot.segId == cand.job.segId &&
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
    latestRevBySeg_.clear();
    latestFinalRevBySeg_.clear();
    latestAppliedRevBySeg_.clear();
    completedBySeg_.clear();
    streamedBySeg_.clear();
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

uint64_t CaptionTranslationPool::currentCallbackRevision() const {
    return (g_activeCbEmitPool == this) ? g_activeCbEmitRev : 0ULL;
}

void CaptionTranslationPool::cancelSegment(uint64_t sessionGen, uint64_t segId, bool markFinal, uint64_t maxRev) {
    if (segId == 0) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (exit_ || sessionGen != activeSessionGen_) return;
        if (maxRev != 0) {
            auto rit = latestRevBySeg_.find(segId);
            if (rit != latestRevBySeg_.end() && rit->second > maxRev) return;
        }
        const uint64_t rev = ++nextJobRev_;
        latestRevBySeg_[segId] = latestAppliedRevBySeg_[segId] = rev;
        if (markFinal) latestFinalRevBySeg_[segId] = rev;
        else latestFinalRevBySeg_.erase(segId);
        completedBySeg_.erase(segId);
        streamedBySeg_.erase(segId);
        pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                                      [&](const QueuedEntry& e) { return e.job.segId == segId; }), pending_.end());
        for (auto& slot : inFlight_) {
            if (slot.segId == segId && slot.cancel) signalCancel(*slot.cancel);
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

void CaptionTranslationPool::seedSegmentCache(uint64_t sessionGen, uint64_t segId,
                                              const std::string& origText, const std::string& targetLang,
                                              const std::string& model, const std::string& translation,
                                              bool fromHeldMultiLine, uint64_t maxRev) {
    if (segId == 0 || origText.empty() || translation.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (exit_ || sessionGen != activeSessionGen_) return;
    if (maxRev != 0) {
        auto rit = latestRevBySeg_.find(segId);
        if (rit != latestRevBySeg_.end() && rit->second > maxRev) return;
    }
    const std::string norm = normalizeCaptionCompareKey(origText);
    if (!norm.empty()) {
        completedBySeg_[segId] = CompletedSegCache{ origText, norm, targetLang, model, translation, 0ULL, fromHeldMultiLine };
        streamedBySeg_[segId] = StreamedSegDraft{ origText, translation, targetLang, model, maxRev };
    }
}

void CaptionTranslationPool::submit(CaptionTranslateJob job) {
    if (job.segId == 0 || trimAscii(job.originalText).empty() ||
        job.target.endpoint.empty() || job.target.model.empty()) return;

    reapRetiredThreads();
    const std::string effTargetLang = effectiveTargetLanguage(job.target);
    const std::string normKey = normalizeCaptionCompareKey(job.originalText);
    std::vector<std::pair<uint64_t, uint64_t>> evictedFinals;
    CaptionTranslateCallbacks evictedCbs;
    bool notifyWorker = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (exit_ || job.sessionGen != activeSessionGen_) return;
        sessionActive_ = true;
        if (!job.isFinal && latestFinalRevBySeg_.find(job.segId) != latestFinalRevBySeg_.end()) return;
        if (!job.isFinal && (forceCloudConcurrencyForTests_ ? job.target.isLocalServer
                                                            : isLocalTranslateTarget(job.target))) {
            size_t queuedFinals = 0;
            for (const auto& q : pending_) if (q.job.isFinal) ++queuedFinals;
            if (queuedFinals >= 2u) return;
        }

        const std::string wantModel = resolveEffectiveModelLocked(job.target.endpoint, job.target.model);
        if (job.isFinal && !normKey.empty()) {
            const auto cit = completedBySeg_.find(job.segId);
            const bool heldMulti = (cit != completedBySeg_.end() && cit->second.fromHeldMultiLine);
            const std::string trailKey = stripTrailingSentencePunctKey(job.originalText);
            const bool finalWantsStruct = isStructuredStage2Adapter(
                selectCaptionStage2Adapter(job.target, wantModel, /*isFinal=*/true, job.prevMergeSegId));
            const bool singleSentFinal = !finalWantsStruct ||
                                         (job.prevMergeSegId == 0 && splitCaptionSentences(job.originalText).size() <= 1u);
            for (auto& slot : inFlight_) {
                const bool adapterPromoteOk = slot.isStructuredSegmenter
                    ? (stripTrailingSentencePunctKey(slot.origRawText) == trailKey)
                    : (!finalWantsStruct || (singleSentFinal && stripTrailingSentencePunctKey(slot.origRawText) == trailKey));
                if (!heldMulti && slot.segId == job.segId && slot.cancel &&
                    !slot.cancel->load(std::memory_order_acquire) &&
                    adapterPromoteOk &&
                    slot.prevMergeSegId == job.prevMergeSegId &&
                    slot.origNormKey == normKey && slot.targetLang == effTargetLang && slot.model == wantModel) {
                    slot.isFinal = true;
                    if (slot.promotedFinal) slot.promotedFinal->store(true, std::memory_order_release);
                    if (slot.revision > latestRevBySeg_[job.segId]) latestRevBySeg_[job.segId] = slot.revision;
                    latestFinalRevBySeg_[job.segId] = slot.revision;
                    pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                                                  [&](const QueuedEntry& e) { return e.job.segId == job.segId; }),
                                   pending_.end());
                    return;
                }
            }
        }

        const uint64_t rev = ++nextJobRev_;
        latestRevBySeg_[job.segId] = rev;
        if (job.isFinal) latestFinalRevBySeg_[job.segId] = rev;

        if (latestRevBySeg_.size() > 256) {
            const uint64_t minKeep = (job.segId > 128) ? (job.segId - 128) : 0;
            auto prune = [minKeep](auto& mp) {
                for (auto it = mp.begin(); it != mp.end(); ) it = (it->first < minKeep) ? mp.erase(it) : std::next(it);
            };
            prune(latestRevBySeg_); prune(latestFinalRevBySeg_); prune(latestAppliedRevBySeg_);
            prune(completedBySeg_); prune(streamedBySeg_);
        }

        for (auto& slot : inFlight_) {
            if (slot.segId != job.segId || slot.revision >= rev || !slot.cancel ||
                slot.cancel->load(std::memory_order_acquire)) continue;
            if (job.isFinal) {
                signalCancel(*slot.cancel);
            } else if (slot.targetLang != effTargetLang || slot.model != wantModel) {
                // Only cancel an in-flight live call if target language or model changed; letting healthy
                // same-model live calls complete avoids wasting paid input tokens on minor ASR edits.
                signalCancel(*slot.cancel);
            }
        }

        bool coalesced = false;
        for (auto& q : pending_) {
            if (q.job.segId == job.segId) {
                if (q.job.isFinal && !job.isFinal) return;
                q.job = std::move(job); q.revision = rev; q.epoch = poolEpoch_;
                coalesced = notifyWorker = true;
                break;
            }
        }
        if (!coalesced) {
            while (pending_.size() >= 10) {
                auto specIt = std::find_if(pending_.begin(), pending_.end(),
                                           [](const QueuedEntry& e) { return !e.job.isFinal; });
                if (specIt != pending_.end()) {
                    pending_.erase(specIt);
                } else {
                    if (evictedFinals.empty()) evictedCbs = cbs_;
                    evictedFinals.emplace_back(pending_.front().job.sessionGen, pending_.front().job.segId);
                    pending_.pop_front();
                }
            }
            pending_.push_back(QueuedEntry{ std::move(job), rev, poolEpoch_ });
            notifyWorker = true;
        }
        if (notifyWorker) {
            scaleWorkersLocked();
            wakeIdleWorkersLocked(countRunnablePendingLocked());
        }
    }
    if (!evictedFinals.empty() && evictedCbs.onFinished) {
        ScopedPoolCallbackEmit emitScope(this, cbEmitMu_, 0ULL);
        for (const auto& ev : evictedFinals) evictedCbs.onFinished(ev.first, ev.second, false, {}, true, {});
    }
}

bool CaptionTranslationPool::popNextJob(WorkerNode* selfNode,
                                        bool& inOutWasBusy,
                                        QueuedEntry& outEntry,
                                        std::shared_ptr<std::atomic<bool>>& outCancel,
                                        std::shared_ptr<std::atomic<bool>>& outPromotedFinal) {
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
            outPromotedFinal = std::make_shared<std::atomic<bool>>(outEntry.job.isFinal);
            const std::string effLang = effectiveTargetLanguage(outEntry.job.target);
            const std::string slotModel = resolveEffectiveModelLocked(outEntry.job.target.endpoint, outEntry.job.target.model);
            const bool isStructSeg = isStructuredStage2Adapter(
                selectCaptionStage2Adapter(outEntry.job.target, slotModel,
                                           outEntry.job.isFinal, outEntry.job.prevMergeSegId));
            inFlight_.push_back(InFlightSlot{
                outEntry.job.segId, outEntry.revision, outEntry.job.isFinal, isStructSeg,
                outEntry.job.prevMergeSegId, trimAscii(outEntry.job.originalText),
                normalizeCaptionCompareKey(outEntry.job.originalText),
                effLang, slotModel, outCancel, outPromotedFinal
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
            return e.job.sessionGen != activeSessionGen_ || e.epoch != poolEpoch_;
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
        if (waitRes == std::cv_status::timeout) {
            timedOut = true;
        }
    }
}

void CaptionTranslationPool::workerMain(WorkerNode* selfNode) {
    bool wasBusy = false;
    while (true) {
        QueuedEntry entry;
        std::shared_ptr<std::atomic<bool>> cancel, promotedFinal;
        if (!popNextJob(selfNode, wasBusy, entry, cancel, promotedFinal)) break;

        bool isLocal = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            isLocal = forceCloudConcurrencyForTests_ ? entry.job.target.isLocalServer
                                                     : isLocalTranslateTarget(entry.job.target);
        }
        const std::string targetLang = effectiveTargetLanguage(entry.job.target);
        const std::string normKey = normalizeCaptionCompareKey(entry.job.originalText);
        AppConfig cfg;
        CaptionTranslateCallbacks cbs;
        bool hasCompletedMatch = false, needFinalSplit = false;
        std::string cachedTrans, prevOrigForDelta, prevTransForDelta, activeModel;
        CaptionStage2AdapterKind adapter = CaptionStage2AdapterKind::GenericCloudPlain;
        const std::string fallbackKey = entry.job.target.endpoint + "|" + entry.job.target.model;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cfg = cfgSnap_;
            cbs = cbs_;
            activeModel = resolveEffectiveModelLocked(entry.job.target.endpoint, entry.job.target.model);
            adapter = selectCaptionStage2Adapter(entry.job.target, activeModel,
                                                 entry.job.isFinal, entry.job.prevMergeSegId);
            auto cit = completedBySeg_.find(entry.job.segId);
            const bool compValid = (cit != completedBySeg_.end() &&
                                    cit->second.targetLang == targetLang && cit->second.model == activeModel);
            if (!normKey.empty() && compValid) {
                const bool prevMergeChanged = (entry.job.prevMergeSegId != 0 &&
                                               cit->second.prevMergeSegId != entry.job.prevMergeSegId);
                const bool multiSentFromPlain = entry.job.isFinal && cit->second.fromPlainAdapter &&
                                                isStructuredStage2Adapter(adapter) &&
                                                splitCaptionSentences(entry.job.originalText).size() >= 2u;
                needFinalSplit = (entry.job.isFinal && cit->second.fromHeldMultiLine) || multiSentFromPlain;
                const bool exactSegMatch = !isStructuredStage2Adapter(adapter) ||
                    stripTrailingSentencePunctKey(cit->second.origText) ==
                    stripTrailingSentencePunctKey(entry.job.originalText);
                if (cit->second.origNormKey == normKey && exactSegMatch && !prevMergeChanged && !needFinalSplit) {
                    hasCompletedMatch = true;
                    cachedTrans = cit->second.translation;
                }
            }
            if (!hasCompletedMatch && !entry.job.existingTranslationDraft.empty()) {
                const std::string nVis = normalizeCaptionCompareKey(entry.job.existingTranslationDraft);
                auto sit = streamedBySeg_.find(entry.job.segId);
                const bool streamValid = (sit != streamedBySeg_.end() && sit->second.targetLang == targetLang &&
                                          sit->second.model == activeModel &&
                                          !sit->second.origText.empty() && !sit->second.transText.empty());
                const bool compHasPair = compValid && !cit->second.origText.empty() && !cit->second.translation.empty();
                if (streamValid && !nVis.empty() && normalizeCaptionCompareKey(sit->second.transText) == nVis) {
                    prevOrigForDelta = sit->second.origText;
                    prevTransForDelta = entry.job.existingTranslationDraft;
                } else if (compHasPair && !nVis.empty() && normalizeCaptionCompareKey(cit->second.translation) == nVis) {
                    prevOrigForDelta = cit->second.origText;
                    prevTransForDelta = entry.job.existingTranslationDraft;
                } else if (streamValid) {
                    prevOrigForDelta = sit->second.origText;
                    prevTransForDelta = sit->second.transText;
                } else if (compHasPair) {
                    prevOrigForDelta = cit->second.origText;
                    prevTransForDelta = cit->second.translation;
                }
            }
        }

        auto checkCurrentLocked = [&](bool effFinal) -> bool {
            if (cancel->load(std::memory_order_acquire) || exit_ ||
                entry.job.sessionGen != activeSessionGen_ || entry.epoch != poolEpoch_) return false;
            auto fit = latestFinalRevBySeg_.find(entry.job.segId);
            if (fit != latestFinalRevBySeg_.end() && fit->second > entry.revision) return false;
            auto ait = latestAppliedRevBySeg_.find(entry.job.segId);
            if (ait != latestAppliedRevBySeg_.end() && ait->second >= entry.revision) return false;
            if (effFinal) {
                auto it = latestRevBySeg_.find(entry.job.segId);
                return it != latestRevBySeg_.end() && it->second == entry.revision;
            }
            return true;
        };
        auto isStillCurrent = [&]() -> bool {
            if (cancel->load(std::memory_order_acquire)) return false;
            std::lock_guard<std::mutex> lk(mu_);
            return checkCurrentLocked(entry.job.isFinal || promotedFinal->load(std::memory_order_acquire));
        };

        auto releaseAndEmit = [&](bool jobOk, bool cacheableOk, const std::string& cacheTrans, auto&& emitFn) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                for (auto it = inFlight_.begin(); it != inFlight_.end(); ++it) {
                    if (it->cancel == cancel) { inFlight_.erase(it); break; }
                }
                if (isLocal && activeLocalCount_ > 0) --activeLocalCount_;
                const size_t runnable = countRunnablePendingLocked();
                if (runnable > 0) wakeIdleWorkersLocked(runnable);
            }

            ScopedPoolCallbackEmit emitScope(this, cbEmitMu_, entry.revision);
            bool stillCurrent = false, effFinal = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                effFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
                stillCurrent = checkCurrentLocked(effFinal);
                if (stillCurrent && !jobOk && !effFinal) {
                    auto lit = latestRevBySeg_.find(entry.job.segId);
                    if (lit != latestRevBySeg_.end() && lit->second > entry.revision) stillCurrent = false;
                }
                if (stillCurrent && jobOk) {
                    auto& applied = latestAppliedRevBySeg_[entry.job.segId];
                    if (entry.revision > applied) applied = entry.revision;
                    if (cacheableOk && !normKey.empty()) {
                        completedBySeg_[entry.job.segId] = CompletedSegCache{
                            entry.job.originalText, normKey, targetLang, activeModel, cacheTrans,
                            entry.job.prevMergeSegId, false, !isStructuredStage2Adapter(adapter)
                        };
                        if (!cacheTrans.empty()) {
                            streamedBySeg_[entry.job.segId] = StreamedSegDraft{
                                entry.job.originalText, cacheTrans, targetLang, activeModel, entry.revision
                            };
                        } else {
                            streamedBySeg_.erase(entry.job.segId);
                        }
                    }
                }
            }
            if (stillCurrent) emitFn(effFinal);
        };

        if (hasCompletedMatch) {
            releaseAndEmit(true, false, {}, [&](bool effFinal) {
                logInfo("LiveCaption [Translate dedup] seg=" + std::to_string(entry.job.segId) +
                        (effFinal ? " (final)" : " (live)") + " reused cached translation (0 tokens)");
                if (cbs.onFinished) cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, cachedTrans, effFinal, {});
            });
            continue;
        }

        std::shared_ptr<void> localGuard;
        if (entry.job.target.isBuiltinLocal && cbs.prepareLocalLlm) {
            std::string wakeErr;
            if (!cbs.prepareLocalLlm(cfg, cancel.get(), localGuard, wakeErr)) {
                releaseAndEmit(false, false, {}, [&](bool effFinal) {
                    if (cbs.onFinished) cbs.onFinished(entry.job.sessionGen, entry.job.segId, false, {}, effFinal, wakeErr);
                });
                continue;
            }
        }

        if (entry.job.prevMergeSegId == 0 && captionTextAlreadyPureTargetLang(entry.job.originalText, targetLang)) {
            releaseAndEmit(true, false, {}, [&](bool effFinal) {
                if (cbs.onFinished) cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, {}, effFinal, {});
            });
            continue;
        }
        const std::string& destLang = targetLang;
        // Keep `allowSameSentinel` constant (`true`) on local plain-text endpoints to preserve llama-server KV cache.
        const bool allowSameSentinel = !isStructuredStage2Adapter(adapter) &&
                                       (isLocal || captionTextCanPlausiblyBeTargetLang(entry.job.originalText, destLang));

        CaptionStage2RequestInput reqIn;
        reqIn.originalText = entry.job.originalText;
        reqIn.priorContextSentence = entry.job.priorContextSentence;
        reqIn.priorDialoguePairs = entry.job.priorDialoguePairs;
        reqIn.sceneContextBlock = entry.job.sceneContextBlock;
        reqIn.prevMergeSegId = entry.job.prevMergeSegId;
        reqIn.prevMergeOriginal = entry.job.prevMergeOriginal;
        reqIn.prevOrigForDelta = prevOrigForDelta;
        reqIn.prevTransForDelta = prevTransForDelta;
        reqIn.existingTranslationDraft = entry.job.existingTranslationDraft;
        reqIn.destLang = destLang;
        reqIn.activeModel = activeModel;
        reqIn.needFinalSplit = needFinalSplit;

        ai_detail::ChatCallRequest req;
        req.endpoint = entry.job.target.endpoint;
        req.model = activeModel;
        req.apiKey = entry.job.target.apiKey;
        req.timeoutMs = isLocal ? 9000 : (entry.job.isFinal ? 7500 : 6500);
        req.cancelFlag = cancel.get();
        req.allowLocalTransientRetry = isLocal;
        req.allowHedge = !isLocal && (entry.job.isFinal || promotedFinal->load(std::memory_order_acquire));

        bool sentDraftInReq = false;
        auto configureRequestBody = [&](bool includeDraft, bool permitSame) {
            reqIn.activeModel = activeModel;
            adapter = selectCaptionStage2Adapter(entry.job.target, activeModel,
                                                 entry.job.isFinal, entry.job.prevMergeSegId);
            req.maxTokens = isStructuredStage2Adapter(adapter) ? 512 : 320;
            buildCaptionStage2AdapterRequest(adapter, reqIn, includeDraft, permitSame, req, sentDraftInReq);
        };
        configureRequestBody(/*includeDraft=*/true, /*permitSame=*/allowSameSentinel);

        const uint64_t t0 = platform::monotonicMs();
        std::string acc;
        uint64_t lastEmitMs = 0;

        auto emitPartialChecked = [&](const std::string& partialText) {
            if (!cbs.onPartial || partialText.empty()) return;
            ScopedPoolCallbackEmit emitScope(this, cbEmitMu_, entry.revision);
            bool okCur = false, effFinal = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                effFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
                okCur = checkCurrentLocked(effFinal);
                if (okCur) {
                    auto& sd = streamedBySeg_[entry.job.segId];
                    if (entry.revision >= sd.revision) {
                        bool accepted = (sd.targetLang != targetLang || sd.model != activeModel || sd.transText.empty());
                        if (!accepted) {
                            const std::string nOld = normalizeCaptionCompareKey(sd.transText);
                            const std::string nNew = normalizeCaptionCompareKey(partialText);
                            accepted = nOld.empty() ? !nNew.empty()
                                : (nNew == nOld || (nNew.size() > nOld.size() && nNew.compare(0, nOld.size(), nOld) == 0));
                        }
                        if (accepted) {
                            sd = StreamedSegDraft{ entry.job.originalText, partialText, targetLang, activeModel, entry.revision };
                        }
                    }
                }
            }
            if (okCur) cbs.onPartial(entry.job.sessionGen, entry.job.segId, partialText, effFinal);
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
                if (tryExtractCaptionStage2StreamingPartial(adapter, acc, reqIn, sentDraftInReq, partialOut)) {
                    lastEmitMs = now;
                    emitPartialChecked(partialOut);
                }
            });
        };

        ai_detail::ChatCallResponse resp = runAttempt();
        const bool modelUnavailable = !resp.ok && isModelUnavailableError(resp.error);
        const bool finalCloudFallback = !resp.ok && !isLocal &&
                                        (entry.job.isFinal || promotedFinal->load(std::memory_order_acquire));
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
            configureRequestBody(/*includeDraft=*/true, /*permitSame=*/allowSameSentinel);
            resp = runAttempt();
            if (!modelUnavailable) activeModel = prevActive;
        }

        std::string rawResult = ai_detail::stripThinkBlocks(acc.empty() ? resp.assistantText : acc);
        CaptionStage2Decision dec;
        if (resp.ok) {
            bool canRetryDraftSame = !isStructuredStage2Adapter(adapter);
            bool canRetryForeignEcho = true;
            while (true) {
                const bool reqIsFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
                const bool isStruct = isStructuredStage2Adapter(adapter);
                CaptionStage2WireParsed wireParsed;
                parseCaptionStage2WireOutput(adapter, rawResult, reqIn, reqIsFinal, wireParsed);
                dec = resolveCaptionStage2Decision(
                    wireParsed, reqIn, sentDraftInReq, allowSameSentinel, reqIsFinal,
                    canRetryDraftSame && !cancel->load(std::memory_order_acquire),
                    canRetryForeignEcho && !cancel->load(std::memory_order_acquire),
                    /*allowVerbatimEchoRetry=*/!isStruct);

                if (dec.action == CaptionStage2Decision::Action::RetryWithoutDraft) {
                    canRetryDraftSame = false;
                    logWarn("LiveCaption [Translate] rejected spurious [SAME] on seg=" +
                            std::to_string(entry.job.segId) + " — retrying cleanly without <draft>");
                    configureRequestBody(/*includeDraft=*/false, /*permitSame=*/false);
                    resp = runAttempt();
                    rawResult = ai_detail::stripThinkBlocks(acc.empty() ? resp.assistantText : acc);
                    if (!resp.ok) { dec = CaptionStage2Decision{}; break; }
                    continue;
                }
                if (dec.action == CaptionStage2Decision::Action::RetryStrictTargetLanguage) {
                    canRetryForeignEcho = false;
                    canRetryDraftSame = false;
                    logWarn("LiveCaption [Translate] rejected untranslated source echo on seg=" +
                            std::to_string(entry.job.segId) + " — retrying strictly in " + destLang);
                    configureRequestBody(/*includeDraft=*/false, /*permitSame=*/false);
                    req.systemPrompt += "\nCRITICAL: Do NOT echo or copy the foreign source words! Output ONLY a " +
                                        destLang + " translation.";
                    const std::string prevModel = req.model;
                    if (!entry.job.target.fallbackModel.empty() && entry.job.target.fallbackModel != req.model) {
                        req.model = entry.job.target.fallbackModel;
                    }
                    resp = runAttempt();
                    req.model = prevModel;
                    rawResult = ai_detail::stripThinkBlocks(acc.empty() ? resp.assistantText : acc);
                    if (!resp.ok) {
                        if (dec.suppressedEcho) { resp.ok = true; resp.error.clear(); }
                        dec = CaptionStage2Decision{};
                        break;
                    }
                    continue;
                }
                break;
            }
            if (dec.suppressedEcho) {
                resp.ok = true;
                resp.error.clear();
            }
        }

        if (dec.action == CaptionStage2Decision::Action::EmitCommittedSplit && !dec.committedSplit.empty()) {
            const uint64_t elapsedMs = platform::monotonicMs() - t0;
            releaseAndEmit(true, false, {}, [&](bool effFinal) {
                logInfo("LiveCaption [Translate " + activeModel + "] seg=" + std::to_string(entry.job.segId) +
                        (dec.didMergePrev ? (" merge_prev=" + std::to_string(entry.job.prevMergeSegId)) : "") +
                        " committed=" + std::to_string(dec.committedSplit.size()) +
                        (effFinal ? " (final)" : " (live)") + " latency=" + std::to_string(elapsedMs) + "ms" +
                        (resp.usageSummary.empty() ? "" : (" (" + resp.usageSummary + ")")));
                if (cbs.onCommittedSplit) {
                    const std::string cursorSource = dec.didMergePrev
                        ? joinCaptionPrevAndCurSource(entry.job.prevMergeOriginal, entry.job.originalText)
                        : entry.job.originalText;
                    const std::string sentTailOrig = sliceUncommittedTurnTail(
                        cursorSource, advanceCommittedTurnCursor(cursorSource, 0, dec.committedSplit),
                        buildCommittedTurnAnchor(dec.committedSplit));
                    cbs.onCommittedSplit(entry.job.sessionGen, entry.job.segId,
                                         dec.didMergePrev ? entry.job.prevMergeSegId : 0ULL,
                                         dec.didMergePrev ? entry.job.prevMergeOriginal : std::string{},
                                         dec.didMergePrev, dec.committedSplit, entry.job.originalText, sentTailOrig,
                                         dec.finalTrans, dec.liveTailSameLang, effFinal, targetLang, activeModel);
                } else if (cbs.onFinished) {
                    std::string joined;
                    for (const auto& c : dec.committedSplit) {
                        if (!c.trans.empty()) {
                            if (!joined.empty() && !isUnspacedCjkUtf8(c.trans)) joined.push_back(' ');
                            joined += c.trans;
                        }
                    }
                    cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, joined, effFinal, {});
                }
            });
            continue;
        }

        if (dec.action == CaptionStage2Decision::Action::HoldNoop) {
            const uint64_t elapsedMs = platform::monotonicMs() - t0;
            releaseAndEmit(true, false, {}, [&](bool effFinal) {
                logInfo("LiveCaption [Translate " + activeModel + "] seg=" + std::to_string(entry.job.segId) +
                        (effFinal ? " (final-hold)" : " (live-hold)") + " latency=" + std::to_string(elapsedMs) + "ms" +
                        (resp.usageSummary.empty() ? "" : (" (" + resp.usageSummary + ")")));
                if (effFinal && cbs.onFinished && !prevTransForDelta.empty())
                    cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, prevTransForDelta, true, {});
                else if (!effFinal && cbs.onFinished)
                    cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, {}, false, "hold_noop");
            });
            continue;
        }

        const bool okDone = resp.ok && (dec.isSameLang || dec.suppressedEcho || !dec.finalTrans.empty());
        const uint64_t elapsedMs = platform::monotonicMs() - t0;
        releaseAndEmit(okDone, okDone && !dec.suppressedEcho, dec.finalTrans, [&](bool effFinal) {
            if (okDone) {
                logInfo("LiveCaption [Translate " + activeModel + "] seg=" + std::to_string(entry.job.segId) +
                        (effFinal ? " (final)" : " (live)") +
                        (dec.isSameLang ? " [same-lang]" : (dec.suppressedEcho ? " [echo-suppressed]" : "")) +
                        " latency=" + std::to_string(elapsedMs) + "ms" +
                        (resp.usageSummary.empty() ? "" : (" (" + resp.usageSummary + ")")));
                if (cbs.onFinished) {
                    cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, dec.finalTrans, effFinal,
                                   dec.suppressedEcho ? std::string("suppressed_echo") : std::string{});
                }
            } else {
                if (!resp.error.empty() && resp.error != "Cancelled") {
                    logWarn("LiveCaption [Translate " + activeModel + "] seg=" + std::to_string(entry.job.segId) +
                            " failed in " + std::to_string(elapsedMs) + "ms: " + resp.error);
                }
                if (cbs.onFinished) cbs.onFinished(entry.job.sessionGen, entry.job.segId, false, {}, effFinal, resp.error);
            }
        });
    }
}

} // namespace hoverdict
