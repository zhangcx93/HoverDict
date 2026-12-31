#include "ai/ai_internal.h"
#include "ai/http_client.h"
#include "common/cancel_signal.h"
#include "common/log.h"
#include "platform/platform.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace hoverdict {
namespace ai_detail {

namespace {

bool isHedgeTransientFailure(const HttpResponse& resp, const std::atomic<bool>* cancelFlag) {
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return false;
    if (resp.error == "Cancelled") return false;
    if (resp.statusCode == 0) return true;
    return resp.statusCode == 429 || resp.statusCode == 500 ||
           resp.statusCode == 502 || resp.statusCode == 503 || resp.statusCode == 504;
}

bool sleepInterruptibleHedgeMs(int ms, const std::atomic<bool>* cancelFlag) {
    if (ms <= 0) return !(cancelFlag && cancelFlag->load(std::memory_order_acquire));
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return false;
    if (!cancelFlag) {
        platform::sleepMs(static_cast<uint32_t>(ms));
        return true;
    }
    std::mutex mu;
    std::condition_variable cv;
    bool cancelled = false;
    ScopedCancelWatch watch(cancelFlag, [&]() {
        {
            std::lock_guard<std::mutex> lk(mu);
            cancelled = true;
        }
        cv.notify_all();
    });
    std::unique_lock<std::mutex> lk(mu);
    cv.wait_for(lk, std::chrono::milliseconds(ms), [&]() {
        return cancelled || cancelFlag->load(std::memory_order_acquire);
    });
    return !cancelled && !cancelFlag->load(std::memory_order_acquire);
}

// Tracks per-(endpoint|model|modality) TTFB percentiles and a token bucket to launch
// adaptive hedged backup requests on heavy-tailed cloud stalls without killing Attempt 1.
class AdaptiveHedgeTracker {
public:
    static AdaptiveHedgeTracker& instance() {
        static AdaptiveHedgeTracker s;
        return s;
    }

    void reset() {
        std::lock_guard<std::mutex> lk(mu_);
        buckets_.clear();
    }

    void recordSuccess(const std::string& key, int elapsedMs) {
        std::lock_guard<std::mutex> lk(mu_);
        if (buckets_.size() >= 32 && buckets_.find(key) == buckets_.end()) buckets_.clear();
        auto& b = buckets_[key];
        b.samples[b.next] = std::clamp(elapsedMs, 50, 20000);
        b.next = (b.next + 1) % kWindow;
        if (b.count < kWindow) ++b.count;
        b.tokens = std::min(kMaxTokens, b.tokens + kRefillPerSuccess);
    }

    bool hasToken(const std::string& key) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = buckets_.find(key);
        return (it == buckets_.end()) ? true : (it->second.tokens >= 1.0);
    }

    bool tryConsumeToken(const std::string& key) {
        std::lock_guard<std::mutex> lk(mu_);
        if (buckets_.size() >= 32 && buckets_.find(key) == buckets_.end()) buckets_.clear();
        auto& b = buckets_[key];
        if (b.tokens < 1.0) return false;
        b.tokens -= 1.0;
        return true;
    }

    int computeDelayMs(const std::string& key, bool isVision, bool isSlowReasoning,
                       bool isStream, bool isLocalTest, int budgetMs) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = buckets_.find(key);
        const int count = (it != buckets_.end()) ? it->second.count : 0;
        int p50 = 0, p90 = 0;
        if (count >= 4) {
            int tmp[kWindow];
            for (int i = 0; i < count; ++i) tmp[i] = it->second.samples[i];
            std::sort(tmp, tmp + count);
            p50 = tmp[(count - 1) / 2];
            p90 = tmp[((count - 1) * 9) / 10];
        }
        if (isLocalTest) {
            int delay = (count >= 4)
                ? std::max(p90 + 120, (p50 * 7) / 4)
                : std::min(1500, (budgetMs * 30) / 100);
            int maxAllowed = std::max(250, std::min(budgetMs - 1500, (budgetMs * 45) / 100));
            return std::clamp(delay, 250, maxAllowed);
        }
        const bool provenFastStream = isStream && !isSlowReasoning && !isVision && count >= 4 && p90 > 0 && p90 <= 900;
        const int floorMs = isSlowReasoning
            ? (isStream ? 4500 : 5500)
            : (provenFastStream ? 1850 : (isStream ? 3400 : (isVision ? 2800 : 2200)));
        const int ceilMs  = isSlowReasoning ? 9500 : (isVision ? 6000 : 5500);
        const int coldMs  = isSlowReasoning
            ? (isStream ? 6500 : 8000)
            : (isVision ? (isStream ? 3800 : 4600) : (isStream ? 3600 : 4000));
        int delay = (count >= 4) ? std::max(p90 + 350, (p50 * 7) / 4) : coldMs;
        const int maxAllowed = std::max(floorMs, std::min(ceilMs, std::min(budgetMs - 1500, (budgetMs * 65) / 100)));
        return std::clamp(delay, floorMs, maxAllowed);
    }

private:
    static constexpr int kWindow = 20;
    static constexpr double kMaxTokens = 4.0;
    static constexpr double kRefillPerSuccess = 0.50;

