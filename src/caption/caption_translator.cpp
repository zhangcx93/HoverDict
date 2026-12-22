#include "caption/caption_translator.h"
#include "ai/ai_chat_transport.h"
#include "caption/caption_context.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <utility>

namespace hoverdict {

namespace {

thread_local const CaptionTranslationPool* g_activeCbEmitPool = nullptr;
thread_local uint64_t g_activeCbEmitRev = 0;

struct ScopedPoolCallbackEmit {
    std::unique_lock<std::mutex> lock;
    const CaptionTranslationPool* prevPool = nullptr;
    uint64_t prevRev = 0;
    ScopedPoolCallbackEmit(const CaptionTranslationPool* pool, std::mutex& mu, uint64_t rev)
        : prevPool(g_activeCbEmitPool), prevRev(g_activeCbEmitRev) {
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

bool mightStillBeSameSentinelPrefix(const std::string& raw) {
    const std::string t = trimAscii(raw);
    if (t.empty()) return true;
    if (t[0] != '[') return false;
    const std::string lo = toLowerAscii(t);
    static constexpr const char* kFull = "[same]";
    return lo.size() <= 6 && std::string(kFull).compare(0, lo.size(), lo) == 0;
}

// UTF-8 codepoint-safe continuation check (never slices multi-byte CJK/Hangul/Cyrillic codepoints).
bool isMinorEditContinuation(const std::string& prevNorm, const std::string& nextNorm) {
    if (prevNorm.empty() || nextNorm.size() <= prevNorm.size()) return false;
    if (nextNorm.compare(0, prevNorm.size(), prevNorm) == 0) return true;
    std::vector<size_t> pos;
    pos.reserve(prevNorm.size());
    for (size_t i = 0; i < prevNorm.size(); ) { pos.push_back(i); decodeUtf8Codepoint(prevNorm, i); }
    if (pos.size() < 6u) return false;
    pos.push_back(prevNorm.size());
    size_t total = 0, matched = 0;
    const size_t stride = 3u;
    for (size_t i = 0; i + stride < pos.size(); i += stride) {
        ++total;
        const size_t b0 = pos[i], b1 = pos[i + stride];
        if (nextNorm.find(prevNorm.data() + b0, 0, b1 - b0) != std::string::npos) ++matched;
    }
    return total > 0 && (matched * 100u >= total * 70u);
}

bool looksLikeUnparsedJsonOrProtocolLeak(const std::string& s) {
    const std::string t = trimAscii(s);
    if (t.empty()) return false;
    if (t.compare(0, 3, "```") == 0) return true;
    if (t.find('{') != std::string::npos &&
        (t.find("\"c\"") != std::string::npos || t.find("\"completed\"") != std::string::npos ||
         t.find("\"lines\"") != std::string::npos || t.find("\"live_op\"") != std::string::npos ||
         t.find("\"live_t\"") != std::string::npos || t.find("\"merge_prev\"") != std::string::npos ||
         t.find("\"op\"") != std::string::npos || t.find("\"same_lang\"") != std::string::npos)) {
        return true;
    }
    const std::string lo = toLowerAscii(t);
    if (lo == "p" || lo == "p:" || lo == "k" || lo == "k:" || lo == "s" || lo == "s:" ||
        lo == "o" || lo == "o:" || lo == "a" || lo == "a:" || lo == "r" || lo == "r:") {
        return true;
    }
    if (t.size() >= 2 && (t[1] == ':' || (t.size() >= 4 && t.compare(1, 3, "\xEF\xBC\x9A") == 0))) {
        const char ch = static_cast<char>(std::toupper(static_cast<unsigned char>(t[0])));
        if (ch == 'O' || ch == 'P' || ch == 'K' || ch == 'S' || ch == 'A' || ch == 'R') return true;
    }
    if ((t.size() >= 2 && (t[0] == 'P' || t[0] == 'p') && (t[1] == '\n' || t[1] == '\r'))) return true;
    return false;
}

} // namespace

CaptionTranslationPool::CaptionTranslationPool() = default;

void CaptionTranslationPool::ensureWorkersStartedLocked() {
    if (exit_ || !workers_.empty()) return;
    workers_.reserve(kPoolThreads);
    for (size_t i = 0; i < kPoolThreads; ++i) {
        workers_.emplace_back([this]() { workerMain(); });
    }
}

CaptionTranslationPool::~CaptionTranslationPool() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        exit_ = true;
        pending_.clear();
        for (auto& slot : inFlight_) {
            if (slot.cancel) slot.cancel->store(true, std::memory_order_release);
        }
    }
    cv_.notify_all();
    for (auto& t : workers_) {
        if (t.joinable()) t.join();
    }
}

std::string CaptionTranslationPool::resolveEffectiveModelLocked(const std::string& endpoint,
                                                                const std::string& requestedModel) const {
    auto it = activeModelFallback_.find(endpoint + "|" + requestedModel);
    return (it != activeModelFallback_.end() && !it->second.empty()) ? it->second : requestedModel;
}

void CaptionTranslationPool::configure(const AppConfig& cfg, CaptionTranslateCallbacks cbs) {
    bool wake = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const bool aiChanged = (cfgSnap_.ai != cfg.ai);
        const bool langChanged = (cfgSnap_.targetLanguage != cfg.targetLanguage);
        if (aiChanged) activeModelFallback_.clear();
        if (aiChanged || langChanged) {
            ++poolEpoch_;
            pending_.clear();
            latestRevBySeg_.clear();
            latestFinalRevBySeg_.clear();
            latestAppliedRevBySeg_.clear();
            consecutiveSpecCancelsBySeg_.clear();
            completedBySeg_.clear();
            for (auto& slot : inFlight_) {
                if (slot.cancel) slot.cancel->store(true, std::memory_order_release);
            }
            wake = true;
        }
        cfgSnap_ = cfg;
        cbs_ = std::move(cbs);
    }
    if (wake) cv_.notify_all();
}

