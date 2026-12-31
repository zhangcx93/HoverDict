#include "caption/caption_stage2_coordinator.h"
#include "ai/ai_chat_transport.h"
#include "caption/caption_stage2_adapter.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>

namespace hoverdict {

namespace {

std::string makeCaptionErrorKey(bool isTranslation, CaptionErrorKind kind) {
    return std::string(isTranslation ? "T:" : "A:") + std::to_string(static_cast<int>(kind));
}

} // namespace

bool CaptionErrorState::recordAsr(const std::string& err, bool isUnconfigured) {
    if (err.empty()) return false;
    const std::string key = makeCaptionErrorKey(false, classifyCaptionError(err, isUnconfigured));
    const bool changed = (asrError != err || asrUnconfigured != isUnconfigured);
    asrError = err;
    asrUnconfigured = isUnconfigured;
    return changed && suppressedKey != key;
}

bool CaptionErrorState::recordTranslation(const std::string& err, bool isFinalJob) {
    if (err.empty()) return false;
    const CaptionErrorKind kind = classifyCaptionError(err, false);
    if (!isFinalJob && kind == CaptionErrorKind::NetworkTimeout) {
        if (++transientSpecTimeouts < 2u) return false;
    } else {
        transientSpecTimeouts = 0;
    }
    const std::string key = makeCaptionErrorKey(true, kind);
    const bool changed = (translationError != err);
    translationError = err;
    return changed && suppressedKey != key;
}

bool CaptionErrorState::clearAsr() {
    const bool had = !asrError.empty();
    asrError.clear();
    asrUnconfigured = false;
    if (suppressedKey.rfind("A:", 0) == 0) suppressedKey.clear();
    return had;
}

bool CaptionErrorState::clearTranslation() {
    const bool had = !translationError.empty();
    translationError.clear();
    transientSpecTimeouts = 0;
    if (suppressedKey.rfind("T:", 0) == 0) suppressedKey.clear();
    return had;
}

void CaptionErrorState::clearAll() {
    asrError.clear();
    asrUnconfigured = false;
    translationError.clear();
    suppressedKey.clear();
    transientSpecTimeouts = 0;
}

bool CaptionErrorState::dismissActive(CaptionDisplayMode mode) {
    std::string key;
    if (!asrError.empty()) {
        key = makeCaptionErrorKey(false, classifyCaptionError(asrError, asrUnconfigured));
    } else if (!translationError.empty() && mode != CaptionDisplayMode::OriginalOnly) {
        key = makeCaptionErrorKey(true, classifyCaptionError(translationError, false));
    }
    if (key.empty() || suppressedKey == key) return false;
    suppressedKey = std::move(key);
    return true;
}

void CaptionErrorState::applyToSnapshot(CaptionViewSnapshot& snap, const std::string& defaultListeningStatus) const {
    if (!asrError.empty()) {
        const auto kind = classifyCaptionError(asrError, asrUnconfigured);
        if (suppressedKey != makeCaptionErrorKey(false, kind)) {
            snap.errorMessage = asrError;
            snap.errorKind = kind;
            snap.errorIsTranslation = false;
            snap.isErrorStatus = true;
        } else {
            snap.isErrorStatus = false;
            snap.statusText = defaultListeningStatus;
        }
    } else if (!translationError.empty() && snap.displayMode != CaptionDisplayMode::OriginalOnly) {
        const auto kind = classifyCaptionError(translationError, false);
        if (suppressedKey != makeCaptionErrorKey(true, kind)) {
            snap.errorMessage = translationError;
            snap.errorKind = kind;
            snap.errorIsTranslation = true;
            snap.isErrorStatus = true;
        }
    }
}

uint64_t CaptionSpeculativeGate::computeSegDueMs(const SegState& st) {
    if (st.inFlight || st.firstSeenMs == 0 || st.pendingText.empty() || st.pendingText == st.lastText) return 0;
    if (!st.lastNorm.empty() && normalizeCaptionCompareKey(st.pendingText) == st.lastNorm) return 0;
    // Cloud realtime interims are already stabilized by Stage-1 LocalAgreement (`firstDelayMs = 0`);
    // local llama-server keeps 450ms first-emit debounce to protect local GPU budget.
    const uint64_t firstDelayMs = st.isLocal ? 450ULL : 0ULL;
    const uint64_t cadenceMs = st.isLocal ? 1600ULL : 900ULL;
    const uint64_t dwellMs = st.isLocal ? 0ULL : 400ULL;
    if (st.lastSubmitMs == 0) return st.firstSeenMs + firstDelayMs;
    uint64_t due = st.lastSubmitMs + cadenceMs;
    if (dwellMs > 0 && st.lastCompleteMs > 0) due = std::max(due, st.lastCompleteMs + dwellMs);
    return due;
}

uint64_t CaptionSpeculativeGate::nextPendingDueMs() const {
    uint64_t best = 0;
    for (const auto& kv : stateBySeg_) {
        const uint64_t due = computeSegDueMs(kv.second);
        if (due > 0 && (best == 0 || due < best)) best = due;
    }
    return best;
}

std::vector<uint64_t> CaptionSpeculativeGate::collectDueSegments(uint64_t nowMs) const {
    std::vector<uint64_t> out;
    for (const auto& kv : stateBySeg_) {
        const uint64_t due = computeSegDueMs(kv.second);
        if (due > 0 && nowMs >= due) out.push_back(kv.first);
    }
    std::sort(out.begin(), out.end());
    return out;
}

void CaptionSpeculativeGate::markPending(uint64_t segId, const std::string& text, uint64_t nowMs, bool isLocalEndpoint) {
    if (text.empty()) return;
    auto& st = stateBySeg_[segId];
    if (st.firstSeenMs == 0) st.firstSeenMs = nowMs;
    st.isLocal = isLocalEndpoint;
    st.inFlight = true;
    if (text == st.lastText || (!st.lastNorm.empty() && normalizeCaptionCompareKey(text) == st.lastNorm)) {
        st.pendingText.clear();
    } else {
        st.pendingText = text;
    }
}

void CaptionSpeculativeGate::noteLiveCompleted(uint64_t segId, uint64_t nowMs, bool succeeded) {
    auto it = stateBySeg_.find(segId);
    if (it == stateBySeg_.end()) return;
    it->second.inFlight = false;
    if (succeeded && nowMs > 0) it->second.lastCompleteMs = nowMs;
}

bool CaptionSpeculativeGate::shouldSubmit(uint64_t segId,
                                          const std::string& text,
                                          CaptionDisplayMode /*mode*/,
                                          uint64_t nowMs,
                                          bool isLocalEndpoint,
                                          bool forceImmediate) {
    if (text.empty()) return false;
    auto& st = stateBySeg_[segId];
    st.inFlight = false;
    if (st.lastText == text) {
        st.pendingText.clear();
        return false;
    }
    const std::string norm = normalizeCaptionCompareKey(text);
    if (!forceImmediate && !st.lastNorm.empty() && norm == st.lastNorm) {
        st.pendingText.clear();
        return false;
    }
    st.pendingText = text;
    st.isLocal = isLocalEndpoint;

    if (!forceImmediate) {
        if (st.firstSeenMs == 0) st.firstSeenMs = nowMs;
        if (nowMs < computeSegDueMs(st)) return false;
    } else if (st.firstSeenMs == 0) {
        st.firstSeenMs = nowMs;
    }

    st.lastSubmitMs = nowMs;
    st.lastText = text;
    st.lastNorm = norm;
    st.pendingText.clear();
    if (stateBySeg_.size() > 64) {
        const uint64_t keepFrom = (segId > 32) ? (segId - 32) : 0;
        for (auto it = stateBySeg_.begin(); it != stateBySeg_.end(); ) {
            if (it->first < keepFrom) it = stateBySeg_.erase(it);
            else ++it;
        }
    }
    return true;
}

CaptionTranslateTarget buildCaptionTranslateTarget(const AppConfig& cfg, const ResolvedCaptionRoute& route) {
    CaptionTranslateTarget t;
    t.endpoint = route.translateEndpoint;
    t.model = route.translateModel;
    t.fallbackModel = route.translateFallbackModel;
    t.apiKey = route.translateApiKey;
    t.isDedicatedMt = route.translateIsDedicatedMt;
    const AiProvider prov = cfg.ai.effectiveProvider();
    t.isBuiltinLocal = (prov == AiProvider::BuiltinLocal);
    const bool isLocalProvider = (prov == AiProvider::BuiltinLocal || prov == AiProvider::ExternalLocal);
    t.isLocalServer = isLocalProvider ||
                      ai_detail::isLocalEndpointUrl(route.translateEndpoint) ||
                      (ai_detail::detectCloudConnector(route.translateEndpoint) ==
                       ai_detail::CloudConnectorKind::OllamaNative);
    t.useLocalLinesSchema = isLocalProvider && !route.translateIsDedicatedMt;
    t.targetLanguage = cfg.targetLanguage;
    t.sourceLanguages = cfg.sourceLanguages;
    return t;
}

void processCommittedSplitCallback(uint64_t sessGen,
                                   uint64_t segId,
                                   uint64_t prevMergeSegId,
                                   const std::string& prevMergeOrig,
                                   bool mergePrev,
                                   const std::vector<CaptionCommittedLine>& completed,
                                   const std::string& sentFullOrig,
                                   const std::string& sentTailOrig,
                                   const std::string& liveTrans,
                                   bool liveSameLang,
                                   bool isFinalJob,
                                   const std::string& targetLang,
                                   const std::string& model,
                                   uint64_t splitRev,
                                   uint64_t expectedEpoch,
                                   std::mutex& stateMu,
                                   uint64_t& activeEpochRef,
                                   bool& warmingUpRef,
                                   const AppConfig& cfgRef,
                                   const ResolvedCaptionRoute& routeRef,
                                   CaptionReconciler& reconciler,
                                   CaptionSpeculativeGate& specGate,
                                   std::unordered_set<uint64_t>& mergeRetrySegIds,
                                   CaptionTranslationPool& translationPool,
                                   CaptionContextAccumulator& contextAccumulator,
                                   AppConfig& outCfgSnap,
                                   ResolvedCaptionRoute& outRouteSnap,
                                   std::vector<RealtimeSegmentAction>& outCatchUpActions,
                                   bool& outNotifyUi) {
    outCatchUpActions.clear();
    outNotifyUi = false;
    bool changed = false, foldedIntoPrev = false;
    uint64_t newLiveId = 0;
    std::string newLiveOrig;
    {
        std::lock_guard<std::mutex> lk(stateMu);
        if (expectedEpoch != activeEpochRef) return;
        warmingUpRef = false;
        outCfgSnap = cfgRef;
        outRouteSnap = routeRef;
        std::string rejectReason;
        if (mergePrev && prevMergeSegId != 0) {
            changed = reconciler.applyModelMergePrevAndLive(
                segId, prevMergeSegId, prevMergeOrig, sentFullOrig, completed, liveTrans, liveSameLang,
                isFinalJob, platform::monotonicMs(), newLiveId, newLiveOrig, foldedIntoPrev,
                &rejectReason, splitRev);
            if (!changed) {
                logWarn("LiveCaption [MergePrev] rejected seg=" + std::to_string(segId) +
                        " -> prev=" + std::to_string(prevMergeSegId) + (isFinalJob ? " (final)" : " (live)") +
                        " reason=" + rejectReason);
            }
        }
        if (!changed && !mergePrev) {
            changed = reconciler.applyModelCommittedSplitAndLive(
                segId, completed, liveTrans, liveSameLang, isFinalJob,
                platform::monotonicMs(), newLiveId, newLiveOrig, &rejectReason, splitRev);
            if (!changed) {
                logWarn("LiveCaption [Split] rejected seg=" + std::to_string(segId) +
                        (isFinalJob ? " (final)" : " (live)") + " reason=" + rejectReason);
            }
        }
        if (!changed) {
            auto joinNonEmpty = [](const std::vector<CaptionCommittedLine>& lines, size_t startIdx,
                                   const std::string& tail, bool skipTail) {
                std::string out;
                auto add = [&](const std::string& s) {
                    if (s.empty()) return;
                    if (!out.empty() && !isUnspacedCjkUtf8(s)) out.push_back(' ');
                    out += s;
                };
                for (size_t k = startIdx; k < lines.size(); ++k) add(lines[k].trans);
                if (!skipTail) add(tail);
                return out;
            };
            const uint64_t nowMs = platform::monotonicMs();
            if (!mergePrev) {
                const std::string fallbackTrans = joinNonEmpty(completed, 0, liveTrans, liveSameLang);
                if (!fallbackTrans.empty()) {
                    changed = reconciler.updateSegmentTranslation(
                        segId, fallbackTrans, isFinalJob, nowMs, /*allowShorterReplacement=*/isFinalJob, false, splitRev);
                    if (changed && !isFinalJob) { newLiveId = segId; newLiveOrig = reconciler.segmentOriginal(segId); }
                }
                if (!changed && isFinalJob) { reconciler.markSegmentTranslationDone(segId); changed = true; }
            } else if (isFinalJob) {
                const std::string curOrig = reconciler.segmentOriginal(segId);
                if (!curOrig.empty() && mergeRetrySegIds.insert(segId).second) {
                    if (mergeRetrySegIds.size() > 64u) mergeRetrySegIds.clear();
                    outCatchUpActions.push_back(RealtimeSegmentAction{
                        segId, curOrig, reconciler.buildPriorDialogueContext(segId), {},
                        /*isFinal=*/true, false, false, /*suppressMergePrev=*/true
                    });
                } else {
                    reconciler.markSegmentTranslationDone(segId);
                    changed = true;
                }
            } else {
                const std::string liveTailOnly = joinNonEmpty(completed, 1, liveTrans, liveSameLang);
                if (!liveTailOnly.empty()) {
                    changed = reconciler.updateSegmentTranslation(
                        segId, liveTailOnly, false, nowMs, false, false, splitRev);
                    if (changed) { newLiveId = segId; newLiveOrig = reconciler.segmentOriginal(segId); }
                }
            }
        }
        if (newLiveId != segId || (changed && mergePrev && prevMergeSegId != 0 && !foldedIntoPrev)) {
            specGate.erase(segId);
        } else if (changed && !mergePrev && !isFinalJob && newLiveId == segId) {
            specGate.noteLiveCompleted(segId, platform::monotonicMs(), true);
        }
        if (foldedIntoPrev && prevMergeSegId != 0) specGate.erase(prevMergeSegId);

        if (changed && newLiveId != 0 && !foldedIntoPrev && !newLiveOrig.empty()) {
            if (isFinalJob) {
                outCatchUpActions.push_back(RealtimeSegmentAction{
                    newLiveId, newLiveOrig, reconciler.buildPriorDialogueContext(newLiveId), {},
                    /*isFinal=*/true, false, false, /*suppressMergePrev=*/true
                });
            } else if (newLiveId != segId &&
                       (normalizeCaptionCompareKey(newLiveOrig) != normalizeCaptionCompareKey(sentTailOrig) ||
                        (liveTrans.empty() && !liveSameLang))) {
                outCatchUpActions.push_back(RealtimeSegmentAction{
                    newLiveId, newLiveOrig, reconciler.buildPriorDialogueContext(newLiveId),
                    liveSameLang ? std::string{} : liveTrans, /*isFinal=*/false, false, /*forceSpeculative=*/true
                });
            }
        }
    }
    if (changed) {
        const bool heldLiveInPlace = (!mergePrev && !isFinalJob && newLiveId == segId);
        if (newLiveId != segId && !isFinalJob) {
            // Unconditionally retire queued speculative revisions on `segId` (`maxRev = 0`, `markFinal = false`)
            // so worker slots are freed immediately without blocking live jobs if `rollbackOpenTurn` re-opens `segId`.
            translationPool.cancelSegment(sessGen, segId, /*markFinal=*/false, /*maxRev=*/0);
        } else if (mergePrev && prevMergeSegId != 0 && !foldedIntoPrev) {
            translationPool.cancelSegment(sessGen, segId, /*markFinal=*/false, splitRev);
        }
        if (heldLiveInPlace) {
            std::string heldTrans;
            auto addHeld = [&](const std::string& s) {
                if (s.empty()) return;
                if (!heldTrans.empty() && !isUnspacedCjkUtf8(s)) heldTrans.push_back(' ');
                heldTrans += s;
            };
            for (const auto& c : completed) addHeld(c.trans);
            if (!liveSameLang) addHeld(liveTrans);
            if (!sentFullOrig.empty() && !heldTrans.empty()) {
                translationPool.seedSegmentCache(sessGen, segId, sentFullOrig, targetLang, model,
                                                 heldTrans, /*fromHeldMultiLine=*/true, splitRev);
            }
        } else if (foldedIntoPrev && newLiveId != 0 && !completed.empty() && !completed[0].trans.empty()) {
            translationPool.cancelSegment(sessGen, newLiveId, /*markFinal=*/false, splitRev);
            translationPool.seedSegmentCache(sessGen, newLiveId, prevMergeOrig + " " + sentFullOrig,
                                             targetLang, model, completed[0].trans, false, 0);
        } else if (!isFinalJob && newLiveId != 0 && !sentTailOrig.empty() && !liveTrans.empty() && !liveSameLang) {
            translationPool.seedSegmentCache(sessGen, newLiveId, sentTailOrig, targetLang, model,
                                             liveTrans, false, splitRev);
        }
        if (!heldLiveInPlace) contextAccumulator.notifyFinalizedSegment(sessGen);
        outNotifyUi = true;
    }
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
            if (act.cancelOnly && act.segId != 0) translationPool.cancelSegment(gen, act.segId, act.isFinal);
        }
        {
            std::lock_guard<std::mutex> lk(stateMu);
            for (const auto& act : actions) {
                if (act.cancelOnly) { if (act.segId != 0) specGate.erase(act.segId); continue; }
                if (act.isFinal && act.segId != 0) { reconciler.markSegmentTranslationDone(act.segId); finishedAny = true; }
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
    const bool isLocalTransEndpoint = target.isLocalServer;
    const auto transConn = ai_detail::detectCloudConnector(target.endpoint);
    const bool canStructuredMergePrev =
        (selectCaptionStage2Adapter(target, target.model, /*isFinal=*/true, /*prevMergeSegId=*/1ULL) ==
         CaptionStage2AdapterKind::LocalStructuredLines);
    const bool isCloudLiveDelta = (transConn == ai_detail::CloudConnectorKind::GeminiNative ||
                                   transConn == ai_detail::CloudConnectorKind::Bailian) &&
                                  !target.isDedicatedMt;
    const bool useNativeHistoryTurns = isLocalTransEndpoint &&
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
        if (captionTextAlreadyPureTargetLang(act.original, effTargetLang)) {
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

        const size_t ctxMaxTurns = isLocalTransEndpoint ? 5u : 6u;
        const size_t ctxMaxBytes = isLocalTransEndpoint ? 580u : 760u;
        const uint64_t ctxMaxAgeMs = 45000ULL;
        const bool ctxIncludeTrans = true;

        std::string liveOrigText = act.original;
        std::string rollingCtx;
        std::vector<CaptionCommittedLine> priorPairs;
        uint64_t prevMergeSegId = 0;
        std::string prevMergeOriginal;
        {
            std::lock_guard<std::mutex> lk(stateMu);
            const std::string curSegOrig = reconciler.segmentOriginal(act.segId);
            if (curSegOrig.empty()) {
                specGate.erase(act.segId);
                continue;
            }
            if (!act.isFinal) {
                bool stillStreaming = false;
                for (const auto& s : reconciler.segments()) {
                    if (s.id == act.segId) { stillStreaming = s.streaming && !s.sameLanguage; break; }
                }
                if (!stillStreaming) {
                    specGate.erase(act.segId);
                    continue;
                }
                liveOrigText = curSegOrig;
                if (!act.forceSpeculative && translationPool.isSegmentInFlight(act.segId)) {
                    specGate.markPending(act.segId, liveOrigText, nowMs, isLocalTransEndpoint);
                    continue;
                }
                if (!specGate.shouldSubmit(act.segId, liveOrigText, mode, nowMs,
                                           isLocalTransEndpoint, act.forceSpeculative)) {
                    continue;
                }
            } else {
                liveOrigText = curSegOrig;
                specGate.erase(act.segId);
            }
            if (!reconciler.segments().empty()) {
                if (!act.suppressMergePrev && (isCloudLiveDelta || canStructuredMergePrev)) {
                    reconciler.queryMergePrevCandidate(act.segId, nowMs, 6000ULL, prevMergeSegId, prevMergeOriginal);
                }
                const bool actUsesLocalLines =
                    (selectCaptionStage2Adapter(target, target.model, act.isFinal, prevMergeSegId) ==
                     CaptionStage2AdapterKind::LocalStructuredLines);
                if (useNativeHistoryTurns || actUsesLocalLines) {
                    const uint64_t pairExcludeId = (prevMergeSegId != 0) ? prevMergeSegId : act.segId;
                    priorPairs = reconciler.collectRecentFinalizedPairs(
                        pairExcludeId, actUsesLocalLines ? 2u : 3u, nowMs, 45000ULL);
                } else {
                    const uint64_t ctxExcludeId = (prevMergeSegId != 0) ? prevMergeSegId : act.segId;
                    rollingCtx = reconciler.buildPriorDialogueContext(
                        ctxExcludeId, ctxMaxTurns, ctxMaxBytes, nowMs, ctxMaxAgeMs, ctxIncludeTrans);
                }
            } else {
                const bool actUsesLocalLines =
                    (selectCaptionStage2Adapter(target, target.model, act.isFinal, 0ULL) ==
                     CaptionStage2AdapterKind::LocalStructuredLines);
                if (!actUsesLocalLines) rollingCtx = act.priorContext;
            }
        }
        CaptionTranslateJob job;
        job.segId = act.segId;
        job.sessionGen = gen;
        job.originalText = std::move(liveOrigText);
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

} // namespace hoverdict