    struct Bucket {
        int samples[kWindow]{};
        int count = 0;
        int next = 0;
        double tokens = 3.0;
    };

    std::mutex mu_;
    std::unordered_map<std::string, Bucket> buckets_;
};

std::string makeBucketKey(const HedgeCallParams& p, bool isStream) {
    return p.capKey + (p.hasImage ? "|v" : (p.hasAudio ? "|a" : "|t")) + (isStream ? "|s" : "|n");
}

struct JoinThreadsGuard {
    std::thread* t0 = nullptr;
    std::thread* t1 = nullptr;
    ~JoinThreadsGuard() {
        if (t0 && t0->joinable()) t0->join();
        if (t1 && t1->joinable()) t1->join();
    }
};

} // namespace

HttpResponse runHedgedPostRequest(const HedgeCallParams& p) {
    struct PostRaceState {
        std::mutex mu;
        std::condition_variable cv;
        std::atomic<bool> cancel[2]{ { false }, { false } };
        bool cancelled = false;
        bool started[2]{ false, false };
        bool done[2]{ false, false };
        uint64_t startMs[2]{ 0, 0 };
        int elapsedMs[2]{ 0, 0 };
        HttpResponse resp[2];
    };

    const std::string hedgeKey = makeBucketKey(p, false);
    auto remMs = [&]() -> int {
        uint64_t now = platform::monotonicMs();
        return (now < p.overallDeadline) ? static_cast<int>(p.overallDeadline - now) : 0;
    };
    const int initRem = remMs();
    const int hedgeDelayMs = AdaptiveHedgeTracker::instance().computeDelayMs(
        hedgeKey, p.hasImage, p.isSlowReasoning, false, p.isLocal, initRem);
    bool specHedgeExhausted = !AdaptiveHedgeTracker::instance().hasToken(hedgeKey);

    // Direct calling-thread fast path when speculative concurrent hedging cannot fire:
    // 0 child std::threads spawned and 0 timer wakeups.
    if (specHedgeExhausted || initRem < hedgeDelayMs + 1500) {
        if (p.cancelFlag && p.cancelFlag->load(std::memory_order_acquire)) {
            HttpResponse cancelled;
            cancelled.error = "Cancelled";
            return cancelled;
        }
        const uint64_t t0Ms = platform::monotonicMs();
        HttpResponse resp0 = httpPostJson(p.targetUrl, p.bodyStr, p.bearerTok, std::max(500, initRem),
                                          p.cancelFlag, p.extraHdrs, false);
        const int dur0 = static_cast<int>(platform::monotonicMs() - t0Ms);
        if (resp0.ok()) {
            AdaptiveHedgeTracker::instance().recordSuccess(hedgeKey, dur0);
            return resp0;
        }
        if (p.cancelFlag && p.cancelFlag->load(std::memory_order_acquire)) {
            HttpResponse cancelled;
            cancelled.error = "Cancelled";
            return cancelled;
        }
        if (!isHedgeTransientFailure(resp0, p.cancelFlag) || remMs() < 2000) {
            return resp0;
        }
        const int sc = resp0.statusCode;
        logInfo("AI transient failure (" + (sc > 0 ? ("HTTP " + std::to_string(sc)) : resp0.error) + "); retrying once...");
        if (sc > 0 && !sleepInterruptibleHedgeMs(280, p.cancelFlag)) {
            HttpResponse cancelled;
            cancelled.error = "Cancelled";
            return cancelled;
        }
        const int rem1 = remMs();
        if (rem1 < 1500) {
            return resp0;
        }
        const uint64_t t1Ms = platform::monotonicMs();
        HttpResponse resp1 = httpPostJson(p.targetUrl, p.bodyStr, p.bearerTok, std::max(500, rem1),
                                          p.cancelFlag, p.extraHdrs, false);
        const int dur1 = static_cast<int>(platform::monotonicMs() - t1Ms);
        if (resp1.ok()) {
            AdaptiveHedgeTracker::instance().recordSuccess(hedgeKey, dur1);
            return resp1;
        }
        if (p.cancelFlag && p.cancelFlag->load(std::memory_order_acquire)) {
            HttpResponse cancelled;
            cancelled.error = "Cancelled";
            return cancelled;
        }
        return (resp1.statusCode > 0 || resp0.error == "Cancelled") ? std::move(resp1) : std::move(resp0);
    }

    auto st = std::make_shared<PostRaceState>();
    std::thread t0, t1;
    JoinThreadsGuard joinGuard{ &t0, &t1 };
    ScopedCancelWatch cancelWatch(p.cancelFlag, [st]() {
        signalCancel(st->cancel[0]);
        signalCancel(st->cancel[1]);
        {
            std::lock_guard<std::mutex> lk(st->mu);
            st->cancelled = true;
        }
        st->cv.notify_all();
    });

    auto launch = [&](int idx, bool isolated, int timeoutMs) {
        {
            std::lock_guard<std::mutex> lk(st->mu);
            st->started[idx] = true;
            st->startMs[idx] = platform::monotonicMs();
        }
        std::thread& th = (idx == 0) ? t0 : t1;
        th = std::thread([st, idx, isolated, timeoutMs, &p]() {
            HttpResponse r = httpPostJson(p.targetUrl, p.bodyStr, p.bearerTok, std::max(500, timeoutMs),
                                          &st->cancel[idx], p.extraHdrs, isolated);
            const int dur = static_cast<int>(platform::monotonicMs() - st->startMs[idx]);
            {
                std::lock_guard<std::mutex> lk(st->mu);
                st->resp[idx] = std::move(r);
                st->elapsedMs[idx] = dur;
                st->done[idx] = true;
            }
            st->cv.notify_all();
        });
    };

    const uint64_t raceStart = platform::monotonicMs();
    const auto raceStartTp = std::chrono::steady_clock::now();
    const auto hedgeDeadlineTp = raceStartTp + std::chrono::milliseconds(hedgeDelayMs);
    launch(0, false, initRem);

    int chosen = -1;
    bool hedged = false;
    while (chosen < 0) {
        if (p.cancelFlag && p.cancelFlag->load(std::memory_order_acquire)) {
            signalCancel(st->cancel[0]);
            signalCancel(st->cancel[1]);
            cancelWatch.reset();
            HttpResponse cancelled;
            cancelled.error = "Cancelled";
            return cancelled;
        }
        std::unique_lock<std::mutex> lk(st->mu);
        auto wakePred = [&]() {
            return st->cancelled ||
                   (!st->started[1] && st->done[0]) ||
                   (st->done[0] && st->resp[0].ok()) ||
                   (st->started[1] && st->done[1] && st->resp[1].ok()) ||
                   (st->done[0] && st->started[1] && st->done[1]) ||
                   (p.cancelFlag && p.cancelFlag->load(std::memory_order_acquire));
        };
        const bool waitingToLaunchHedge =
            !specHedgeExhausted && !st->started[1] && !st->done[0] && remMs() >= 1500;
        if (waitingToLaunchHedge) {
            st->cv.wait_until(lk, hedgeDeadlineTp, wakePred);
        } else {
            st->cv.wait(lk, wakePred);
        }
        if (st->cancelled || (p.cancelFlag && p.cancelFlag->load(std::memory_order_acquire))) {
            lk.unlock();
            signalCancel(st->cancel[0]);
            signalCancel(st->cancel[1]);
            cancelWatch.reset();
            HttpResponse cancelled;
            cancelled.error = "Cancelled";
            return cancelled;
        }

        const bool d0 = st->done[0];
        const bool d1 = st->started[1] && st->done[1];
        if (d0 && st->resp[0].ok()) { chosen = 0; break; }
        if (d1 && st->resp[1].ok()) { chosen = 1; break; }

        if (d0 && !st->started[1]) {
            if (!isHedgeTransientFailure(st->resp[0], p.cancelFlag) || remMs() < 2000) {
                chosen = 0;
                break;
            }
            const int sc = st->resp[0].statusCode;
            const std::string err = st->resp[0].error;
            lk.unlock();
            logInfo("AI transient failure (" + (sc > 0 ? ("HTTP " + std::to_string(sc)) : err) + "); retrying once...");
            if (sc > 0 && !sleepInterruptibleHedgeMs(280, p.cancelFlag)) {
                signalCancel(st->cancel[0]);
                signalCancel(st->cancel[1]);
                cancelWatch.reset();
                HttpResponse cancelled;
                cancelled.error = "Cancelled";
                return cancelled;
            }
            if (int r = remMs(); r >= 1500) {
                launch(1, false, r);
                continue;
            }
            chosen = 0;
            break;
        }

        if (d0 && d1) {
            chosen = (st->resp[1].statusCode > 0 || st->resp[0].error == "Cancelled") ? 1 : 0;
            break;
        }

        const auto nowTp = std::chrono::steady_clock::now();
        if (!specHedgeExhausted && !d0 && !st->started[1] && nowTp >= hedgeDeadlineTp) {
            const int r = remMs();
            if (r >= 1500 && AdaptiveHedgeTracker::instance().tryConsumeToken(hedgeKey)) {
                hedged = true;
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(nowTp - raceStartTp).count();
                lk.unlock();
                logInfo("AI TTFB hedge launched after " + std::to_string(elapsed) +
                        "ms (threshold=" + std::to_string(hedgeDelayMs) + "ms)");
                launch(1, false, r);
            } else {
                specHedgeExhausted = true;
            }
        }
    }

    cancelWatch.reset();
    signalCancel(st->cancel[1 - chosen]);
    if (t0.joinable()) t0.join();
    if (t1.joinable()) t1.join();

    if (st->resp[chosen].ok()) {
        AdaptiveHedgeTracker::instance().recordSuccess(hedgeKey, st->elapsedMs[chosen]);
        if (hedged) {
            const int totalMs = static_cast<int>(platform::monotonicMs() - raceStart);
            logInfo(chosen == 1
                ? ("AI hedge won in " + std::to_string(st->elapsedMs[1]) + "ms (total=" + std::to_string(totalMs) + "ms)")
                : ("AI primary won after hedge in " + std::to_string(st->elapsedMs[0]) + "ms"));
        }
    }
    return std::move(st->resp[chosen]);
}

