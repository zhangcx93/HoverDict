#include "caption/caption_fallback_pipeline.h"
#include "ai/ai_chat_transport.h"
#include "caption/caption_stream_align.h"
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
                                     bool& outNotifyContext,
                                     const std::string& glossary,
                                     const std::string& targetLanguage) {
    outAsyncTransActions.clear();
    outNotifyContext = false;
    if (!res.ok) {
        if (!extendingExisting) reconciler.discardSegment(segId);
        return;
    }

    ParsedCaptionTurn finalTurn = res.finalTurn;
    if (!glossary.empty() && !finalTurn.original.empty()) {
        finalTurn.original = applyGlossaryAsrTrapRepairs(finalTurn.original, glossary);
    }

    const bool isTwoStageDecoupled = (route.kind == CaptionRouteKind::TwoStageLocalSpeech ||
                                      route.kind == CaptionRouteKind::TwoStageOpenAiCloud);
    const bool alreadyTarget = isTwoStageDecoupled &&
                               dispMode != CaptionDisplayMode::OriginalOnly &&
                               !finalTurn.explicitlyEmpty &&
                               !finalTurn.original.empty() &&
                               captionTextAlreadyPureTargetLang(finalTurn.original, targetLanguage);
    if (alreadyTarget) {
        finalTurn.explicitSameLanguage = true;
    }
    const bool needAsyncTrans = isTwoStageDecoupled &&
                                !alreadyTarget &&
                                dispMode != CaptionDisplayMode::OriginalOnly &&
                                !finalTurn.explicitlyEmpty &&
                                !finalTurn.original.empty() &&
                                !route.translateEndpoint.empty() &&
                                !route.translateModel.empty();
    if (needAsyncTrans) {
        reconciler.upsertSegmentOriginalDraft(segId, isCont, finalTurn.original,
                                              /*stillStreaming=*/true, nowMs);
        outAsyncTransActions.push_back(RealtimeSegmentAction{
            segId, finalTurn.original, reconciler.buildPriorDialogueContext(segId), {}, true
        });
    } else {
        reconciler.finalizeSegment(segId, finalTurn, nowMs, isCont,
                                   /*allowPostHocSplit=*/true,
                                   /*preserveExistingOnSilence=*/extendingExisting);
        outNotifyContext = (!finalTurn.explicitlyEmpty && !finalTurn.original.empty());
    }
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
                isFinalJob, platform::monotonicMs(), newLiveId, newLiveOrig, foldedIntoPrev, &rejectReason);
            if (!changed) {
                logWarn("LiveCaption [MergePrev] rejected seg=" + std::to_string(segId) +
                        " -> prev=" + std::to_string(prevMergeSegId) + (isFinalJob ? " (final)" : " (live)") +
                        " reason=" + rejectReason);
            }
        }
        if (!changed && !mergePrev) {
            changed = reconciler.applyModelCommittedSplitAndLive(
                segId, completed, liveTrans, liveSameLang, isFinalJob,
                platform::monotonicMs(), newLiveId, newLiveOrig, &rejectReason);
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
        }
        if (foldedIntoPrev && prevMergeSegId != 0) specGate.erase(prevMergeSegId);

        if (changed && newLiveId != 0 && !foldedIntoPrev && !newLiveOrig.empty()) {
            if (isFinalJob) {
                outCatchUpActions.push_back(RealtimeSegmentAction{
                    newLiveId, newLiveOrig, reconciler.buildPriorDialogueContext(newLiveId), {},
                    /*isFinal=*/true, false, false, /*suppressMergePrev=*/true
                });
            } else if (newLiveId != segId &&
                       normalizeCaptionCompareKey(newLiveOrig) != normalizeCaptionCompareKey(sentTailOrig)) {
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
                                             targetLang, model, completed[0].trans, false, splitRev);
        } else if (!isFinalJob && newLiveId != 0 && !sentTailOrig.empty() && !liveTrans.empty() && !liveSameLang) {
            translationPool.seedSegmentCache(sessGen, newLiveId, sentTailOrig, targetLang, model,
                                             liveTrans, false, splitRev);
        }
        if (!heldLiveInPlace) contextAccumulator.notifyFinalizedSegment(sessGen);
        outNotifyUi = true;
    }
}

