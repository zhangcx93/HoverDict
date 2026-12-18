#pragma once

#include "platform/platform.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

namespace hoverdict {

// Persistent single-thread worker with a coalescing latest-only job slot.
template <typename Job>
class LatestSlotWorker {
public:
    ~LatestSlotWorker() { stop(); }

    void start(std::function<void(Job&, const std::atomic<bool>&)> handler,
               bool comMta = false,
               bool lazy = false) {
        stop();
        stop_.store(false, std::memory_order_release);
        flushOnStop_.store(false, std::memory_order_release);
        running_.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lock(mu_);
        handler_ = std::move(handler);
        comMta_ = comMta;
        if (!lazy) {
            spawnThreadLocked();
        }
    }

    bool isRunning() const {
        return running_.load(std::memory_order_acquire);
    }

    void submit(Job job) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (stop_.load(std::memory_order_acquire)) return;
            if (!thread_.joinable() && handler_) {
                spawnThreadLocked();
            }
            pending_ = std::move(job);
            hasPending_ = true;
        }
        cv_.notify_one();
    }

    void stop() { stopImpl(false); }
    void flushAndStop() { stopImpl(true); }

private:
    void spawnThreadLocked() {
        auto handler = handler_;
        const bool comMta = comMta_;
        thread_ = std::thread([this, handler = std::move(handler), comMta]() {
            platform::ScopedThreadInit threadInit(comMta);
            while (true) {
                Job job;
                bool flushing = false;
                {
                    std::unique_lock<std::mutex> lock(mu_);
                    cv_.wait(lock, [this]() {
                        return stop_.load(std::memory_order_acquire) || hasPending_;
                    });
                    if (stop_.load(std::memory_order_acquire)) {
                        if (!flushOnStop_.load(std::memory_order_acquire) || !hasPending_) {
                            break;
                        }
                        flushing = true;
                    }
                    job = std::move(pending_);
                    hasPending_ = false;
                }
                if (flushing) {
                    std::atomic<bool> neverStop{ false };
                    handler(job, neverStop);
                } else {
                    handler(job, stop_);
                }
            }
        });
    }

    void stopImpl(bool flush) {
        std::thread toJoin;
        {
            std::lock_guard<std::mutex> lock(mu_);
            running_.store(false, std::memory_order_release);
            if (flush) flushOnStop_.store(true, std::memory_order_release);
            stop_.store(true, std::memory_order_release);
            toJoin = std::move(thread_);
        }
        cv_.notify_all();
        if (toJoin.joinable()) toJoin.join();
        std::lock_guard<std::mutex> lock(mu_);
        hasPending_ = false;
        flushOnStop_.store(false, std::memory_order_relaxed);
        handler_ = {};
    }

    std::atomic<bool> running_{ false };
    std::atomic<bool> stop_{ false };
    std::atomic<bool> flushOnStop_{ false };
    std::mutex mu_;
    std::condition_variable cv_;
    std::function<void(Job&, const std::atomic<bool>&)> handler_;
    bool comMta_ = false;
    Job pending_{};
    bool hasPending_ = false;
    std::thread thread_;
};

// Persistent single-thread bounded FIFO background task worker (no detached threads).
class BoundedTaskWorker {
public:
    using Task = std::function<void(const std::atomic<bool>&)>;

    explicit BoundedTaskWorker(size_t maxPending = 32) : maxPending_(maxPending) {}
    ~BoundedTaskWorker() { stop(); }

    void start() {
        stop();
        stop_.store(false, std::memory_order_release);
        thread_ = std::thread([this]() {
            while (true) {
                Task task;
                {
                    std::unique_lock<std::mutex> lock(mu_);
                    cv_.wait(lock, [this]() {
                        return stop_.load(std::memory_order_acquire) || !tasks_.empty();
                    });
                    if (stop_.load(std::memory_order_acquire)) break;
                    task = std::move(tasks_.front());
                    tasks_.pop_front();
                }
                if (task) task(stop_);
            }
        });
    }

    void submit(Task fn) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (tasks_.size() >= maxPending_) tasks_.pop_front();
            tasks_.push_back(std::move(fn));
        }
        cv_.notify_one();
    }

    void stop() {
        stop_.store(true, std::memory_order_release);
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
        std::lock_guard<std::mutex> lock(mu_);
        tasks_.clear();
    }

private:
    size_t maxPending_ = 32;
    std::atomic<bool> stop_{ false };
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Task> tasks_;
    std::thread thread_;
};

} // namespace hoverdict