void CaptionTranslationPool::resetSession(uint64_t newSessionGen) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        activeSessionGen_ = newSessionGen;
        ++poolEpoch_;
        pending_.clear();
        latestRevBySeg_.clear();
        latestFinalRevBySeg_.clear();
        latestAppliedRevBySeg_.clear();
        consecutiveSpecCancelsBySeg_.clear();
        completedBySeg_.clear();
        for (auto& slot : inFlight_) {
            if (slot.cancel) slot.cancel->store(true, std::memory_order_release);
        }
    }
    cv_.notify_all();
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
        latestRevBySeg_[segId] = rev;
        latestAppliedRevBySeg_[segId] = rev;
        if (markFinal) latestFinalRevBySeg_[segId] = rev;
        else latestFinalRevBySeg_.erase(segId);
        completedBySeg_.erase(segId);
        consecutiveSpecCancelsBySeg_.erase(segId);
        pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [&](const QueuedEntry& e) {
            return e.job.segId == segId;
        }), pending_.end());
        for (auto& slot : inFlight_) {
            if (slot.segId == segId && slot.cancel) {
                slot.cancel->store(true, std::memory_order_release);
            }
        }
    }
    cv_.notify_all();
}

bool CaptionTranslationPool::hasActiveWork() const {
    std::lock_guard<std::mutex> lk(mu_);
    return !pending_.empty() || !inFlight_.empty();
}

void CaptionTranslationPool::seedSegmentCache(uint64_t sessionGen, uint64_t segId,
                                              const std::string& origText,
                                              const std::string& targetLang,
                                              const std::string& model,
                                              const std::string& translation,
                                              bool fromHeldMultiLine,
                                              uint64_t maxRev) {
    if (segId == 0 || origText.empty() || translation.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (exit_ || sessionGen != activeSessionGen_) return;
    if (maxRev != 0) {
        auto rit = latestRevBySeg_.find(segId);
        if (rit != latestRevBySeg_.end() && rit->second > maxRev) return;
    }
    const std::string norm = normalizeCaptionCompareKey(origText);
    if (!norm.empty()) {
        completedBySeg_[segId] = CompletedSegCache{
            origText, norm, targetLang, model, translation, 0ULL, fromHeldMultiLine
        };
    }
}

void CaptionTranslationPool::submit(CaptionTranslateJob job) {
    if (job.segId == 0 || trimAscii(job.originalText).empty()) return;
    if (job.target.endpoint.empty() || job.target.model.empty()) return;

    const std::string effTargetLang = job.target.targetLanguage.empty()
        ? "Simplified Chinese" : job.target.targetLanguage;
    const std::string normKey = normalizeCaptionCompareKey(job.originalText);

    std::vector<std::pair<uint64_t, uint64_t>> evictedFinals;
    CaptionTranslateCallbacks evictedCbs;
    bool notifyWorker = false;

    {
        std::lock_guard<std::mutex> lk(mu_);
        if (exit_ || job.sessionGen != activeSessionGen_) return;

        if (!job.isFinal && latestFinalRevBySeg_.find(job.segId) != latestFinalRevBySeg_.end()) {
            return;
        }

        if (!job.isFinal && (job.target.isLocalServer || ai_detail::isLocalEndpointUrl(job.target.endpoint))) {
            size_t queuedFinals = 0;
            for (const auto& q : pending_) if (q.job.isFinal) ++queuedFinals;
            if (queuedFinals >= 2u) return;
        }

        const std::string wantModel = resolveEffectiveModelLocked(job.target.endpoint, job.target.model);

        // Zero-waste in-flight promotion: only promote when the in-flight request has identical
        // semantics (`!isGeminiDelta` because Gemini delta wire bodies differ between live vs final,
        // AND matching `prevMergeSegId` so `<prev>` merge eligibility is never silently dropped!).
        if (job.isFinal && !normKey.empty()) {
            for (auto& slot : inFlight_) {
                if (slot.segId == job.segId && slot.cancel && !slot.cancel->load(std::memory_order_acquire) &&
                    !slot.isGeminiDelta &&
                    slot.prevMergeSegId == job.prevMergeSegId &&
                    slot.origNormKey == normKey && slot.targetLang == effTargetLang && slot.model == wantModel) {
                    slot.isFinal = true;
                    if (slot.promotedFinal) slot.promotedFinal->store(true, std::memory_order_release);
                    if (slot.revision > latestRevBySeg_[job.segId]) latestRevBySeg_[job.segId] = slot.revision;
                    latestFinalRevBySeg_[job.segId] = slot.revision;
                    pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [&](const QueuedEntry& e) {
                        return e.job.segId == job.segId;
                    }), pending_.end());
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
                for (auto it = mp.begin(); it != mp.end(); ) {
                    if (it->first < minKeep) it = mp.erase(it);
                    else ++it;
                }
            };
            prune(latestRevBySeg_);
            prune(latestFinalRevBySeg_);
            prune(latestAppliedRevBySeg_);
            prune(completedBySeg_);
            prune(consecutiveSpecCancelsBySeg_);
        }

        for (auto& slot : inFlight_) {
            if (slot.segId != job.segId || slot.revision >= rev || !slot.cancel ||
                slot.cancel->load(std::memory_order_acquire)) continue;
            if (job.isFinal) {
                slot.cancel->store(true, std::memory_order_release);
            } else {
                const bool sameTargetAndModel = (slot.targetLang == effTargetLang && slot.model == wantModel);
                const bool keepRunning =
                    sameTargetAndModel &&
                    !slot.origNormKey.empty() && normKey.size() >= slot.origNormKey.size() &&
                    (normKey.compare(0, slot.origNormKey.size(), slot.origNormKey) == 0 ||
                     isMinorEditContinuation(slot.origNormKey, normKey));
                auto& cancelStreak = consecutiveSpecCancelsBySeg_[job.segId];
                if (!keepRunning && (!sameTargetAndModel || cancelStreak == 0u)) {
                    slot.cancel->store(true, std::memory_order_release);
                    if (sameTargetAndModel) ++cancelStreak;
                }
            }
        }

        bool coalesced = false;
        for (auto& q : pending_) {
            if (q.job.segId == job.segId) {
                if (q.job.isFinal && !job.isFinal) return;
                q.job = std::move(job);
                q.revision = rev;
                q.epoch = poolEpoch_;
                coalesced = true;
                notifyWorker = true;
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
        if (notifyWorker) ensureWorkersStartedLocked();
    }

    if (notifyWorker) cv_.notify_one();
    if (!evictedFinals.empty() && evictedCbs.onFinished) {
        ScopedPoolCallbackEmit emitScope(this, cbEmitMu_, 0ULL);
        for (const auto& ev : evictedFinals) {
            evictedCbs.onFinished(ev.first, ev.second, false, {}, true, {});
        }
    }
}

bool CaptionTranslationPool::popNextJob(QueuedEntry& outEntry,
                                        std::shared_ptr<std::atomic<bool>>& outCancel,
                                        std::shared_ptr<std::atomic<bool>>& outPromotedFinal) {
    std::unique_lock<std::mutex> lk(mu_);
    while (true) {
        if (exit_) return false;

        int bestIdx = -1;
        for (size_t i = 0; i < pending_.size(); ++i) {
            const auto& cand = pending_[i];
            if (cand.job.sessionGen != activeSessionGen_ || cand.epoch != poolEpoch_) continue;
            const bool isLocal = cand.job.target.isLocalServer || ai_detail::isLocalEndpointUrl(cand.job.target.endpoint);
            if (isLocal && activeLocalCount_ >= 1) continue;

            // Ignore ALREADY-CANCELLED slots on cloud so a high-priority FINAL never stalls behind a slow dying speculative socket!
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
                if (cand.job.isFinal && !cur.job.isFinal) {
                    bestIdx = static_cast<int>(i);
                } else if (cand.job.isFinal == cur.job.isFinal) {
                    if (cand.job.isFinal ? (cand.job.segId < cur.job.segId)
                                         : (cand.job.segId > cur.job.segId)) {
                        bestIdx = static_cast<int>(i);
                    }
                }
            }
        }

        if (bestIdx >= 0) {
            outEntry = std::move(pending_[static_cast<size_t>(bestIdx)]);
            pending_.erase(pending_.begin() + bestIdx);
            outCancel = std::make_shared<std::atomic<bool>>(false);
            outPromotedFinal = std::make_shared<std::atomic<bool>>(outEntry.job.isFinal);
            const std::string effLang = outEntry.job.target.targetLanguage.empty()
                ? "Simplified Chinese" : outEntry.job.target.targetLanguage;
            const std::string slotModel = resolveEffectiveModelLocked(outEntry.job.target.endpoint, outEntry.job.target.model);
            const bool isGemDelta = (ai_detail::detectCloudConnector(outEntry.job.target.endpoint) ==
                                     ai_detail::CloudConnectorKind::GeminiNative) &&
                                    !outEntry.job.target.isDedicatedMt;
            inFlight_.push_back(InFlightSlot{
                outEntry.job.segId, outEntry.revision, outEntry.job.isFinal, isGemDelta,
                outEntry.job.prevMergeSegId, normalizeCaptionCompareKey(outEntry.job.originalText),
                effLang, slotModel, outCancel, outPromotedFinal
            });
            if (outEntry.job.target.isLocalServer || ai_detail::isLocalEndpointUrl(outEntry.job.target.endpoint)) ++activeLocalCount_;
            return true;
        }

        pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [&](const QueuedEntry& e) {
            return e.job.sessionGen != activeSessionGen_ || e.epoch != poolEpoch_;
        }), pending_.end());

        cv_.wait(lk);
    }
}