uint64_t CaptionSpeculativeGate::computeSegDueMs(const SegState& st) {
    if (st.firstSeenMs == 0 || st.pendingText.empty() || st.pendingText == st.lastText) return 0;
    const uint64_t firstDelayMs = st.isLocal ? 450ULL : 200ULL;
    const uint64_t cadenceMs = st.isLocal ? 1600ULL : 900ULL;
    return (st.lastSubmitMs == 0) ? (st.firstSeenMs + firstDelayMs) : (st.lastSubmitMs + cadenceMs);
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

bool CaptionSpeculativeGate::shouldSubmit(uint64_t segId,
                                          const std::string& text,
                                          CaptionDisplayMode /*mode*/,
                                          uint64_t nowMs,
                                          bool isLocalEndpoint,
                                          bool forceImmediate) {
    if (text.empty()) return false;
    auto& st = stateBySeg_[segId];
    if (st.lastText == text) {
        st.pendingText.clear();
        return false;
    }
    st.pendingText = text;
    st.isLocal = isLocalEndpoint;

    if (!forceImmediate) {
        if (st.firstSeenMs == 0) {
            st.firstSeenMs = nowMs;
            return false;
        }
        if (nowMs < computeSegDueMs(st)) return false;
    } else if (st.firstSeenMs == 0) {
        st.firstSeenMs = nowMs;
    }

    st.lastSubmitMs = nowMs;
    st.lastText = text;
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
    const bool isGeminiLiveDelta = (ai_detail::detectCloudConnector(target.endpoint) == ai_detail::CloudConnectorKind::GeminiNative) &&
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
                if (!specGate.shouldSubmit(act.segId, liveOrigText, mode, nowMs,
                                           isLocalTransEndpoint, act.forceSpeculative)) {
                    continue;
                }
            } else {
                liveOrigText = curSegOrig;
                specGate.erase(act.segId);
            }
            if (!reconciler.segments().empty()) {
                if (!act.suppressMergePrev && (isGeminiLiveDelta || target.useLocalLinesSchema)) {
                    reconciler.queryMergePrevCandidate(act.segId, nowMs, 6000ULL, prevMergeSegId, prevMergeOriginal);
                }
                if (useNativeHistoryTurns) {
                    const uint64_t pairExcludeId = (prevMergeSegId != 0) ? prevMergeSegId : act.segId;
                    priorPairs = reconciler.collectRecentFinalizedPairs(
                        pairExcludeId, target.useLocalLinesSchema ? 2u : 3u, nowMs, 45000ULL);
                } else if (!target.useLocalLinesSchema) {
                    const uint64_t ctxExcludeId = (prevMergeSegId != 0) ? prevMergeSegId : act.segId;
                    rollingCtx = reconciler.buildPriorDialogueContext(
                        ctxExcludeId, ctxMaxTurns, ctxMaxBytes, nowMs, ctxMaxAgeMs, ctxIncludeTrans);
                }
            } else if (!target.useLocalLinesSchema) {
                rollingCtx = act.priorContext;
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
            bool timedOut = false;
            bool hasIdleDeadline = false;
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
                if (queueCv_.wait_until(qlk, idleDeadline) == std::cv_status::timeout) {
                    timedOut = true;
                }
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
        PreparedCaptionTurn prep;
        {
            ScopedFallbackCbEmit cbScope(this, cbCancel, sess.clearEpoch);
            if (!cbs.withReconciler ||
                !cbs.withReconciler(sess.gen, false, [&](CaptionReconciler& rec) {
                    prep = rec.prepareTurnContext(chunk.isContinuation, platform::monotonicMs(),
                                                  /*allowExtendTail=*/!hadPeerOwningLatest,
                                                  /*allowExtendStreamingTail=*/!hadPeerOwningLatest);
                })) {
                continue;
            }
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
                    // EMA exceeded threshold: clear accumulator so a future slice can never skip a missing middle slice!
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
            if (isCancelledOrStale()) return;
            bool changed = false;
            if (cbs.withReconciler) {
                ScopedFallbackCbEmit cbScope(this, cbCancel, sess.clearEpoch);
                cbs.withReconciler(sess.gen, true, [&](CaptionReconciler& rec) {
                    changed = rec.upsertSegmentOriginalDraft(
                        segId, isCont, draft, dispMode != CaptionDisplayMode::OriginalOnly, platform::monotonicMs());
                });
            }
            if (changed) { emittedFirstVisible = true; if (cbs.notifyUi) cbs.notifyUi(); }
        };
        turnCbs.onStreamingUpdate = [&](const ParsedCaptionTurn& partial) {
            if (isCancelledOrStale()) return;
            const uint64_t now = platform::monotonicMs();
            bool changed = false;
            if (cbs.withReconciler) {
                ScopedFallbackCbEmit cbScope(this, cbCancel, sess.clearEpoch);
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
        const std::atomic<bool>* execCancel = sess.cancelFlag ? sess.cancelFlag.get() : chunkDecodeCancel.get();
        CaptionTurnOutcome res = executeCaptionChunk(
            sess.cfg, sess.route, effectiveChunk, dispMode, prep.rollingContextBlock, prep.asrContinuationPrompt,
            sess.prepareLocalLlm, turnCbs, execCancel,
            prep.activeOriginalPrefix, prep.activeTranslationPrefix,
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
            if (!extendingExisting && isChunkEpochCurrent(chunkGen, chunkEpoch) && cbs.withReconciler) {
                cbs.withReconciler(sess.gen, false, [&](CaptionReconciler& rec) { rec.discardSegment(segId); });
            }
            continue;
        }
        if (cbs.onChunkFinished) {
            ScopedFallbackCbEmit cbScope(this, cbCancel, sess.clearEpoch);
            cbs.onChunkFinished(sess.gen, segId, isCont, extendingExisting, dispMode, sess.cfg, sess.route, res);
        }
    }
}

} // namespace hoverdict
