#include "ai/ai_internal.h"
#include "ai/http_client.h"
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
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return false;
    if (resp.error == "Cancelled") return false;
    if (resp.statusCode == 0) return true;
    return resp.statusCode == 429 || resp.statusCode == 500 ||
           resp.statusCode == 502 || resp.statusCode == 503 || resp.statusCode == 504;
}

bool sleepInterruptibleHedgeMs(int ms, const std::atomic<bool>* cancelFlag) {
    const uint64_t endTick = platform::monotonicMs() + static_cast<uint64_t>(std::max(0, ms));
    while (platform::monotonicMs() < endTick) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return false;
        uint64_t rem = endTick - platform::monotonicMs();
        platform::sleepMs(static_cast<uint32_t>(std::min<uint64_t>(20, rem)));
    }
    return !(cancelFlag && cancelFlag->load(std::memory_order_relaxed));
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
        const int floorMs = isSlowReasoning
            ? (isStream ? 4500 : 5500)
            : (isVision ? (isStream ? 2300 : 2800) : (isStream ? 1700 : 2200));
        const int ceilMs  = isSlowReasoning ? 9500 : (isVision ? 6000 : 4800);
        const int coldMs  = isSlowReasoning
            ? (isStream ? 6500 : 8000)
            : (isVision ? (isStream ? 3400 : 4600) : (isStream ? 2300 : 4000));
        int delay = (count >= 4) ? std::max(p90 + 350, (p50 * 7) / 4) : coldMs;
        const int maxAllowed = std::max(floorMs, std::min(ceilMs, std::min(budgetMs - 2000, (budgetMs * 50) / 100)));
        return std::clamp(delay, floorMs, maxAllowed);
    }