HedgedStreamResult runHedgedStreamRequest(const HedgeCallParams& p,
                                          CloudConnectorKind kind,
                                          const std::function<void(const std::string&)>& onDelta) {
    struct StreamSlot {
        std::atomic<bool> cancel{ false };
        bool started = false, done = false, emittedAny = false, truncated = false;
        uint64_t startMs = 0;
        int firstByteMs = -1;
        HttpResponse resp;
        std::string accumulated, usageSummary, streamErr, finishReason;
    };
    struct StreamRaceState {
        std::mutex mu;
        std::condition_variable cv;
        bool cancelled = false;
        int winner = -1;
        StreamSlot slots[2];
    };

    HedgedStreamResult out;
    const std::string hedgeKey = makeBucketKey(p, true);
    auto remMs = [&]() -> int {
        uint64_t now = platform::monotonicMs();
        return (now < p.overallDeadline) ? static_cast<int>(p.overallDeadline - now) : 0;
    };
    const int initRem = remMs();
    const int hedgeDelayMs = AdaptiveHedgeTracker::instance().computeDelayMs(
        hedgeKey, p.hasImage, p.isSlowReasoning, true, p.isLocal, initRem);
    bool specHedgeExhausted = !AdaptiveHedgeTracker::instance().hasToken(hedgeKey);

    // Direct calling-thread fast path when speculative concurrent hedging cannot fire:
    // 0 child std::threads spawned and 0 timer wakeups.
    if (specHedgeExhausted || initRem < hedgeDelayMs + 1500) {
        if (p.cancelFlag && p.cancelFlag->load(std::memory_order_acquire)) {
            out.resp.error = "Cancelled";
            out.resp.statusCode = 0;
            return out;
        }
        auto runDirectAttempt = [&](int callTimeoutMs, bool& outReceivedBytes) -> HedgedStreamResult {
            HedgedStreamResult att;
            outReceivedBytes = false;
            const uint64_t startMs = platform::monotonicMs();
            int firstByteMs = -1;
            SseDeltaExtractor extractor(kind);
            auto emitChunk = [&](const std::string& delta) {
                if (delta.empty()) return;
                att.emittedAny = true;
                att.accumulated += delta;
                if (onDelta) onDelta(delta);
            };
            att.resp = httpPostJsonStream(
                p.targetUrl, p.bodyStr, p.bearerTok, std::max(1000, callTimeoutMs),
                [&](const char* data, size_t len) -> bool {
                    if (p.cancelFlag && p.cancelFlag->load(std::memory_order_acquire)) return false;
                    if (len > 0) {
                        if (!outReceivedBytes) {
                            outReceivedBytes = true;
                            firstByteMs = static_cast<int>(platform::monotonicMs() - startMs);
                        }
                        extractor.feed(data, len, emitChunk);
                    }
                    return true;
                },
                p.cancelFlag, p.extraHdrs, false);
            if (att.resp.ok() && !(p.cancelFlag && p.cancelFlag->load(std::memory_order_acquire))) {
                if (firstByteMs < 0) {
                    firstByteMs = static_cast<int>(platform::monotonicMs() - startMs);
                }
                extractor.finish(emitChunk);
                att.usageSummary = extractor.usageSummary();
                att.streamErr = extractor.streamError();
                att.finishReason = extractor.finishReason();
                att.truncated = extractor.truncated();
                AdaptiveHedgeTracker::instance().recordSuccess(hedgeKey, firstByteMs);
            }
            return att;
        };

        bool receivedBytes0 = false;
        HedgedStreamResult att0 = runDirectAttempt(initRem, receivedBytes0);
        if (p.cancelFlag && p.cancelFlag->load(std::memory_order_acquire)) {
            out.resp.error = "Cancelled";
            out.resp.statusCode = 0;
            return out;
        }
        if (att0.resp.ok() || receivedBytes0 ||
            !isHedgeTransientFailure(att0.resp, p.cancelFlag) || remMs() < 2000) {
            return att0;
        }
        const int sc = att0.resp.statusCode;
        logInfo("AI stream transient failure (" + (sc > 0 ? ("HTTP " + std::to_string(sc)) : att0.resp.error) + "); retrying once...");
        if (sc > 0 && !sleepInterruptibleHedgeMs(280, p.cancelFlag)) {
            out.resp.error = "Cancelled";
            out.resp.statusCode = 0;
            return out;
        }
        const int rem1 = remMs();
        if (rem1 < 1500) {
            return att0;
        }
        bool receivedBytes1 = false;
        HedgedStreamResult att1 = runDirectAttempt(rem1, receivedBytes1);
        if (p.cancelFlag && p.cancelFlag->load(std::memory_order_acquire)) {
            out.resp.error = "Cancelled";
            out.resp.statusCode = 0;
            return out;
        }
        if (att1.resp.ok() || receivedBytes1 || att1.resp.statusCode > 0 || att0.resp.error == "Cancelled") {
            return att1;
        }
        return att0;
    }

    auto st = std::make_shared<StreamRaceState>();
    std::thread t0, t1;
    JoinThreadsGuard joinGuard{ &t0, &t1 };
    ScopedCancelWatch cancelWatch(p.cancelFlag, [st]() {
        signalCancel(st->slots[0].cancel);
        signalCancel(st->slots[1].cancel);
        {
            std::lock_guard<std::mutex> lk(st->mu);
            st->cancelled = true;
        }
        st->cv.notify_all();
    });

    auto launch = [&](int idx, bool isolated, int callTimeoutMs) {
        {
            std::lock_guard<std::mutex> lk(st->mu);
            st->slots[idx].started = true;
            st->slots[idx].startMs = platform::monotonicMs();
        }
        std::thread& th = (idx == 0) ? t0 : t1;
        th = std::thread([st, idx, isolated, callTimeoutMs, kind, &p, &onDelta]() {
            auto& sl = st->slots[idx];
            SseDeltaExtractor extractor(kind);
            auto emitChunk = [&](const std::string& delta) {
                if (delta.empty()) return;
                sl.emittedAny = true;
                sl.accumulated += delta;
                if (onDelta) onDelta(delta);
            };
            bool won = false;
            HttpResponse r = httpPostJsonStream(
                p.targetUrl, p.bodyStr, p.bearerTok, std::max(1000, callTimeoutMs),
                [&](const char* data, size_t len) -> bool {
                    if (sl.cancel.load(std::memory_order_acquire)) return false;
                    if (!won && len > 0) {
                        bool signalOther = false;
                        {
                            std::lock_guard<std::mutex> lk(st->mu);
                            if (sl.cancel.load(std::memory_order_acquire)) return false;
                            if (st->winner == -1) {
                                st->winner = idx;
                                sl.firstByteMs = static_cast<int>(platform::monotonicMs() - sl.startMs);
                                won = true;
                                signalOther = true;
                                st->cv.notify_all();
                            } else if (st->winner != idx) {
                                return false;
                            } else {
                                won = true;
                            }
                        }
                        if (signalOther) signalCancel(st->slots[1 - idx].cancel);
                    }
                    if (won) extractor.feed(data, len, emitChunk);
                    return true;
                },
                &sl.cancel, p.extraHdrs, isolated);
            if (r.ok()) {
                if (!won) {
                    bool signalOther = false;
                    {
                        std::lock_guard<std::mutex> lk(st->mu);
                        if (!sl.cancel.load(std::memory_order_acquire) && st->winner == -1) {
                            st->winner = idx;
                            sl.firstByteMs = static_cast<int>(platform::monotonicMs() - sl.startMs);
                            won = true;
                            signalOther = true;
                        }
                    }
                    if (signalOther) signalCancel(st->slots[1 - idx].cancel);
                }
                if (won) {
                    extractor.finish(emitChunk);
                    sl.usageSummary = extractor.usageSummary();
                    sl.streamErr = extractor.streamError();
                    sl.finishReason = extractor.finishReason();
                    sl.truncated = extractor.truncated();
                }
            }
            {
                std::lock_guard<std::mutex> lk(st->mu);
                sl.resp = std::move(r);
                sl.done = true;
            }
            st->cv.notify_all();
        });
    };

    const uint64_t raceStart = platform::monotonicMs();
    const auto raceStartTp = std::chrono::steady_clock::now();
    const auto hedgeDeadlineTp = raceStartTp + std::chrono::milliseconds(hedgeDelayMs);
    launch(0, false, initRem);

    int chosen = -1;
    bool hedged = false;
    while (chosen < 0) {
        if (p.cancelFlag && p.cancelFlag->load(std::memory_order_acquire)) {
            signalCancel(st->slots[0].cancel);
            signalCancel(st->slots[1].cancel);
            cancelWatch.reset();
            out.resp.error = "Cancelled";
            out.resp.statusCode = 0;
            return out;
        }
        std::unique_lock<std::mutex> lk(st->mu);
        auto wakePred = [&]() {
            return st->cancelled ||
                   (st->winner >= 0 && st->slots[st->winner].done) ||
                   (st->winner == -1 && !st->slots[1].started && st->slots[0].done) ||
                   (st->winner == -1 && st->slots[0].done && st->slots[1].started && st->slots[1].done) ||
                   (p.cancelFlag && p.cancelFlag->load(std::memory_order_acquire));
        };
        const bool waitingToLaunchHedge =
            !specHedgeExhausted && !st->slots[1].started && st->winner < 0 &&
            !st->slots[0].done && remMs() >= 1500;
        if (waitingToLaunchHedge) {
            st->cv.wait_until(lk, hedgeDeadlineTp, wakePred);
        } else {
            st->cv.wait(lk, wakePred);
        }
        if (st->cancelled || (p.cancelFlag && p.cancelFlag->load(std::memory_order_acquire))) {
            lk.unlock();
            signalCancel(st->slots[0].cancel);
            signalCancel(st->slots[1].cancel);
            cancelWatch.reset();
            out.resp.error = "Cancelled";
            out.resp.statusCode = 0;
            return out;
        }
        if (st->winner >= 0) {
            if (st->slots[st->winner].done) { chosen = st->winner; break; }
            continue;
        }

        const bool d0 = st->slots[0].done;
        const bool d1 = st->slots[1].started && st->slots[1].done;
        if (d0 && !st->slots[1].started) {
            if (!isHedgeTransientFailure(st->slots[0].resp, p.cancelFlag) || remMs() < 2000) {
                chosen = 0;
                break;
            }
            const int sc = st->slots[0].resp.statusCode;
            const std::string err = st->slots[0].resp.error;
            lk.unlock();
            logInfo("AI stream transient failure (" + (sc > 0 ? ("HTTP " + std::to_string(sc)) : err) + "); retrying once...");
            if (sc > 0 && !sleepInterruptibleHedgeMs(280, p.cancelFlag)) {
                signalCancel(st->slots[0].cancel);
                signalCancel(st->slots[1].cancel);
                cancelWatch.reset();
                out.resp.error = "Cancelled";
                out.resp.statusCode = 0;
                return out;
            }
            if (int rem = remMs(); rem >= 1500) {
                launch(1, true, rem);
                continue;
            }
            chosen = 0;
            break;
        }

        if (d0 && d1) {
            chosen = (st->slots[1].resp.statusCode > 0 || st->slots[0].resp.error == "Cancelled") ? 1 : 0;
            break;
        }

        const auto nowTp = std::chrono::steady_clock::now();
        if (!specHedgeExhausted && !d0 && !st->slots[1].started && st->winner < 0 && nowTp >= hedgeDeadlineTp) {
            const int rem = remMs();
            if (rem >= 1500 && AdaptiveHedgeTracker::instance().tryConsumeToken(hedgeKey)) {
                hedged = true;
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(nowTp - raceStartTp).count();
                lk.unlock();
                logInfo("AI stream TTFB hedge launched after " + std::to_string(elapsed) +
                        "ms (threshold=" + std::to_string(hedgeDelayMs) + "ms)");
                launch(1, true, rem);
            } else {
                specHedgeExhausted = true;
            }
        }
    }

    cancelWatch.reset();
    signalCancel(st->slots[1 - chosen].cancel);
    if (t0.joinable()) t0.join();
    if (t1.joinable()) t1.join();

    auto& win = st->slots[chosen];
    out.resp = std::move(win.resp);
    out.accumulated = std::move(win.accumulated);
    out.usageSummary = std::move(win.usageSummary);
    out.streamErr = std::move(win.streamErr);
    out.finishReason = std::move(win.finishReason);
    out.truncated = win.truncated;
    out.emittedAny = win.emittedAny;
    if (out.resp.ok() && win.firstByteMs >= 0) {
        AdaptiveHedgeTracker::instance().recordSuccess(hedgeKey, win.firstByteMs);
        if (hedged) {
            const int totalMs = static_cast<int>(platform::monotonicMs() - raceStart);
            logInfo(chosen == 1
                ? ("AI stream hedge won in " + std::to_string(win.firstByteMs) + "ms (total=" + std::to_string(totalMs) + "ms)")
                : ("AI stream primary won after hedge in " + std::to_string(win.firstByteMs) + "ms"));
        }
    }
    return out;
}

void resetAdaptiveHedgeStateForTests() {
    AdaptiveHedgeTracker::instance().reset();
}

} // namespace ai_detail
} // namespace hoverdict