void CaptionTranslationPool::workerMain() {
    while (true) {
        QueuedEntry entry;
        std::shared_ptr<std::atomic<bool>> cancel;
        std::shared_ptr<std::atomic<bool>> promotedFinal;
        if (!popNextJob(entry, cancel, promotedFinal)) break;

        const bool isLocal = entry.job.target.isLocalServer || ai_detail::isLocalEndpointUrl(entry.job.target.endpoint);
        const std::string targetLang = entry.job.target.targetLanguage.empty()
            ? "Simplified Chinese" : entry.job.target.targetLanguage;
        const std::string normKey = normalizeCaptionCompareKey(entry.job.originalText);

        const auto connectorKind = ai_detail::detectCloudConnector(entry.job.target.endpoint);
        const bool isGeminiDelta =
            (connectorKind == ai_detail::CloudConnectorKind::GeminiNative) &&
            !entry.job.target.isDedicatedMt;
        const bool isLocalLines =
            entry.job.target.useLocalLinesSchema && !entry.job.target.isDedicatedMt;
        AppConfig cfg;
        CaptionTranslateCallbacks cbs;
        bool hasCompletedMatch = false;
        bool needFinalSplit = false;
        std::string cachedTrans;
        std::string prevOrigForDelta;
        std::string prevTransForDelta;
        const std::string fallbackKey = entry.job.target.endpoint + "|" + entry.job.target.model;
        std::string activeModel;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cfg = cfgSnap_;
            cbs = cbs_;
            activeModel = resolveEffectiveModelLocked(entry.job.target.endpoint, entry.job.target.model);
            auto cit = completedBySeg_.find(entry.job.segId);
            if (!normKey.empty() && cit != completedBySeg_.end() &&
                cit->second.targetLang == targetLang && cit->second.model == activeModel) {
                const bool prevMergeChanged = (entry.job.prevMergeSegId != 0 &&
                                               cit->second.prevMergeSegId != entry.job.prevMergeSegId);
                needFinalSplit = entry.job.isFinal && cit->second.fromHeldMultiLine;
                if (cit->second.origNormKey == normKey && !prevMergeChanged && !needFinalSplit) {
                    hasCompletedMatch = true;
                    cachedTrans = cit->second.translation;
                } else if (!entry.job.existingTranslationDraft.empty() &&
                           !cit->second.origText.empty() && !cit->second.translation.empty()) {
                    prevOrigForDelta = cit->second.origText;
                    prevTransForDelta = cit->second.translation;
                }
            }
            if (!hasCompletedMatch && !entry.job.existingTranslationDraft.empty()) {
                // If `completedBySeg_` lacked an entry (e.g. cancelled speculative SSE draft already visible on screen)
                // or lagged behind a longer visible SSE partial, fall back to the visible draft!
                const std::string nVis = normalizeCaptionCompareKey(entry.job.existingTranslationDraft);
                const std::string nCac = normalizeCaptionCompareKey(prevTransForDelta);
                if (prevTransForDelta.empty() ||
                    (nVis.size() > nCac.size() && !nCac.empty() && nVis.compare(0, nCac.size(), nCac) == 0)) {
                    prevTransForDelta = entry.job.existingTranslationDraft;
                }
            }
        }

        auto checkCurrentLocked = [&](bool effFinal) -> bool {
            if (cancel->load(std::memory_order_acquire)) return false;
            if (exit_ || entry.job.sessionGen != activeSessionGen_ || entry.epoch != poolEpoch_) return false;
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

        // Releases the `inFlight_` slot and invokes `emitFn(effFinal)` strictly serialized under `cbEmitMu_`
        // after re-verifying monotonic currency so OS preemption can NEVER apply stale callbacks out of order!
        auto releaseAndEmit = [&](bool cacheableOk, const std::string& cacheTrans, auto&& emitFn) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                for (auto it = inFlight_.begin(); it != inFlight_.end(); ++it) {
                    if (it->cancel == cancel) { inFlight_.erase(it); break; }
                }
                if (isLocal && activeLocalCount_ > 0) --activeLocalCount_;
            }
            cv_.notify_all();

            ScopedPoolCallbackEmit emitScope(this, cbEmitMu_, entry.revision);
            bool stillCurrent = false;
            bool effFinal = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                effFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
                stillCurrent = checkCurrentLocked(effFinal);
                if (stillCurrent) {
                    auto& applied = latestAppliedRevBySeg_[entry.job.segId];
                    if (entry.revision > applied) applied = entry.revision;
                    consecutiveSpecCancelsBySeg_.erase(entry.job.segId);
                    if (cacheableOk && !normKey.empty()) {
                        completedBySeg_[entry.job.segId] = CompletedSegCache{
                            entry.job.originalText, normKey, targetLang, activeModel, cacheTrans,
                            entry.job.prevMergeSegId, false
                        };
                    }
                }
            }
            if (stillCurrent) emitFn(effFinal);
        };

        if (hasCompletedMatch) {
            releaseAndEmit(false, {}, [&](bool effFinal) {
                logInfo("LiveCaption [Translate dedup] seg=" + std::to_string(entry.job.segId) +
                        (effFinal ? " (final)" : " (live)") + " reused cached translation (0 tokens)");
                if (cbs.onFinished) {
                    cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, cachedTrans, effFinal, {});
                }
            });
            continue;
        }

        std::shared_ptr<void> localGuard;
        if (entry.job.target.isBuiltinLocal && cbs.prepareLocalLlm) {
            std::string wakeErr;
            if (!cbs.prepareLocalLlm(cfg, cancel.get(), localGuard, wakeErr)) {
                releaseAndEmit(false, {}, [&](bool effFinal) {
                    if (cbs.onFinished) {
                        cbs.onFinished(entry.job.sessionGen, entry.job.segId, false, {}, effFinal, wakeErr);
                    }
                });
                continue;
            }
        }

        if (entry.job.prevMergeSegId == 0 && captionTextAlreadyPureTargetLang(entry.job.originalText, targetLang)) {
            releaseAndEmit(false, {}, [&](bool effFinal) {
                if (cbs.onFinished) cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, {}, effFinal, {});
            });
            continue;
        }
        const std::string destLang = targetLang;
        // On local plain-text endpoints, keep `allowSameSentinel` constant (`true`) so system prompt stays
        // 100% immutable across utterances (preserving llama-server KV prompt cache!).
        const bool allowSameSentinel = !isGeminiDelta && !isLocalLines &&
                                       (isLocal || captionTextCanPlausiblyBeTargetLang(entry.job.originalText, destLang));

        ai_detail::ChatCallRequest req;
        req.endpoint = entry.job.target.endpoint;
        req.model = activeModel;
        req.apiKey = entry.job.target.apiKey;
        req.maxTokens = (isGeminiDelta || isLocalLines) ? 512 : 320;
        req.timeoutMs = isLocal ? 9000 : (entry.job.isFinal ? 7500 : 5500);
        req.cancelFlag = cancel.get();
        req.allowLocalTransientRetry = isLocal;
        // Reserve TTFB hedging strictly for FINAL turns (speculative drafts are already superseded every ~1s!).
        req.allowHedge = !isLocal && entry.job.isFinal;

        bool sentDraftInReq = false;
        auto configureRequestBody = [&](bool includeDraft, bool permitSame) {
            req.systemPrompt.clear();
            req.userText.clear();
            req.historyTurns.clear();
            req.model = activeModel;
            const bool isHelium = isGeminiDelta && ai_detail::isGeminiHeliumModel(activeModel);
            // Helium uses our flat line-tagged protocol (no JSON schema overhead); non-Helium Gemini uses strict CaptionLiveDelta schema.
            req.schema = isGeminiDelta
                ? (isHelium ? ai_detail::AiJsonSchemaKind::None : ai_detail::AiJsonSchemaKind::CaptionLiveDelta)
                : (isLocalLines ? ai_detail::AiJsonSchemaKind::CaptionLocalLines : ai_detail::AiJsonSchemaKind::None);

            const bool effIsFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
            sentDraftInReq = false;
            if (isGeminiDelta) {
                req.systemPrompt = isHelium
                    ? buildGeminiHeliumDeltaSystemPrompt(destLang, entry.job.sceneContextBlock)
                    : buildGeminiLiveDeltaSystemPrompt(destLang, entry.job.sceneContextBlock);
                if (!entry.job.priorContextSentence.empty()) {
                    req.userText += "<ctx>\n" + neutralizeCaptionPromptTags(entry.job.priorContextSentence) + "\n</ctx>\n";
                }
                if (!entry.job.prevMergeOriginal.empty()) {
                    req.userText += "<prev>\n" + neutralizeCaptionPromptTags(entry.job.prevMergeOriginal) + "\n</prev>\n";
                }
                if (!effIsFinal && includeDraft && !prevTransForDelta.empty()) {
                    if (!prevOrigForDelta.empty()) {
                        req.userText += "Previous speech: " + neutralizeCaptionPromptTags(prevOrigForDelta) + "\n";
                    }
                    req.userText += "Already on screen: " + neutralizeCaptionPromptTags(prevTransForDelta) + "\n";
                    sentDraftInReq = true;
                } else if (effIsFinal && includeDraft && !needFinalSplit &&
                           !prevTransForDelta.empty() && entry.job.prevMergeOriginal.empty()) {
                    // Single compact anchor line on non-split FINAL prevents end-of-sentence wording flashes!
                    req.userText += "Already on screen: " + neutralizeCaptionPromptTags(prevTransForDelta) + "\n";
                    sentDraftInReq = true;
                }
                req.userText += std::string("Current speech (") + (effIsFinal ? "final" : "live") + "): " +
                                neutralizeCaptionPromptTags(entry.job.originalText);
            } else if (isLocalLines) {
                req.systemPrompt = buildLocalCaptionLinesSystemPrompt(destLang, entry.job.sceneContextBlock);
                if (!entry.job.priorDialoguePairs.empty()) {
                    const size_t start = (entry.job.priorDialoguePairs.size() > 2u)
                        ? (entry.job.priorDialoguePairs.size() - 2u) : 0u;
                    for (size_t hi = start; hi < entry.job.priorDialoguePairs.size(); ++hi) {
                        const auto& p = entry.job.priorDialoguePairs[hi];
                        if (p.orig.empty() || p.trans.empty()) continue;
                        JsonValue ln = JsonValue::object();
                        ln["o"] = p.orig;
                        ln["t"] = p.trans;
                        JsonValue arr = JsonValue::array();
                        arr.asArrayMut().push_back(std::move(ln));
                        JsonValue hObj = JsonValue::object();
                        hObj["same_lang"] = false;
                        hObj["merge_prev"] = false;
                        hObj["lines"] = std::move(arr);
                        req.historyTurns.emplace_back(
                            "<speech>\n" + neutralizeCaptionPromptTags(p.orig) + "\n</speech>", hObj.dump());
                    }
                }
                if (!entry.job.prevMergeOriginal.empty()) {
                    req.userText += "<prev>\n" + neutralizeCaptionPromptTags(entry.job.prevMergeOriginal) + "\n</prev>\n";
                }
                req.userText += "<speech>\n" + neutralizeCaptionPromptTags(entry.job.originalText) + "\n</speech>";
            } else if (entry.job.target.isDedicatedMt) {
                const std::string lowMt = toLowerAscii(activeModel);
                const bool barePromptOnly = (lowMt.find("translategemma") != std::string::npos);
                if (!barePromptOnly) {
                    if (!entry.job.sceneContextBlock.empty()) req.userText += entry.job.sceneContextBlock + "\n";
                    if (!entry.job.priorDialoguePairs.empty()) {
                        for (const auto& p : entry.job.priorDialoguePairs) {
                            if (!p.orig.empty() && !p.trans.empty()) req.historyTurns.emplace_back(p.orig, p.trans);
                        }
                    } else if (!entry.job.priorContextSentence.empty()) {
                        req.userText += "<ctx>\n" + neutralizeCaptionPromptTags(entry.job.priorContextSentence) + "\n</ctx>\n";
                    }
                }
                const bool hasRefCtx = !req.userText.empty();
                const char* spanKind = (!barePromptOnly && !effIsFinal) ? "unfinished live spoken fragment" : "spoken subtitle";
                const std::string fragNote = (!barePromptOnly && !effIsFinal)
                    ? "; do NOT invent endings or add a trailing period unless present" : "";
                req.userText += permitSame
                    ? (std::string("Translate ONLY the following ") + spanKind + " into natural " + destLang +
                       (hasRefCtx ? " (use <scene>/<ctx> for terminology and pronouns only; never repeat them; " : " (") +
                       "if already completely in " + destLang + ", output [SAME]; keep any " + destLang +
                       " words as-is" + fragNote + "):\n" + entry.job.originalText)
                    : (std::string("Translate ONLY the following ") + spanKind + " into natural " + destLang +
                       (hasRefCtx ? (" (use <scene>/<ctx> for terminology and pronouns only; never repeat them" + fragNote + ")")
                                  : (fragNote.empty() ? "" : (" (" + fragNote.substr(2) + ")"))) +
                       ":\n" + entry.job.originalText);
            } else {
                const bool hasDraft = includeDraft && !entry.job.existingTranslationDraft.empty();
                req.systemPrompt = buildFastCaptionTranslateSystemPrompt(destLang, permitSame, entry.job.sceneContextBlock);
                if (!entry.job.priorDialoguePairs.empty()) {
                    for (const auto& p : entry.job.priorDialoguePairs) {
                        if (!p.orig.empty() && !p.trans.empty()) req.historyTurns.emplace_back(p.orig, p.trans);
                    }
                } else if (!entry.job.priorContextSentence.empty()) {
                    req.userText += "<ctx>\n" + neutralizeCaptionPromptTags(entry.job.priorContextSentence) + "\n</ctx>\n";
                }
                if (hasDraft) {
                    req.userText += "<draft>" + neutralizeCaptionPromptTags(entry.job.existingTranslationDraft) + "</draft>\n";
                    sentDraftInReq = true;
                }
                req.userText += std::string(effIsFinal ? "<text status=\"final\">" : "<text status=\"live\">") +
                                neutralizeCaptionPromptTags(entry.job.originalText) + "</text>";
            }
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
            }
            if (okCur) cbs.onPartial(entry.job.sessionGen, entry.job.segId, partialText, effFinal);
        };

        auto isVerbatimNormMatch = [](const std::string& src, const std::string& tr) {
            if (src.empty() || tr.empty()) return false;
            const std::string ns = normalizeCaptionCompareKey(src);
            return ns.size() >= 2u && ns == normalizeCaptionCompareKey(tr);
        };
        auto isStreamingVerbatimPrefix = [](const std::string& src, const std::string& partialTr) {
            if (src.empty() || partialTr.empty()) return false;
            const std::string ns = normalizeCaptionCompareKey(src);
            const std::string np = normalizeCaptionCompareKey(partialTr);
            return !np.empty() && ns.size() >= np.size() && ns.compare(0, np.size(), np) == 0;
        };

        auto runAttempt = [&]() -> ai_detail::ChatCallResponse {
            acc.clear();
            lastEmitMs = 0;
            return ai_detail::executeChatCompletionStream(req, [&](const std::string& delta) {
                acc += delta;
                if (!isStillCurrent()) {
                    cancel->store(true, std::memory_order_release);
                    return;
                }
                const uint64_t now = platform::monotonicMs();
                if (lastEmitMs != 0 && now - lastEmitMs < 16ULL) return;

                if (isGeminiDelta) {
                    std::string pOp, pTxt;
                    if (tryExtractCaptionLiveDeltaPartial(acc, pOp, pTxt)) {
                        if (pOp == "append" && sentDraftInReq && !prevTransForDelta.empty()) {
                            lastEmitMs = now;
                            emitPartialChecked(prevTransForDelta + pTxt);
                        } else if (pOp == "replace" && !isStreamingVerbatimPrefix(entry.job.originalText, pTxt)) {
                            lastEmitMs = now;
                            emitPartialChecked(pTxt);
                        }
                    }
                    return;
                }
                if (isLocalLines) {
                    if (acc.find('{') != std::string::npos) {
                        std::string pTxt;
                        if (tryExtractCaptionLocalLinesPartial(acc, entry.job.originalText, pTxt) &&
                            !isStreamingVerbatimPrefix(entry.job.originalText, pTxt)) {
                            lastEmitMs = now;
                            emitPartialChecked(pTxt);
                        }
                    } else if (!mightStillBeSameSentinelPrefix(acc) && !looksLikeUnparsedJsonOrProtocolLeak(acc)) {
                        const std::string clean = cleanTranslatedCaptionOutput(acc, /*streamingPartial=*/true);
                        if (!clean.empty() && !isStreamingVerbatimPrefix(entry.job.originalText, clean)) {
                            lastEmitMs = now;
                            emitPartialChecked(clean);
                        }
                    }
                    return;
                }
                if (mightStillBeSameSentinelPrefix(acc)) return;
                const std::string clean = cleanTranslatedCaptionOutput(acc, /*streamingPartial=*/true);
                if (!clean.empty() && !isUntranslatedCaptionEcho(entry.job.originalText, clean, destLang)) {
                    lastEmitMs = now;
                    emitPartialChecked(clean);
                }
            });
        };

        ai_detail::ChatCallResponse resp = runAttempt();
        if (!resp.ok && !cancel->load(std::memory_order_acquire) &&
            !entry.job.target.fallbackModel.empty() && activeModel != entry.job.target.fallbackModel &&
            isModelUnavailableError(resp.error)) {
            logWarn("LiveCaption [Translate] model '" + activeModel + "' unavailable (" + resp.error +
                    ") — falling back to '" + entry.job.target.fallbackModel + "'");
            activeModel = entry.job.target.fallbackModel;
            {
                std::lock_guard<std::mutex> lk(mu_);
                activeModelFallback_[fallbackKey] = activeModel;
                for (auto& slot : inFlight_) {
                    if (slot.cancel == cancel) { slot.model = activeModel; break; }
                }
            }
            // Rebuild request body & schema to match the fallback model (e.g. Helium tagged lines -> Flash-Lite JSON schema)!
            configureRequestBody(/*includeDraft=*/true, /*permitSame=*/allowSameSentinel);
            resp = runAttempt();
        }

        std::string rawResult = ai_detail::stripThinkBlocks(acc.empty() ? resp.assistantText : acc);
        bool isSameLang = false;
        bool isHoldNoop = false;
        std::string finalTrans;
        bool suppressedEcho = false;
        std::vector<CaptionCommittedLine> committedSplit;
        bool liveTailSameLang = false;
        bool didMergePrev = false;

        auto foldVerbatimTargetEcho = [&](const std::string& src, std::string& tr, bool& outSame, bool& outSupp) {
            if (tr.empty() || !isVerbatimNormMatch(src, tr)) return;
            if (captionTextCanBeUnmarkedSameLanguage(src, destLang)) { tr.clear(); outSame = true; }
            else if (isUntranslatedCaptionEcho(src, tr, destLang)) { tr.clear(); outSupp = true; }
        };

        if (isGeminiDelta && resp.ok) {
            const bool reqIsFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
            CaptionLiveDeltaParsed delta;
            if (parseCaptionLiveDeltaJson(rawResult, delta, entry.job.originalText, entry.job.prevMergeOriginal, reqIsFinal)) {
                for (auto& ln : delta.completed) {
                    if (!ln.trans.empty() && isVerbatimNormMatch(ln.orig, ln.trans) &&
                        captionTextCanBeUnmarkedSameLanguage(ln.orig, destLang)) {
                        ln.trans.clear();
                    }
                }
                if (!delta.completed.empty()) {
                    didMergePrev = delta.mergePrev && entry.job.prevMergeSegId != 0 && !entry.job.prevMergeOriginal.empty();
                    liveTailSameLang = (delta.liveOp == "already_target_lang");
                    finalTrans = (liveTailSameLang || delta.liveOp == "keep") ? std::string{} : trimAscii(delta.liveText);
                    if (!didMergePrev && delta.completed.size() == 1u && delta.completed[0].trans.empty() && finalTrans.empty()) {
                        isSameLang = true;
                    } else {
                        committedSplit = std::move(delta.completed);
                    }
                } else if (delta.mergePrev && delta.liveOp == "append" &&
                           entry.job.prevMergeSegId != 0 && !entry.job.prevMergeOriginal.empty() &&
                           !prevTransForDelta.empty()) {
                    didMergePrev = true;
                    const std::string mergedSrc = entry.job.prevMergeOriginal + " " + entry.job.originalText;
                    const std::string mergedTr = sanitizeCaptionTranscript(
                        prevTransForDelta + delta.liveText, /*streamingPartial=*/false, /*isTranslation=*/true);
                    committedSplit.push_back(CaptionCommittedLine{ mergedSrc, mergedTr });
                } else if (delta.liveOp == "already_target_lang") {
                    isSameLang = true;
                } else if (delta.liveOp == "keep") {
                    if (reqIsFinal && !prevTransForDelta.empty()) finalTrans = prevTransForDelta;
                    else if (!reqIsFinal) isHoldNoop = true;
                    // On `reqIsFinal` with empty `prevTransForDelta`, NEVER wipe to `sameLanguage=true`; leave !okDone so row stays intact.
                } else if (delta.liveOp == "append") {
                    finalTrans = (!sentDraftInReq || prevTransForDelta.empty())
                        ? trimAscii(delta.liveText)
                        : sanitizeCaptionTranscript(prevTransForDelta + delta.liveText, /*streamingPartial=*/false, /*isTranslation=*/true);
                } else {
                    finalTrans = trimAscii(delta.liveText);
                }
            } else if (!looksLikeUnparsedJsonOrProtocolLeak(rawResult)) {
                finalTrans = cleanTranslatedCaptionOutput(rawResult, /*streamingPartial=*/false);
            }
            if (committedSplit.empty()) foldVerbatimTargetEcho(entry.job.originalText, finalTrans, isSameLang, suppressedEcho);
        } else if (isLocalLines && resp.ok) {
            CaptionLocalLinesParsed loc;
            if (parseCaptionLocalLinesJson(rawResult, loc)) {
                if (loc.lines.size() == 1u && !loc.mergePrev && !loc.lines[0].trans.empty() &&
                    isVerbatimNormMatch(loc.lines[0].orig, loc.lines[0].trans) &&
                    !captionTextCanBeUnmarkedSameLanguage(loc.lines[0].orig, destLang) &&
                    isUntranslatedCaptionEcho(loc.lines[0].orig, loc.lines[0].trans, destLang)) {
                    loc.lines.clear();
                    suppressedEcho = true;
                }
                for (auto& ln : loc.lines) {
                    if (!ln.trans.empty() && isVerbatimNormMatch(ln.orig, ln.trans) &&
                        (captionTextCanBeUnmarkedSameLanguage(ln.orig, destLang) ||
                         isUntranslatedCaptionEcho(ln.orig, ln.trans, destLang))) {
                        ln.trans.clear();
                    }
                }
                if (loc.sameLang) {
                    isSameLang = true;
                } else if (!loc.lines.empty()) {
                    const bool wantFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
                    const bool hasPrev = (entry.job.prevMergeSegId != 0 && !entry.job.prevMergeOriginal.empty());
                    if (!loc.mergePrev && hasPrev && loc.lines.size() >= 2u) {
                        const std::string nPrev = normalizeCaptionCompareKey(entry.job.prevMergeOriginal);
                        if (!nPrev.empty() && normalizeCaptionCompareKey(loc.lines[0].orig) == nPrev) {
                            loc.lines.erase(loc.lines.begin());
                        }
                    }
                    const bool validMerge = loc.mergePrev && hasPrev;
                    if (validMerge) {
                        if (loc.lines.size() >= 2u) {
                            const std::string comb = entry.job.prevMergeOriginal + " " + entry.job.originalText;
                            const std::vector<CaptionCommittedLine> firstOnly{ loc.lines[0] };
                            const size_t consumed = advanceCommittedTurnCursor(comb, 0, firstOnly);
                            const std::string tailAfter0 = sliceUncommittedTurnTail(
                                comb, consumed, buildCommittedTurnAnchor(firstOnly));
                            if (!hasCaptionSpokenToken(tailAfter0)) loc.lines.resize(1u);
                        }
                        didMergePrev = true;
                        if (loc.lines.size() == 1u || wantFinal) {
                            committedSplit = std::move(loc.lines);
                        } else {
                            finalTrans = trimAscii(loc.lines.back().trans);
                            liveTailSameLang = finalTrans.empty() &&
                                               captionTextCanPlausiblyBeTargetLang(loc.lines.back().orig, destLang);
                            loc.lines.pop_back();
                            committedSplit = std::move(loc.lines);
                        }
                    } else if (loc.lines.size() >= 2u) {
                        if (wantFinal) {
                            committedSplit = std::move(loc.lines);
                        } else {
                            finalTrans = trimAscii(loc.lines.back().trans);
                            liveTailSameLang = finalTrans.empty() &&
                                               captionTextCanPlausiblyBeTargetLang(loc.lines.back().orig, destLang);
                            loc.lines.pop_back();
                            committedSplit = std::move(loc.lines);
                        }
                    } else {
                        finalTrans = trimAscii(loc.lines[0].trans);
                        if (finalTrans.empty() && captionTextCanPlausiblyBeTargetLang(loc.lines[0].orig, destLang)) {
                            isSameLang = true;
                        }
                    }
                }
            } else if (isSameLanguageCaptionSentinel(rawResult)) {
                isSameLang = true;
            } else if (!looksLikeUnparsedJsonOrProtocolLeak(rawResult)) {
                finalTrans = cleanTranslatedCaptionOutput(rawResult, /*streamingPartial=*/false);
                foldVerbatimTargetEcho(entry.job.originalText, finalTrans, isSameLang, suppressedEcho);
            }
        } else {
            isSameLang = resp.ok && isSameLanguageCaptionSentinel(rawResult);
            if (isSameLang && !cancel->load(std::memory_order_acquire) &&
                (!allowSameSentinel || !entry.job.existingTranslationDraft.empty())) {
                logWarn("LiveCaption [Translate] rejected spurious [SAME] on seg=" +
                        std::to_string(entry.job.segId) + " — retrying cleanly without <draft>");
                configureRequestBody(/*includeDraft=*/false, /*permitSame=*/false);
                resp = runAttempt();
                rawResult = ai_detail::stripThinkBlocks(acc.empty() ? resp.assistantText : acc);
                isSameLang = false;
            }
            if (!looksLikeUnparsedJsonOrProtocolLeak(rawResult)) {
                finalTrans = isSameLang ? std::string{} : cleanTranslatedCaptionOutput(rawResult, /*streamingPartial=*/false);
            }
            if (resp.ok && !isSameLang && !finalTrans.empty() && !cancel->load(std::memory_order_acquire) &&
                isUntranslatedCaptionEcho(entry.job.originalText, finalTrans, destLang)) {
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
                finalTrans = cleanTranslatedCaptionOutput(rawResult, /*streamingPartial=*/false);
                if (!finalTrans.empty() && isUntranslatedCaptionEcho(entry.job.originalText, finalTrans, destLang)) {
                    if (isVerbatimNormMatch(entry.job.originalText, finalTrans) &&
                        captionTextCanBeUnmarkedSameLanguage(entry.job.originalText, destLang)) {
                        finalTrans.clear();
                        isSameLang = true;
                    } else {
                        logWarn("LiveCaption [Translate] retry still echoed source language on seg=" +
                                std::to_string(entry.job.segId) + " — suppressing untranslated echo");
                        finalTrans.clear();
                        suppressedEcho = true;
                    }
                    resp.ok = true;
                    resp.error.clear();
                }
            }
        }

        if (!committedSplit.empty()) {
            const uint64_t elapsedMs = platform::monotonicMs() - t0;
            releaseAndEmit(false, {}, [&](bool effFinal) {
                logInfo("LiveCaption [Translate " + activeModel + "] seg=" + std::to_string(entry.job.segId) +
                        (didMergePrev ? (" merge_prev=" + std::to_string(entry.job.prevMergeSegId)) : "") +
                        " committed=" + std::to_string(committedSplit.size()) +
                        (effFinal ? " (final)" : " (live)") +
                        " latency=" + std::to_string(elapsedMs) + "ms" +
                        (resp.usageSummary.empty() ? "" : (" (" + resp.usageSummary + ")")));
                if (cbs.onCommittedSplit) {
                    const std::string cursorSource = didMergePrev
                        ? (entry.job.prevMergeOriginal + " " + entry.job.originalText)
                        : entry.job.originalText;
                    const size_t consumedCps = advanceCommittedTurnCursor(cursorSource, 0, committedSplit);
                    const std::string sentTailOrig = sliceUncommittedTurnTail(
                        cursorSource, consumedCps, buildCommittedTurnAnchor(committedSplit));
                    cbs.onCommittedSplit(entry.job.sessionGen, entry.job.segId,
                                         didMergePrev ? entry.job.prevMergeSegId : 0ULL,
                                         didMergePrev ? entry.job.prevMergeOriginal : std::string{},
                                         didMergePrev, committedSplit, entry.job.originalText, sentTailOrig,
                                         finalTrans, liveTailSameLang, effFinal, targetLang, activeModel);
                } else if (cbs.onFinished) {
                    std::string joined;
                    for (const auto& c : committedSplit) {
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

        if (isHoldNoop) {
            const uint64_t elapsedMs = platform::monotonicMs() - t0;
            releaseAndEmit(false, {}, [&](bool effFinal) {
                logInfo("LiveCaption [Translate " + activeModel + "] seg=" + std::to_string(entry.job.segId) +
                        (effFinal ? " (final-hold)" : " (live-hold)") +
                        " latency=" + std::to_string(elapsedMs) + "ms" +
                        (resp.usageSummary.empty() ? "" : (" (" + resp.usageSummary + ")")));
                if (effFinal && cbs.onFinished && !prevTransForDelta.empty()) {
                    cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, prevTransForDelta, true, {});
                }
            });
            continue;
        }

        const bool okDone = resp.ok && (isSameLang || suppressedEcho || !finalTrans.empty());
        const uint64_t elapsedMs = platform::monotonicMs() - t0;
        releaseAndEmit(okDone && !suppressedEcho, finalTrans, [&](bool effFinal) {
            if (okDone) {
                logInfo("LiveCaption [Translate " + activeModel + "] seg=" + std::to_string(entry.job.segId) +
                        (effFinal ? " (final)" : " (live)") +
                        (isSameLang ? " [same-lang]" : (suppressedEcho ? " [echo-suppressed]" : "")) +
                        " latency=" + std::to_string(elapsedMs) + "ms" +
                        (resp.usageSummary.empty() ? "" : (" (" + resp.usageSummary + ")")));
                if (cbs.onFinished) {
                    cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, finalTrans, effFinal,
                                   suppressedEcho ? std::string("suppressed_echo") : std::string{});
                }
            } else {
                if (!resp.error.empty() && resp.error != "Cancelled") {
                    logWarn("LiveCaption [Translate " + activeModel + "] seg=" + std::to_string(entry.job.segId) +
                            " failed in " + std::to_string(elapsedMs) + "ms: " + resp.error);
                }
                if (cbs.onFinished) {
                    cbs.onFinished(entry.job.sessionGen, entry.job.segId, false, {}, effFinal, resp.error);
                }
            }
        });
    }
}

} // namespace hoverdict
