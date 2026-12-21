#include "caption/caption_translator.h"
#include "ai/ai_chat_transport.h"
#include "caption/caption_context.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_text_format.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace hoverdict {

namespace {

std::string normalizeDedupKey(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        const uint32_t cp = decodeUtf8Codepoint(text, i);
        if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) {
            out.push_back(static_cast<char>(cp));
        } else if (cp >= 'A' && cp <= 'Z') {
            out.push_back(static_cast<char>(cp + 32));
        } else if (cp > 0x7Fu && isUnicodeLetterCp(cp)) {
            encodeUtf8Codepoint(toLowerCodepoint(cp), out);
        }
    }
    return out;
}

bool isModelUnavailableError(const std::string& err) {
    const std::string lo = toLowerAscii(err);
    if (lo.find("http 404") != std::string::npos ||
        lo.find("model_not_found") != std::string::npos ||
        lo.find("invalid model") != std::string::npos) {
        return true;
    }
    if (lo.find("model") == std::string::npos) return false;
    return lo.find("not found") != std::string::npos ||
           lo.find("not supported") != std::string::npos ||
           lo.find("does not exist") != std::string::npos ||
           lo.find("unknown model") != std::string::npos ||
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

bool isMinorEditContinuation(const std::string& prevNorm, const std::string& nextNorm) {
    if (prevNorm.empty() || nextNorm.size() <= prevNorm.size()) return false;
    if (nextNorm.compare(0, prevNorm.size(), prevNorm) == 0) return true;
    if (prevNorm.size() < 12u) return false;
    size_t total = 0, matched = 0;
    for (size_t i = 0; i + 4u <= prevNorm.size(); i += 4u) {
        ++total;
        if (nextNorm.find(prevNorm.data() + i, 0, 4u) != std::string::npos) ++matched;
    }
    return total > 0 && (matched * 100u >= total * 70u);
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
        if (cfgSnap_.ai != cfg.ai) {
            activeModelFallback_.clear();
        }
        if (cfgSnap_.targetLanguage != cfg.targetLanguage) {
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

void CaptionTranslationPool::cancelSegment(uint64_t sessionGen, uint64_t segId, bool markFinal) {
    if (segId == 0) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (exit_ || sessionGen != activeSessionGen_) return;
        const uint64_t rev = ++latestRevBySeg_[segId];
        latestAppliedRevBySeg_[segId] = rev;
        if (markFinal) {
            latestFinalRevBySeg_[segId] = rev;
        } else {
            latestFinalRevBySeg_.erase(segId);
        }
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
                                              const std::string& translation) {
    if (segId == 0 || origText.empty() || translation.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (exit_ || sessionGen != activeSessionGen_) return;
    const std::string norm = normalizeDedupKey(origText);
    if (!norm.empty()) {
        completedBySeg_[segId] = CompletedSegCache{ origText, norm, targetLang, model, translation };
    }
}

void CaptionTranslationPool::submit(CaptionTranslateJob job) {
    if (job.segId == 0 || trimAscii(job.originalText).empty()) return;
    if (job.target.endpoint.empty() || job.target.model.empty()) return;

    const std::string effTargetLang = job.target.targetLanguage.empty()
        ? "Simplified Chinese" : job.target.targetLanguage;
    const std::string normKey = normalizeDedupKey(job.originalText);
    const std::string rawWantModel = (!job.isFinal && !job.target.interimModel.empty())
        ? job.target.interimModel : job.target.model;

    std::vector<std::pair<uint64_t, uint64_t>> evictedFinals;
    CaptionTranslateCallbacks evictedCbs;
    bool notifyWorker = false;

    {
        std::lock_guard<std::mutex> lk(mu_);
        if (exit_ || job.sessionGen != activeSessionGen_) return;

        // Never let a late speculative draft overwrite or supersede an already finalized segment!
        if (!job.isFinal && latestFinalRevBySeg_.find(job.segId) != latestFinalRevBySeg_.end()) {
            return;
        }

        // On single-slot local GPUs, skip speculative drafts whenever >= 2 finalized sentences are
        // already queued so limited VRAM/compute prioritizes finalized lines with zero backlog.
        if (!job.isFinal && ai_detail::isLocalEndpointUrl(job.target.endpoint)) {
            size_t queuedFinals = 0;
            for (const auto& q : pending_) {
                if (q.job.isFinal) ++queuedFinals;
            }
            if (queuedFinals >= 2u) return;
        }

        const std::string wantModel = resolveEffectiveModelLocked(job.target.endpoint, rawWantModel);

        // Zero-waste in-flight promotion: if FINAL arrives with the exact same normalized wording AND
        // the same effective model tier as an already in-flight speculative translation, promote it!
        if (job.isFinal && !normKey.empty()) {
            for (auto& slot : inFlight_) {
                if (slot.segId == job.segId && slot.cancel && !slot.cancel->load(std::memory_order_acquire) &&
                    slot.origNormKey == normKey && slot.targetLang == effTargetLang && slot.model == wantModel) {
                    slot.isFinal = true;
                    if (slot.promotedFinal) slot.promotedFinal->store(true, std::memory_order_release);
                    latestRevBySeg_[job.segId] = slot.revision;
                    latestFinalRevBySeg_[job.segId] = slot.revision;
                    pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [&](const QueuedEntry& e) {
                        return e.job.segId == job.segId;
                    }), pending_.end());
                    return;
                }
            }
        }

        const uint64_t rev = ++latestRevBySeg_[job.segId];
        if (job.isFinal) {
            latestFinalRevBySeg_[job.segId] = rev;
        }
        if (latestRevBySeg_.size() > 256) {
            uint64_t minKeep = (job.segId > 128) ? (job.segId - 128) : 0;
            for (auto it = latestRevBySeg_.begin(); it != latestRevBySeg_.end(); ) {
                if (it->first < minKeep) it = latestRevBySeg_.erase(it);
                else ++it;
            }
            for (auto it = latestFinalRevBySeg_.begin(); it != latestFinalRevBySeg_.end(); ) {
                if (it->first < minKeep) it = latestFinalRevBySeg_.erase(it);
                else ++it;
            }
            for (auto it = latestAppliedRevBySeg_.begin(); it != latestAppliedRevBySeg_.end(); ) {
                if (it->first < minKeep) it = latestAppliedRevBySeg_.erase(it);
                else ++it;
            }
            for (auto it = completedBySeg_.begin(); it != completedBySeg_.end(); ) {
                if (it->first < minKeep) it = completedBySeg_.erase(it);
                else ++it;
            }
            for (auto it = consecutiveSpecCancelsBySeg_.begin(); it != consecutiveSpecCancelsBySeg_.end(); ) {
                if (it->first < minKeep) it = consecutiveSpecCancelsBySeg_.erase(it);
                else ++it;
            }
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
                // Cancel stale speculative jobs on genuine prefix rewrites (or target/model change),
                // while keeping growing continuations with minor ASR edits running and capping
                // consecutive speculative cancels per segment to 1 without a completion so live
                // translation updates can never starve behind continuous ASR disfluency churn.
                if (!keepRunning && (!sameTargetAndModel || cancelStreak == 0u)) {
                    slot.cancel->store(true, std::memory_order_release);
                    if (sameTargetAndModel) ++cancelStreak;
                }
            }
        }

        // Coalesce if a pending job for this segment already exists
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
            // Cap pending backlog so extreme outages never build up multi-sentence lag.
            // If an extreme burst evicts a FINAL job, notify `onFinished(ok=false, isFinal=true)` outside `mu_`
            // so its UI segment never stays stuck in `streaming = true`.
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
            ensureWorkersStartedLocked();
        }
    }

    if (notifyWorker) cv_.notify_one();
    if (!evictedFinals.empty() && evictedCbs.onFinished) {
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
            const bool isLocal = ai_detail::isLocalEndpointUrl(cand.job.target.endpoint);
            if (isLocal && activeLocalCount_ >= 1) continue;

            bool segBusy = false;
            for (const auto& slot : inFlight_) {
                if (slot.segId == cand.job.segId) {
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
            const std::string rawSlotModel = (!outEntry.job.isFinal && !outEntry.job.target.interimModel.empty())
                ? outEntry.job.target.interimModel : outEntry.job.target.model;
            const std::string slotModel = resolveEffectiveModelLocked(outEntry.job.target.endpoint, rawSlotModel);
            inFlight_.push_back(InFlightSlot{
                outEntry.job.segId, outEntry.revision, outEntry.job.isFinal,
                normalizeDedupKey(outEntry.job.originalText), effLang, slotModel,
                outCancel, outPromotedFinal
            });
            if (ai_detail::isLocalEndpointUrl(outEntry.job.target.endpoint)) {
                ++activeLocalCount_;
            }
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

        const bool isLocal = ai_detail::isLocalEndpointUrl(entry.job.target.endpoint);
        const std::string targetLang = entry.job.target.targetLanguage.empty()
            ? "Simplified Chinese" : entry.job.target.targetLanguage;
        const std::string normKey = normalizeDedupKey(entry.job.originalText);

        const auto connectorKind = ai_detail::detectCloudConnector(entry.job.target.endpoint);
        const bool isGeminiDelta =
            (connectorKind == ai_detail::CloudConnectorKind::GeminiNative) &&
            !entry.job.target.isDedicatedMt;
        const bool isLocalLines =
            entry.job.target.useLocalLinesSchema && !entry.job.target.isDedicatedMt;
        AppConfig cfg;
        CaptionTranslateCallbacks cbs;
        bool hasCompletedMatch = false;
        std::string cachedTrans;
        std::string prevOrigForDelta;
        std::string prevTransForDelta;
        const std::string rawRequestedModel = (!entry.job.isFinal && !entry.job.target.interimModel.empty())
            ? entry.job.target.interimModel : entry.job.target.model;
        const std::string fallbackKey = entry.job.target.endpoint + "|" + rawRequestedModel;
        std::string activeModel;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cfg = cfgSnap_;
            cbs = cbs_;
            activeModel = resolveEffectiveModelLocked(entry.job.target.endpoint, rawRequestedModel);
            auto cit = completedBySeg_.find(entry.job.segId);
            if (!normKey.empty() && cit != completedBySeg_.end() &&
                cit->second.targetLang == targetLang && cit->second.model == activeModel) {
                if (cit->second.origNormKey == normKey) {
                    hasCompletedMatch = true;
                    cachedTrans = cit->second.translation;
                } else if (!entry.job.existingTranslationDraft.empty() &&
                           !cit->second.origText.empty() && !cit->second.translation.empty()) {
                    prevOrigForDelta = cit->second.origText;
                    prevTransForDelta = cit->second.translation;
                }
            }
        }

        auto isStillCurrent = [&]() -> bool {
            if (cancel->load(std::memory_order_acquire)) return false;
            std::lock_guard<std::mutex> lk(mu_);
            if (exit_ || entry.job.sessionGen != activeSessionGen_ || entry.epoch != poolEpoch_) return false;
            auto fit = latestFinalRevBySeg_.find(entry.job.segId);
            if (fit != latestFinalRevBySeg_.end() && fit->second > entry.revision) return false;
            auto ait = latestAppliedRevBySeg_.find(entry.job.segId);
            if (ait != latestAppliedRevBySeg_.end() && ait->second >= entry.revision) return false;
            if (entry.job.isFinal || promotedFinal->load(std::memory_order_acquire)) {
                auto it = latestRevBySeg_.find(entry.job.segId);
                return it != latestRevBySeg_.end() && it->second == entry.revision;
            }
            return true;
        };

        // Atomically checks currency, reads `promotedFinal`, writes `completedBySeg_` cache, and removes the
        // `inFlight_` slot under ONE `mu_` critical section — eliminating any race between `submit(FINAL)`
        // in-flight promotion and worker completion.
        auto finalizeAndReleaseSlot = [&](bool cacheableOk,
                                          const std::string& cacheTrans,
                                          bool& outStillCurrent,
                                          bool& outEffFinal) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                outEffFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
                bool cur = !cancel->load(std::memory_order_acquire) &&
                           !exit_ && (entry.job.sessionGen == activeSessionGen_) &&
                           (entry.epoch == poolEpoch_);
                if (cur) {
                    auto fit = latestFinalRevBySeg_.find(entry.job.segId);
                    auto ait = latestAppliedRevBySeg_.find(entry.job.segId);
                    if ((fit != latestFinalRevBySeg_.end() && fit->second > entry.revision) ||
                        (ait != latestAppliedRevBySeg_.end() && ait->second >= entry.revision)) {
                        cur = false;
                    } else if (outEffFinal) {
                        auto it = latestRevBySeg_.find(entry.job.segId);
                        cur = (it != latestRevBySeg_.end() && it->second == entry.revision);
                    }
                }
                outStillCurrent = cur;
                if (cur && entry.job.sessionGen == activeSessionGen_) {
                    auto& applied = latestAppliedRevBySeg_[entry.job.segId];
                    if (entry.revision > applied) applied = entry.revision;
                    consecutiveSpecCancelsBySeg_.erase(entry.job.segId);
                    if (cacheableOk && !normKey.empty()) {
                        completedBySeg_[entry.job.segId] = CompletedSegCache{
                            entry.job.originalText, normKey, targetLang, activeModel, cacheTrans
                        };
                    }
                }
                for (auto it = inFlight_.begin(); it != inFlight_.end(); ++it) {
                    if (it->cancel == cancel) {
                        inFlight_.erase(it);
                        break;
                    }
                }
                if (isLocal && activeLocalCount_ > 0) --activeLocalCount_;
            }
            cv_.notify_all();
        };

        if (hasCompletedMatch) {
            bool cur = false, effFinal = false;
            finalizeAndReleaseSlot(false, {}, cur, effFinal);
            if (cur) {
                logInfo("LiveCaption [Translate dedup] seg=" + std::to_string(entry.job.segId) +
                        (effFinal ? " (final)" : " (live)") + " reused cached translation (0 tokens)");
                if (cbs.onFinished) {
                    cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, cachedTrans, effFinal, {});
                }
            }
            continue;
        }

        std::shared_ptr<void> localGuard;
        if (entry.job.target.isBuiltinLocal && cbs.prepareLocalLlm) {
            std::string wakeErr;
            if (!cbs.prepareLocalLlm(cfg, cancel.get(), localGuard, wakeErr)) {
                bool cur = false, effFinal = false;
                finalizeAndReleaseSlot(false, {}, cur, effFinal);
                if (cur && cbs.onFinished) {
                    cbs.onFinished(entry.job.sessionGen, entry.job.segId, false, {}, effFinal, wakeErr);
                }
                continue;
            }
        }

        if (!isGeminiDelta && !isLocalLines && captionTextAlreadyPureTargetLang(entry.job.originalText, targetLang)) {
            bool cur = false, effFinal = false;
            finalizeAndReleaseSlot(false, {}, cur, effFinal);
            if (cur && cbs.onFinished) {
                cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, {}, effFinal, {});
            }
            continue;
        }
        const std::string destLang = targetLang;
        const bool allowSameSentinel = !isGeminiDelta && !isLocalLines &&
                                       captionTextCanPlausiblyBeTargetLang(entry.job.originalText, destLang);

        ai_detail::ChatCallRequest req;
        req.endpoint = entry.job.target.endpoint;
        req.model = activeModel;
        req.apiKey = entry.job.target.apiKey;
        req.maxTokens = (isGeminiDelta || isLocalLines) ? 512 : 320;
        req.timeoutMs = isLocal ? 9000 : (entry.job.isFinal ? 7500 : 5500);
        req.cancelFlag = cancel.get();
        req.schema = isGeminiDelta ? ai_detail::AiJsonSchemaKind::CaptionLiveDelta
                   : (isLocalLines ? ai_detail::AiJsonSchemaKind::CaptionLocalLines
                                   : ai_detail::AiJsonSchemaKind::None);
        req.allowLocalTransientRetry = isLocal;
        req.allowHedge = !isLocal;

        auto configureRequestBody = [&](bool includeDraft, bool permitSame) {
            req.systemPrompt.clear();
            req.userText.clear();
            req.historyTurns.clear();
            const bool effIsFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
            if (isGeminiDelta) {
                req.systemPrompt = ai_detail::isGeminiHeliumModel(activeModel)
                    ? buildGeminiHeliumDeltaSystemPrompt(destLang, entry.job.sceneContextBlock)
                    : buildGeminiLiveDeltaSystemPrompt(destLang, entry.job.sceneContextBlock);
                if (!entry.job.priorContextSentence.empty()) {
                    req.userText += "<ctx>\n" + neutralizeCaptionPromptTags(entry.job.priorContextSentence) + "\n</ctx>\n";
                }
                if (!entry.job.prevMergeOriginal.empty()) {
                    req.userText += "<prev>\n" + neutralizeCaptionPromptTags(entry.job.prevMergeOriginal) + "\n</prev>\n";
                }
                if (includeDraft && !prevOrigForDelta.empty() && !prevTransForDelta.empty()) {
                    req.userText += "Previous speech: " + prevOrigForDelta + "\n"
                                    "Already on screen: " + prevTransForDelta + "\n";
                }
                req.userText += std::string("Current speech (") + (effIsFinal ? "final" : "live") + "): " +
                                entry.job.originalText;
            } else if (isLocalLines) {
                req.systemPrompt = buildLocalCaptionLinesSystemPrompt(destLang, entry.job.sceneContextBlock);
                if (!entry.job.prevMergeOriginal.empty()) {
                    req.userText += "<prev>\n" + neutralizeCaptionPromptTags(entry.job.prevMergeOriginal) + "\n</prev>\n";
                }
                req.userText += "<speech>\n" + neutralizeCaptionPromptTags(entry.job.originalText) + "\n</speech>";
            } else if (entry.job.target.isDedicatedMt) {
                const std::string lowMt = toLowerAscii(activeModel);
                const bool barePromptOnly = (lowMt.find("translategemma") != std::string::npos);
                if (!barePromptOnly) {
                    if (!entry.job.sceneContextBlock.empty()) {
                        req.userText += entry.job.sceneContextBlock + "\n";
                    }
                    if (!entry.job.priorDialoguePairs.empty()) {
                        for (const auto& p : entry.job.priorDialoguePairs) {
                            if (!p.orig.empty() && !p.trans.empty()) {
                                req.historyTurns.emplace_back(p.orig, p.trans);
                            }
                        }
                    } else if (!entry.job.priorContextSentence.empty()) {
                        req.userText += "<ctx>\n" + neutralizeCaptionPromptTags(entry.job.priorContextSentence) + "\n</ctx>\n";
                    }
                }
                const bool hasRefCtx = !req.userText.empty();
                const char* spanKind = (!barePromptOnly && !effIsFinal)
                    ? "unfinished live spoken fragment"
                    : "spoken subtitle";
                const std::string fragNote = (!barePromptOnly && !effIsFinal)
                    ? "; do NOT invent endings or add a trailing period unless present"
                    : "";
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
                req.systemPrompt = buildFastCaptionTranslateSystemPrompt(
                    destLang, permitSame, entry.job.sceneContextBlock, hasDraft);
                if (!entry.job.priorDialoguePairs.empty()) {
                    for (const auto& p : entry.job.priorDialoguePairs) {
                        if (!p.orig.empty() && !p.trans.empty()) {
                            req.historyTurns.emplace_back(p.orig, p.trans);
                        }
                    }
                } else if (!entry.job.priorContextSentence.empty()) {
                    req.userText += "<ctx>\n" + neutralizeCaptionPromptTags(entry.job.priorContextSentence) + "\n</ctx>\n";
                }
                if (hasDraft) {
                    req.userText += "<draft>" + neutralizeCaptionPromptTags(entry.job.existingTranslationDraft) + "</draft>\n";
                }
                req.userText += std::string(effIsFinal ? "<text status=\"final\">" : "<text status=\"live\">") +
                                neutralizeCaptionPromptTags(entry.job.originalText) + "</text>";
            }
        };
        const bool upgradingFromLiteInterim = entry.job.isFinal &&
            !entry.job.target.interimModel.empty() && entry.job.target.interimModel != activeModel;
        configureRequestBody(/*includeDraft=*/!upgradingFromLiteInterim, /*permitSame=*/allowSameSentinel);

        const uint64_t t0 = platform::monotonicMs();
        std::string acc;
        uint64_t lastEmitMs = 0;

        auto runAttempt = [&]() -> ai_detail::ChatCallResponse {
            acc.clear();
            lastEmitMs = 0;
            return ai_detail::executeChatCompletionStream(req, [&](const std::string& delta) {
                acc += delta;
                if (!isStillCurrent()) {
                    cancel->store(true, std::memory_order_release);
                    return;
                }
                if (isGeminiDelta) {
                    const uint64_t now = platform::monotonicMs();
                    if (lastEmitMs == 0 || now - lastEmitMs >= 16ULL) {
                        std::string pOp, pTxt;
                        if (tryExtractCaptionLiveDeltaPartial(acc, pOp, pTxt) && cbs.onPartial) {
                            if (pOp == "append") {
                                lastEmitMs = now;
                                const bool effFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
                                cbs.onPartial(entry.job.sessionGen, entry.job.segId, prevTransForDelta + pTxt, effFinal);
                            } else if (pOp == "replace") {
                                // `updateSegmentTranslation(..., isStreamingPartial=true)` already holds divergent
                                // rewrites steady while streaming clean prefix extensions immediately!
                                lastEmitMs = now;
                                const bool effFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
                                cbs.onPartial(entry.job.sessionGen, entry.job.segId, pTxt, effFinal);
                            }
                        }
                    }
                    return;
                }
                if (isLocalLines) {
                    const uint64_t now = platform::monotonicMs();
                    if (lastEmitMs == 0 || now - lastEmitMs >= 16ULL) {
                        const std::string tAcc = trimAscii(acc);
                        if (!tAcc.empty() && tAcc.front() == '{') {
                            std::string pTxt;
                            if (tryExtractCaptionLocalLinesPartial(acc, entry.job.originalText, pTxt) && cbs.onPartial) {
                                lastEmitMs = now;
                                const bool effFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
                                cbs.onPartial(entry.job.sessionGen, entry.job.segId, pTxt, effFinal);
                            }
                        } else if (!mightStillBeSameSentinelPrefix(acc)) {
                            const std::string clean = cleanTranslatedCaptionOutput(acc, /*streamingPartial=*/true);
                            if (!clean.empty() && cbs.onPartial) {
                                lastEmitMs = now;
                                const bool effFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
                                cbs.onPartial(entry.job.sessionGen, entry.job.segId, clean, effFinal);
                            }
                        }
                    }
                    return;
                }
                if (mightStillBeSameSentinelPrefix(acc)) return;
                const uint64_t now = platform::monotonicMs();
                if (lastEmitMs == 0 || now - lastEmitMs >= 16ULL) {
                    const std::string clean = cleanTranslatedCaptionOutput(acc, /*streamingPartial=*/true);
                    if (!clean.empty() && cbs.onPartial &&
                        !isUntranslatedCaptionEcho(entry.job.originalText, clean, destLang)) {
                        lastEmitMs = now;
                        const bool effFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
                        cbs.onPartial(entry.job.sessionGen, entry.job.segId, clean, effFinal);
                    }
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
                    if (slot.cancel == cancel) {
                        slot.model = activeModel;
                        break;
                    }
                }
            }
            req.model = activeModel;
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

        if (isGeminiDelta && resp.ok) {
            CaptionLiveDeltaParsed delta;
            if (parseCaptionLiveDeltaJson(rawResult, delta, entry.job.originalText, entry.job.prevMergeOriginal)) {
                if (!delta.completed.empty()) {
                    didMergePrev = delta.mergePrev && entry.job.prevMergeSegId != 0 && !entry.job.prevMergeOriginal.empty();
                    committedSplit = std::move(delta.completed);
                    liveTailSameLang = (delta.liveOp == "already_target_lang");
                    finalTrans = (liveTailSameLang || delta.liveOp == "keep") ? std::string{} : trimAscii(delta.liveText);
                } else if (delta.liveOp == "already_target_lang") {
                    isSameLang = true;
                } else if (delta.liveOp == "keep") {
                    const bool wantFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
                    if (wantFinal && !prevTransForDelta.empty()) finalTrans = prevTransForDelta;
                    else isHoldNoop = true;
                } else if (delta.liveOp == "append") {
                    finalTrans = prevTransForDelta.empty()
                        ? trimAscii(delta.liveText)
                        : sanitizeCaptionTranscript(prevTransForDelta + delta.liveText, /*streamingPartial=*/false, /*isTranslation=*/true);
                } else {
                    finalTrans = trimAscii(delta.liveText);
                }
            } else {
                finalTrans = cleanTranslatedCaptionOutput(rawResult, /*streamingPartial=*/false);
            }
        } else if (isLocalLines && resp.ok) {
            CaptionLocalLinesParsed loc;
            if (parseCaptionLocalLinesJson(rawResult, loc)) {
                if (loc.sameLang) {
                    isSameLang = true;
                } else if (!loc.lines.empty()) {
                    const bool wantFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
                    const bool hasPrev = (entry.job.prevMergeSegId != 0 && !entry.job.prevMergeOriginal.empty());
                    // If the model explicitly answered `merge_prev: false` yet still echoed our `<prev>` input
                    // as `lines[0]` before `<speech>`, strip the echoed `<prev>` entry cleanly!
                    if (!loc.mergePrev && hasPrev && loc.lines.size() >= 2u) {
                        const std::string nPrev = normalizeCaptionCompareKey(entry.job.prevMergeOriginal);
                        const std::string nL0 = normalizeCaptionCompareKey(loc.lines[0].orig);
                        if (!nPrev.empty() && nL0 == nPrev) {
                            loc.lines.erase(loc.lines.begin());
                        }
                    }
                    const bool validMerge = loc.mergePrev && hasPrev;
                    if (validMerge) {
                        // If `lines[0]` already consumed the full `<prev> + <speech>`, trim any duplicate trailing echo.
                        if (loc.lines.size() >= 2u) {
                            const std::string comb = entry.job.prevMergeOriginal + " " + entry.job.originalText;
                            const std::vector<CaptionCommittedLine> firstOnly{ loc.lines[0] };
                            const size_t consumed = advanceCommittedTurnCursor(comb, 0, firstOnly);
                            const std::string tailAfter0 = sliceUncommittedTurnTail(
                                comb, consumed, buildCommittedTurnAnchor(firstOnly));
                            if (!hasCaptionSpokenToken(tailAfter0)) {
                                loc.lines.resize(1u);
                            }
                        }
                        didMergePrev = true;
                        if (loc.lines.size() == 1u || wantFinal) {
                            committedSplit = std::move(loc.lines);
                        } else {
                            finalTrans = trimAscii(loc.lines.back().trans);
                            loc.lines.pop_back();
                            committedSplit = std::move(loc.lines);
                        }
                    } else if (loc.lines.size() >= 2u) {
                        if (wantFinal) {
                            committedSplit = std::move(loc.lines);
                        } else {
                            finalTrans = trimAscii(loc.lines.back().trans);
                            loc.lines.pop_back();
                            committedSplit = std::move(loc.lines);
                        }
                    } else {
                        finalTrans = trimAscii(loc.lines[0].trans);
                    }
                }
            } else if (isSameLanguageCaptionSentinel(rawResult)) {
                isSameLang = true;
            } else {
                finalTrans = cleanTranslatedCaptionOutput(rawResult, /*streamingPartial=*/false);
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
            finalTrans = isSameLang ? std::string{} : cleanTranslatedCaptionOutput(rawResult, /*streamingPartial=*/false);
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
                    logWarn("LiveCaption [Translate] retry still echoed source language on seg=" +
                            std::to_string(entry.job.segId) + " — suppressing untranslated echo");
                    finalTrans.clear();
                    suppressedEcho = true;
                    resp.ok = true;
                    resp.error.clear();
                }
            }
        }

        if (!committedSplit.empty()) {
            bool stillCurrent = false, effFinal = false;
            finalizeAndReleaseSlot(false, {}, stillCurrent, effFinal);
            if (!stillCurrent) continue;
            const uint64_t elapsedMs = platform::monotonicMs() - t0;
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
                        if (!joined.empty()) joined.push_back(' ');
                        joined += c.trans;
                    }
                }
                cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, joined, effFinal, {});
            }
            continue;
        }

        if (isHoldNoop) {
            bool stillCurrent = false, effFinal = false;
            finalizeAndReleaseSlot(false, {}, stillCurrent, effFinal);
            if (stillCurrent) {
                const uint64_t elapsedMs = platform::monotonicMs() - t0;
                logInfo("LiveCaption [Translate " + activeModel + "] seg=" + std::to_string(entry.job.segId) +
                        (effFinal ? " (final-hold)" : " (live-hold)") +
                        " latency=" + std::to_string(elapsedMs) + "ms" +
                        (resp.usageSummary.empty() ? "" : (" (" + resp.usageSummary + ")")));
                if (effFinal && cbs.onFinished) {
                    cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, prevTransForDelta, true, {});
                }
            }
            continue;
        }

        const bool okDone = resp.ok && (isSameLang || suppressedEcho || !finalTrans.empty());
        bool stillCurrent = false;
        bool effFinal = false;
        finalizeAndReleaseSlot(okDone && !suppressedEcho, finalTrans, stillCurrent, effFinal);

        if (!stillCurrent) continue;

        const uint64_t elapsedMs = platform::monotonicMs() - t0;
        if (okDone) {
            logInfo("LiveCaption [Translate " + activeModel + "] seg=" + std::to_string(entry.job.segId) +
                    (effFinal ? " (final)" : " (live)") +
                    (isSameLang ? " [same-lang]" : "") +
                    " latency=" + std::to_string(elapsedMs) + "ms" +
                    (resp.usageSummary.empty() ? "" : (" (" + resp.usageSummary + ")")));
            if (cbs.onFinished) {
                cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, finalTrans, effFinal, {});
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
    }
}

} // namespace hoverdict
