#pragma once

#include "caption/caption_client.h"
#include "caption/caption_context.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_translator.h"
#include "caption/caption_types.h"
#include "common/types.h"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace hoverdict {

CaptionTranslateTarget buildCaptionTranslateTarget(const AppConfig& cfg, const ResolvedCaptionRoute& route);

// Pure signal + wall-clock pacing gate for live (!isFinal) translation requests (zero content heuristics).
class CaptionSpeculativeGate {
public:
    bool shouldSubmit(uint64_t segId,
                      const std::string& text,
                      CaptionDisplayMode mode,
                      uint64_t nowMs,
                      bool isLocalEndpoint = false,
                      bool forceImmediate = false);

    // Records fresh ASR text while a live call for `segId` is already in-flight (never freezing stale pending jobs
    // or spinning the event-driven wake timer until `noteLiveCompleted` releases the in-flight latch).
    void markPending(uint64_t segId, const std::string& text, uint64_t nowMs, bool isLocalEndpoint = false);
    void noteLiveCompleted(uint64_t segId, uint64_t nowMs, bool succeeded = true);

    uint64_t nextPendingDueMs() const;
    std::vector<uint64_t> collectDueSegments(uint64_t nowMs) const;

    void erase(uint64_t segId) { stateBySeg_.erase(segId); }
    void clear() { stateBySeg_.clear(); }
    size_t trackedCount() const { return stateBySeg_.size(); }

private:
    struct SegState {
        uint64_t firstSeenMs = 0;
        uint64_t lastSubmitMs = 0;
        uint64_t lastCompleteMs = 0;
        std::string lastText;
        std::string lastNorm;
        std::string pendingText;
        bool isLocal = false;
        bool inFlight = false;
    };

    static uint64_t computeSegDueMs(const SegState& st);
    std::unordered_map<uint64_t, SegState> stateBySeg_;
};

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
                                   bool& outNotifyUi);

bool dispatchCaptionTranslationActions(uint64_t gen,
                                       const AppConfig& cfg,
                                       const ResolvedCaptionRoute& route,
                                       CaptionDisplayMode mode,
                                       const std::vector<RealtimeSegmentAction>& actions,
                                       std::mutex& stateMu,
                                       CaptionReconciler& reconciler,
                                       CaptionSpeculativeGate& specGate,
                                       CaptionTranslationPool& translationPool,
                                       CaptionContextAccumulator& contextAccumulator);

} // namespace hoverdict
