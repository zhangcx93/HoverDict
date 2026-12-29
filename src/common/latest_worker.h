#pragma once

#include "platform/platform.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

namespace hoverdict {

// Auto-retiring single-thread worker with a coalescing latest-only job slot.
template <typename Job>
class LatestSlotWorker {
public:
    ~LatestSlotWorker() { stop(); }

    void start(std::function<void(Job&, const std::atomic<bool>&)> handler,
               bool comMta = false,
               bool lazy = true,
               uint32_t idleTimeoutMs = 5000) {
        stop();
        std::lock_guard<std::mutex> lock(mu_);
        stop_.store(false, std::memory_order_release);
        flushOnStop_ = false;
        running_.store(true, std::memory_order_release);
        handler_ = std::move(handler);
        comMta_ = comMta;
        idleTimeoutMs_ = idleTimeoutMs;
        workerActive_ = false;
        if (!lazy && handler_) {
            spawnThreadLocked();
        }
    }

    bool isRunning() const {
        return running_.load(std::memory_order_acquire);
    }

    bool isWorkerActiveForTest() const {
        std::lock_guard<std::mutex> lock(mu_);
        return workerActive_;
    }

    void submit(Job job) {
        std::thread retired;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!running_.load(std::memory_order_acquire) ||
                stop_.load(std::memory_order_acquire)) {
                return;
            }
            pending_ = std::move(job);
            hasPending_ = true;
            if (!workerActive_ && handler_) {
                retired = std::move(thread_);
                spawnThreadLocked();
            }
        }
        cv_.notify_one();
        if (retired.joinable()) retired.join();
    }

    void stop() { stopImpl(false); }
    void flushAndStop() { stopImpl(true); }

private:
    void spawnThreadLocked() {
        auto handler = handler_;
        const bool comMta = comMta_;
        const uint32_t idleTimeoutMs = idleTimeoutMs_;
        thread_ = std::thread([this, handler = std::move(handler), comMta, idleTimeoutMs]() {
            platform::ScopedThreadInit threadInit(comMta);
            while (true) {
                Job job;
                bool flushing = false;
                {
                    std::unique_lock<std::mutex> lock(mu_);
                    auto pred = [this]() {
                        return stop_.load(std::memory_order_acquire) || hasPending_;
                    };
                    if (idleTimeoutMs > 0) {
                        if (!cv_.wait_for(lock, std::chrono::milliseconds(idleTimeoutMs), pred)) {
                            if (!stop_.load(std::memory_order_acquire) && !hasPending_) {
                                workerActive_ = false;
                                lock.unlock();
                                return;
                            }
                        }
                    } else {
                        cv_.wait(lock, pred);
                    }
                    if (stop_.load(std::memory_order_acquire)) {
                        if (!flushOnStop_ || !hasPending_) {
                            workerActive_ = false;
                            lock.unlock();
                            return;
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
        workerActive_ = true;
    }

    void stopImpl(bool flush) {
        std::thread toJoin;
        {
            std::lock_guard<std::mutex> lock(mu_);
            running_.store(false, std::memory_order_release);
            if (flush) flushOnStop_ = true;
            stop_.store(true, std::memory_order_release);
            workerActive_ = false;
            toJoin = std::move(thread_);
        }
        cv_.notify_all();
        if (toJoin.joinable()) toJoin.join();

        Job leftoverJob{};
        std::function<void(Job&, const std::atomic<bool>&)> flushHandler;
        bool comMta = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (flush && hasPending_ && handler_) {
                leftoverJob = std::move(pending_);
                flushHandler = handler_;
                comMta = comMta_;
            }
            hasPending_ = false;
            pending_ = Job{};
            flushOnStop_ = false;
            handler_ = {};
        }
        if (flushHandler) {
            platform::ScopedThreadInit threadInit(comMta);
            std::atomic<bool> neverStop{ false };
            flushHandler(leftoverJob, neverStop);
        }
    }

    std::atomic<bool> running_{ false };
    std::atomic<bool> stop_{ false };
    bool flushOnStop_ = false;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::function<void(Job&, const std::atomic<bool>&)> handler_;
    bool comMta_ = false;
    uint32_t idleTimeoutMs_ = 5000;
    Job pending_{};
    bool hasPending_ = false;
    bool workerActive_ = false;
    std::thread thread_;
};

// Lazy, auto-retiring single-thread bounded FIFO background task worker (no detached threads).
class BoundedTaskWorker {
public:
    using Task = std::function<void(const std::atomic<bool>&)>;

    explicit BoundedTaskWorker(size_t maxPending = 32) : maxPending_(maxPending) {}
    ~BoundedTaskWorker() { stop(); }

    void start(uint32_t idleTimeoutMs = 3000) {
        stop();
        std::lock_guard<std::mutex> lock(mu_);
        stop_.store(false, std::memory_order_release);
        running_ = true;
        idleTimeoutMs_ = idleTimeoutMs;
        workerActive_ = false;
    }

    bool isWorkerActiveForTest() const {
        std::lock_guard<std::mutex> lock(mu_);
        return workerActive_;
    }

    void submit(Task fn) {
        std::thread retired;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!running_ || stop_.load(std::memory_order_acquire)) return;
            if (tasks_.size() >= maxPending_) tasks_.pop_front();
            tasks_.push_back(std::move(fn));
            if (!workerActive_) {
                retired = std::move(thread_);
                spawnThreadLocked();
            }
        }
        cv_.notify_one();
        if (retired.joinable()) retired.join();
    }

    void stop() {
        std::thread toJoin;
        {
            std::lock_guard<std::mutex> lock(mu_);
            running_ = false;
            stop_.store(true, std::memory_order_release);
            workerActive_ = false;
            toJoin = std::move(thread_);
        }
        cv_.notify_all();
        if (toJoin.joinable()) toJoin.join();
        std::lock_guard<std::mutex> lock(mu_);
        tasks_.clear();
    }

private:
    void spawnThreadLocked() {
        const uint32_t idleTimeoutMs = idleTimeoutMs_;
        thread_ = std::thread([this, idleTimeoutMs]() {
            platform::ScopedThreadInit threadInit(false);
            while (true) {
                Task task;
                {
                    std::unique_lock<std::mutex> lock(mu_);
                    auto pred = [this]() {
                        return stop_.load(std::memory_order_acquire) || !tasks_.empty();
                    };
                    if (idleTimeoutMs > 0) {
                        if (!cv_.wait_for(lock, std::chrono::milliseconds(idleTimeoutMs), pred)) {
                            if (!stop_.load(std::memory_order_acquire) && tasks_.empty()) {
                                workerActive_ = false;
                                lock.unlock();
                                return;
                            }
                        }
                    } else {
                        cv_.wait(lock, pred);
                    }
                    if (stop_.load(std::memory_order_acquire)) {
                        workerActive_ = false;
                        lock.unlock();
                        return;
                    }
                    task = std::move(tasks_.front());
                    tasks_.pop_front();
                }
                if (task) task(stop_);
            }
        });
        workerActive_ = true;
    }

    size_t maxPending_ = 32;
    uint32_t idleTimeoutMs_ = 3000;
    std::atomic<bool> stop_{ false };
    bool running_ = false;
    bool workerActive_ = false;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Task> tasks_;
    std::thread thread_;
};

} // namespace hoverdict
