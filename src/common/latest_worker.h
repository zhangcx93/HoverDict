#pragma once

#include <windows.h>
#include <objbase.h>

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

    void start(std::function<void(Job&, const std::atomic<bool>&)> handler, bool comMta = false) {
        stop();
        stop_.store(false, std::memory_order_release);
        thread_ = std::thread([this, handler = std::move(handler), comMta]() {
            if (comMta) CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            while (true) {
                Job job;
                {
                    std::unique_lock<std::mutex> lock(mu_);
                    cv_.wait(lock, [this]() {
                        return stop_.load(std::memory_order_acquire) || hasPending_;
                    });
                    if (stop_.load(std::memory_order_acquire)) break;
                    job = std::move(pending_);
                    hasPending_ = false;
                }
                handler(job, stop_);
            }
            if (comMta) CoUninitialize();
        });
    }

    void submit(Job job) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            pending_ = std::move(job);
            hasPending_ = true;
        }
        cv_.notify_one();
    }

    void stop() {
        stop_.store(true, std::memory_order_release);
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
        std::lock_guard<std::mutex> lock(mu_);
        hasPending_ = false;
    }

private:
    std::atomic<bool> stop_{ false };
    std::mutex mu_;
    std::condition_variable cv_;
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
