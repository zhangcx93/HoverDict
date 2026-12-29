#pragma once

#include "common/cancel_signal.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace hoverdict {

// Reusable single-active background download/task slot with observer notifications
// and safe cancellation/join semantics.
template <typename Snapshot>
class AsyncDownloadSlot {
public:
    using Observer = std::function<void(const Snapshot&)>;

    ~AsyncDownloadSlot() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            shuttingDown_ = true;
        }
        cancelAndJoin();
    }

    void setObserver(Observer cb) {
        std::lock_guard<std::mutex> lk(mu_);
        observer_ = std::move(cb);
    }

    uint64_t addObserver(Observer cb) {
        if (!cb) return 0;
        std::lock_guard<std::mutex> lk(mu_);
        uint64_t id = ++nextObserverId_;
        extraObservers_.push_back({ id, std::move(cb) });
        return id;
    }

    void removeObserver(uint64_t id) {
        if (id == 0) return;
        std::lock_guard<std::mutex> lk(mu_);
        for (size_t i = 0; i < extraObservers_.size(); ++i) {
            if (extraObservers_[i].first == id) {
                extraObservers_.erase(extraObservers_.begin() + static_cast<std::ptrdiff_t>(i));
                return;
            }
        }
    }

    Snapshot snapshot() const {
        reapIfIdle();
        std::lock_guard<std::mutex> lk(mu_);
        return state_;
    }

    bool isActive() const {
        reapIfIdle();
        std::lock_guard<std::mutex> lk(mu_);
        return state_.active;
    }

    template <typename InitFn, typename WorkerFn>
    bool start(Observer onUpdate, InitFn&& initState, WorkerFn&& workerFn) {
        reapIfIdle();
        std::thread oldThread;
        uint64_t startEpoch = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (shuttingDown_ || cancellingCount_ > 0 || state_.active) return false;
            startEpoch = cancelEpoch_;
            if (onUpdate) observer_ = std::move(onUpdate);
            if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) {
                oldThread = std::move(worker_);
            }
            cancelFlag_.store(false, std::memory_order_release);
            state_ = Snapshot{};
            state_.active = true;
            initState(state_);
        }
        if (oldThread.joinable()) oldThread.join();
        notify();

        bool abortedBeforeSpawn = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (shuttingDown_ || cancellingCount_ > 0 || cancelEpoch_ != startEpoch ||
                cancelFlag_.load(std::memory_order_acquire)) {
                state_.active = false;
                abortedBeforeSpawn = true;
            } else {
                worker_ = std::thread([this, fn = std::forward<WorkerFn>(workerFn)]() mutable {
                    fn(cancelFlag_);
                });
            }
        }
        if (abortedBeforeSpawn) {
            notify();
            return false;
        }
        return true;
    }

    template <typename MutateFn>
    void update(MutateFn&& mutate, bool emit = true) {
        Snapshot snap;
        std::vector<Observer> cbs;
        {
            std::lock_guard<std::mutex> lk(mu_);
            mutate(state_);
            if (!emit) return;
            snap = state_;
            collectObserversLocked(cbs);
        }
        for (auto& cb : cbs) {
            if (cb) cb(snap);
        }
    }

    void requestCancel() {
        signalCancel(cancelFlag_);
    }

    void cancelAndJoin() {
        signalCancel(cancelFlag_);
        std::thread t;
        {
            std::lock_guard<std::mutex> lk(mu_);
            ++cancellingCount_;
            ++cancelEpoch_;
            cancelFlag_.store(true, std::memory_order_release);
            if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) {
                t = std::move(worker_);
            }
        }
        signalCancel(cancelFlag_);
        if (t.joinable()) t.join();
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (cancellingCount_ > 0) --cancellingCount_;
        }
    }

    void notify() {
        Snapshot snap;
        std::vector<Observer> cbs;
        {
            std::lock_guard<std::mutex> lk(mu_);
            snap = state_;
            collectObserversLocked(cbs);
        }
        for (auto& cb : cbs) {
            if (cb) cb(snap);
        }
    }

private:
    void reapIfIdle() const {
        std::thread doneThread;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!state_.active && worker_.joinable() &&
                worker_.get_id() != std::this_thread::get_id()) {
                doneThread = std::move(worker_);
            }
        }
        if (doneThread.joinable()) doneThread.join();
    }

    void collectObserversLocked(std::vector<Observer>& out) const {
        out.clear();
        out.reserve((observer_ ? 1 : 0) + extraObservers_.size());
        if (observer_) out.push_back(observer_);
        for (const auto& kv : extraObservers_) {
            if (kv.second) out.push_back(kv.second);
        }
    }

    mutable std::mutex mu_;
    Snapshot state_;
    Observer observer_;
    uint64_t nextObserverId_ = 0;
    std::vector<std::pair<uint64_t, Observer>> extraObservers_;
    std::atomic<bool> cancelFlag_{ false };
    bool shuttingDown_ = false;
    uint32_t cancellingCount_ = 0;
    uint64_t cancelEpoch_ = 0;
    mutable std::thread worker_;
};

} // namespace hoverdict