private:
    static constexpr int kWindow = 20;
    static constexpr double kMaxTokens = 4.0;
    static constexpr double kRefillPerSuccess = 0.35;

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
    const int fallbackSplitMs = (initRem >= 5000)
        ? std::min(initRem - 2200, std::max(2500, (initRem * 55) / 100)) : initRem;

    auto st = std::make_shared<PostRaceState>();
    std::thread t0, t1;
    JoinThreadsGuard joinGuard{ &t0, &t1 };

    auto launch = [&](int idx, bool isolated, int timeoutMs) {
        st->started[idx] = true;
        st->startMs[idx] = platform::monotonicMs();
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
    bool specHedgeExhausted = !AdaptiveHedgeTracker::instance().hasToken(hedgeKey);
    bool abortedForSplit = false;
    launch(0, false, specHedgeExhausted ? fallbackSplitMs : initRem);

    int chosen = -1;
    bool hedged = false;
    while (chosen < 0) {
        if (p.cancelFlag && p.cancelFlag->load(std::memory_order_relaxed)) {
            st->cancel[0].store(true, std::memory_order_release);
            st->cancel[1].store(true, std::memory_order_release);
            HttpResponse cancelled;
            cancelled.error = "Cancelled";
            return cancelled;
        }
        std::unique_lock<std::mutex> lk(st->mu);
        st->cv.wait_for(lk, std::chrono::milliseconds(15), [&]() {
            return (!st->started[1] && st->done[0]) ||
                   (st->done[0] && st->resp[0].ok()) ||
                   (st->started[1] && st->done[1] && st->resp[1].ok()) ||
                   (st->done[0] && st->started[1] && st->done[1]) ||
                   (p.cancelFlag && p.cancelFlag->load(std::memory_order_relaxed));
        });
        if (p.cancelFlag && p.cancelFlag->load(std::memory_order_relaxed)) continue;

        const bool d0 = st->done[0];
        const bool d1 = st->started[1] && st->done[1];
        if (d0 && st->resp[0].ok()) { chosen = 0; break; }
        if (d1 && st->resp[1].ok()) { chosen = 1; break; }

        if (d0 && !st->started[1]) {
            const bool retryable = abortedForSplit || isHedgeTransientFailure(st->resp[0], p.cancelFlag);
            if (!retryable || remMs() < 2000) {
                chosen = 0;
                break;
            }
            const int sc = abortedForSplit ? 0 : st->resp[0].statusCode;
            const std::string err = abortedForSplit ? "Receive timed out [phase=server_ttfb]" : st->resp[0].error;
            lk.unlock();
            logInfo("AI transient failure (" + (sc > 0 ? ("HTTP " + std::to_string(sc)) : err) + "); retrying once...");
            if (sc > 0 && !sleepInterruptibleHedgeMs(280, p.cancelFlag)) {
                HttpResponse cancelled;
                cancelled.error = "Cancelled";
                return cancelled;
            }
            if (int r = remMs(); r >= 1500) {
                launch(1, true, r);
                continue;
            }
            chosen = 0;
            break;
        }

        if (d0 && d1) {
            chosen = (st->resp[1].statusCode > 0 || st->resp[0].error == "Cancelled") ? 1 : 0;
            break;
        }

        const uint64_t elapsed = platform::monotonicMs() - raceStart;
        if (!specHedgeExhausted && !d0 && !st->started[1] &&
            elapsed >= static_cast<uint64_t>(hedgeDelayMs) && remMs() >= 1500) {
            if (AdaptiveHedgeTracker::instance().tryConsumeToken(hedgeKey)) {
                hedged = true;
                const int r = remMs();
                lk.unlock();
                logInfo("AI TTFB hedge launched after " + std::to_string(elapsed) +
                        "ms (threshold=" + std::to_string(hedgeDelayMs) + "ms)");
                launch(1, true, r);
            } else {
                specHedgeExhausted = true;
            }
        } else if (specHedgeExhausted && !abortedForSplit && !d0 && !st->started[1] &&
                   elapsed >= static_cast<uint64_t>(fallbackSplitMs) && remMs() >= 2000) {
            abortedForSplit = true;
            st->cancel[0].store(true, std::memory_order_release);
        }
    }

    st->cancel[1 - chosen].store(true, std::memory_order_release);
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
    const int fallbackSplitMs = (initRem >= 5000)
        ? std::min(initRem - 2200, std::max(2500, (initRem * 55) / 100)) : initRem;

    auto st = std::make_shared<StreamRaceState>();
    std::thread t0, t1;
    JoinThreadsGuard joinGuard{ &t0, &t1 };

    auto launch = [&](int idx, bool isolated, int callTimeoutMs) {
        st->slots[idx].started = true;
        st->slots[idx].startMs = platform::monotonicMs();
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
                    if (sl.cancel.load(std::memory_order_relaxed)) return false;
                    if (!won && len > 0) {
                        std::lock_guard<std::mutex> lk(st->mu);
                        if (sl.cancel.load(std::memory_order_relaxed)) return false;
                        if (st->winner == -1) {
                            st->winner = idx;
                            st->slots[1 - idx].cancel.store(true, std::memory_order_release);
                            sl.firstByteMs = static_cast<int>(platform::monotonicMs() - sl.startMs);
                            won = true;
                            st->cv.notify_all();
                        } else if (st->winner != idx) {
                            return false;
                        } else {
                            won = true;
                        }
                    }
                    if (won) extractor.feed(data, len, emitChunk);
                    return true;
                },
                &sl.cancel, p.extraHdrs, isolated);
            if (r.ok()) {
                if (!won) {
                    std::lock_guard<std::mutex> lk(st->mu);
                    if (!sl.cancel.load(std::memory_order_relaxed) && st->winner == -1) {
                        st->winner = idx;
                        st->slots[1 - idx].cancel.store(true, std::memory_order_release);
                        sl.firstByteMs = static_cast<int>(platform::monotonicMs() - sl.startMs);
                        won = true;
                    }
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
    bool specHedgeExhausted = !AdaptiveHedgeTracker::instance().hasToken(hedgeKey);
    bool abortedForSplit = false;
    launch(0, false, specHedgeExhausted ? fallbackSplitMs : initRem);

    int chosen = -1;
    bool hedged = false;
    while (chosen < 0) {
        if (p.cancelFlag && p.cancelFlag->load(std::memory_order_relaxed)) {
            st->slots[0].cancel.store(true, std::memory_order_release);
            st->slots[1].cancel.store(true, std::memory_order_release);
            out.resp.error = "Cancelled";
            out.resp.statusCode = 0;
            return out;
        }
        std::unique_lock<std::mutex> lk(st->mu);
        st->cv.wait_for(lk, std::chrono::milliseconds(15), [&]() {
            return (st->winner >= 0 && st->slots[st->winner].done) ||
                   (st->winner == -1 && !st->slots[1].started && st->slots[0].done) ||
                   (st->winner == -1 && st->slots[0].done && st->slots[1].started && st->slots[1].done) ||
                   (p.cancelFlag && p.cancelFlag->load(std::memory_order_relaxed));
        });
        if (p.cancelFlag && p.cancelFlag->load(std::memory_order_relaxed)) continue;
        if (st->winner >= 0) {
            if (st->slots[st->winner].done) { chosen = st->winner; break; }
            continue;
        }

        const bool d0 = st->slots[0].done;
        const bool d1 = st->slots[1].started && st->slots[1].done;
        if (d0 && !st->slots[1].started) {
            const bool retryable = abortedForSplit || isHedgeTransientFailure(st->slots[0].resp, p.cancelFlag);
            if (!retryable || remMs() < 2000) {
                chosen = 0;
                break;
            }
            const int sc = abortedForSplit ? 0 : st->slots[0].resp.statusCode;
            const std::string err = abortedForSplit ? "Receive timed out [phase=server_ttfb]" : st->slots[0].resp.error;
            lk.unlock();
            logInfo("AI stream transient failure (" + (sc > 0 ? ("HTTP " + std::to_string(sc)) : err) + "); retrying once...");
            if (sc > 0 && !sleepInterruptibleHedgeMs(280, p.cancelFlag)) {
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

        const uint64_t elapsed = platform::monotonicMs() - raceStart;
        if (!specHedgeExhausted && !d0 && !st->slots[1].started &&
            elapsed >= static_cast<uint64_t>(hedgeDelayMs) && remMs() >= 1500) {
            if (AdaptiveHedgeTracker::instance().tryConsumeToken(hedgeKey)) {
                hedged = true;
                const int rem = remMs();
                lk.unlock();
                logInfo("AI stream TTFB hedge launched after " + std::to_string(elapsed) +
                        "ms (threshold=" + std::to_string(hedgeDelayMs) + "ms)");
                launch(1, true, rem);
            } else {
                specHedgeExhausted = true;
            }
        } else if (specHedgeExhausted && !abortedForSplit && !d0 && !st->slots[1].started &&
                   elapsed >= static_cast<uint64_t>(fallbackSplitMs) && remMs() >= 2000) {
            abortedForSplit = true;
            st->slots[0].cancel.store(true, std::memory_order_release);
        }
    }

    st->slots[1 - chosen].cancel.store(true, std::memory_order_release);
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
