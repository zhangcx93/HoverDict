#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

namespace hoverdict {

// Reusable single-active background download/task slot with observer notifications
// and safe cancellation/join semantics.
template <typename Snapshot>
class AsyncDownloadSlot {
public:
    using Observer = std::function<void(const Snapshot&)>;

    ~AsyncDownloadSlot() { cancelAndJoin(); }

    void setObserver(Observer cb) {
        std::lock_guard<std::mutex> lk(mu_);
        observer_ = std::move(cb);
    }

    Snapshot snapshot() const {
        std::lock_guard<std::mutex> lk(mu_);
        return state_;
    }

    bool isActive() const {
        std::lock_guard<std::mutex> lk(mu_);
        return state_.active;
    }

    template <typename InitFn, typename WorkerFn>
    bool start(Observer onUpdate, InitFn&& initState, WorkerFn&& workerFn) {
        std::thread oldThread;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (state_.active) return false;
            if (onUpdate) observer_ = std::move(onUpdate);
            oldThread = std::move(worker_);
            cancelFlag_.store(false, std::memory_order_release);
            state_ = Snapshot{};
            state_.active = true;
            initState(state_);
        }
        if (oldThread.joinable()) oldThread.join();
        notify();

        std::thread t([this, fn = std::forward<WorkerFn>(workerFn)]() mutable {
            fn(cancelFlag_);
        });
        {
            std::lock_guard<std::mutex> lk(mu_);
            worker_ = std::move(t);
        }
        return true;
    }

    template <typename MutateFn>
    void update(MutateFn&& mutate, bool emit = true) {
        Snapshot snap;
        Observer cb;
        {
            std::lock_guard<std::mutex> lk(mu_);
            mutate(state_);
            if (!emit) return;
            snap = state_;
            cb = observer_;
        }
        if (cb) cb(snap);
    }

    void requestCancel() {
        cancelFlag_.store(true, std::memory_order_release);
    }

    void cancelAndJoin() {
        cancelFlag_.store(true, std::memory_order_release);
        std::thread t;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) {
                t = std::move(worker_);
            }
        }
        if (t.joinable()) t.join();
    }

    void notify() {
        Snapshot snap;
        Observer cb;
        {
            std::lock_guard<std::mutex> lk(mu_);
            snap = state_;
            cb = observer_;
        }
        if (cb) cb(snap);
    }

private:
    mutable std::mutex mu_;
    Snapshot state_;
    Observer observer_;
    std::atomic<bool> cancelFlag_{ false };
    std::thread worker_;
};

} // namespace hoverdict
