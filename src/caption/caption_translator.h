#pragma once

#include "caption/caption_center.h"
#include "caption/caption_text_format.h"
#include "caption/caption_types.h"
#include "common/types.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace hoverdict {

// Joins retired worker threads outside `mu` while guarding against self-join if invoked from a retiring thread.
inline void reapRetiredCaptionThreads(std::mutex& mu, std::vector<std::thread>& retired) {
    std::vector<std::thread> toJoin;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (retired.empty()) return;
        toJoin.swap(retired);
    }
    const auto selfId = std::this_thread::get_id();
    for (auto& t : toJoin) {
        if (!t.joinable()) continue;
        if (t.get_id() == selfId) {
            std::lock_guard<std::mutex> lk(mu);
            retired.push_back(std::move(t));
        } else {
            t.join();
        }
    }
}

struct CaptionTranslateTarget {
    std::string endpoint;
    std::string model;
    std::string fallbackModel;
    std::string apiKey;
    bool isDedicatedMt = false;
    bool isBuiltinLocal = false;
    bool isLocalServer = false; // True on BuiltinLocal, ExternalLocal (including LAN Ollama), or loopback URLs
    std::string targetLanguage;
    std::vector<std::string> sourceLanguages;
};

struct CaptionTranslateJob {
    uint64_t sessionGen = 0;
    CaptionLlmEffect effect;
    CaptionTranslateTarget target;
    std::string sceneContextBlock;

    static CaptionTranslateJob fromSinglePiece(uint64_t sessionGen,
                                               uint64_t pieceId,
                                               const std::string& sourceText,
                                               bool isFinal,
                                               const CaptionTranslateTarget& target,
                                               uint64_t epoch = 1,
                                               uint64_t jobId = 0,
                                               uint64_t sourceRev = 1);
};

struct CaptionTranslateCallbacks {
    using PrepareLocalLlmFn = std::function<bool(const AppConfig& cfg,
                                                 const std::atomic<bool>* cancelFlag,
                                                 std::shared_ptr<void>& outGuard,
                                                 std::string& outError)>;

    PrepareLocalLlmFn prepareLocalLlm;
    std::function<void(uint64_t sessionGen, const CaptionLlmStreamDelta& delta)> onStreamDelta;
    std::function<void(uint64_t sessionGen,
                       const CaptionLlmProposalCompleted& proposal,
                       const std::string& error)> onProposalCompleted;
};

// Non-blocking concurrent streaming Stage-2 TOON / Dedicated-MT worker pool for Live Caption.
// Completely decouples translation from Stage-1 ASR so slow sentences never stall incoming speech,
// runs up to 5 concurrent HTTP/2 SSE TOON calls on cloud endpoints (1 serialized slot on local GPUs),
// prioritizes finalized pieces over speculative interim drafts, and serializes monotonic callback delivery.
class CaptionTranslationPool {
public:
    static constexpr size_t kPoolThreads = 5;

    CaptionTranslationPool();
    ~CaptionTranslationPool();

    CaptionTranslationPool(const CaptionTranslationPool&) = delete;
    CaptionTranslationPool& operator=(const CaptionTranslationPool&) = delete;

    void configure(const AppConfig& cfg, CaptionTranslateCallbacks cbs);

    void submit(CaptionTranslateJob job);
    void promoteToFinal(uint64_t sessionGen, uint64_t pieceId, uint64_t jobId, uint64_t newSourceRev);
    void cancelJob(uint64_t sessionGen, uint64_t pieceId, uint64_t jobId = 0);
    void cancelSegment(uint64_t sessionGen, uint64_t segId) { cancelJob(sessionGen, segId, 0); }

    void resetSession(uint64_t newSessionGen);
    void stopSession(uint64_t newSessionGen);

    void shutdownBlocking();
    void reapRetiredThreads();
    size_t liveWorkerCount() const;
    bool hasUnreapedWorkers() const;
    void setIdleTimeoutMsForTests(uint32_t ms);
    void setForceCloudConcurrencyForTests(bool force);
    void setOnWorkerRetired(std::function<void()> fn);

    bool hasActiveWork() const;

private:
    struct SegSeq {
        uint64_t latest = 0;
        uint64_t applied = 0;
    };
    struct QueuedEntry {
        CaptionTranslateJob job;
        uint64_t seq = 0;
        uint64_t poolEpoch = 0;
    };

    struct InFlightSlot {
        uint64_t segId = 0;
        uint64_t externalJobId = 0;
        uint64_t seq = 0;
        bool isFinal = false;
        std::string targetLang;
        std::string model;
        std::shared_ptr<std::atomic<bool>> cancel;
        std::shared_ptr<std::atomic<bool>> promotedFinal;
        std::shared_ptr<std::atomic<uint64_t>> promotedSourceRev;
    };

    struct WorkerNode {
        std::thread thread;
        std::condition_variable cv;
    };

    void wakeIdleWorkersLocked(size_t count = 1);
    void wakeAllIdleWorkersLocked();
    void resetQueueAndCachesLocked();
    bool isLocalJobLocked(const CaptionTranslateTarget& t) const;
    bool isRunnableEntryLocked(const QueuedEntry& cand, bool localAvail) const;
    int findBestRunnablePendingLocked() const;
    size_t countRunnablePendingLocked() const;
    void scaleWorkersLocked();
    void workerMain(WorkerNode* selfNode);
    bool popNextJob(WorkerNode* selfNode,
                    bool& inOutWasBusy,
                    QueuedEntry& outEntry,
                    std::shared_ptr<std::atomic<bool>>& outCancel,
                    std::shared_ptr<std::atomic<bool>>& outPromotedFinal,
                    std::shared_ptr<std::atomic<uint64_t>>& outPromotedRev);
    std::string resolveEffectiveModelLocked(const std::string& endpoint,
                                            const std::string& requestedModel) const;

    mutable std::mutex mu_;
    std::mutex cbEmitMu_; // Lock order: cbEmitMu_ -> stateMu_ -> mu_
    std::condition_variable retiredCv_;
    std::vector<WorkerNode*> idleWorkers_; // LIFO (MRU) idle stack

    AppConfig cfgSnap_;
    CaptionTranslateCallbacks cbs_;
    uint64_t activeSessionGen_ = 0;
    uint64_t poolEpoch_ = 1;
    uint64_t nextJobSeq_ = 0;
    bool sessionActive_ = false;
    bool exit_ = false;
    uint32_t idleTimeoutMs_ = 12000;
    bool forceCloudConcurrencyForTests_ = false;

    std::deque<QueuedEntry> pending_;
    std::unordered_map<uint64_t, SegSeq> segSeq_;
    std::unordered_map<std::string, std::string> activeModelFallback_;
    std::vector<InFlightSlot> inFlight_;
    size_t activeLocalCount_ = 0;
    size_t liveWorkers_ = 0;
    size_t busyWorkers_ = 0;

    std::vector<std::unique_ptr<WorkerNode>> workers_;
    std::vector<std::thread> retiredWorkers_;
    std::function<void()> onWorkerRetired_;
};

} // namespace hoverdict
