#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

namespace hoverdict {

namespace detail {

struct CancelWatchNode {
    uint64_t id = 0;
    const std::atomic<bool>* flag = nullptr;
    std::mutex cbMu;
    bool alive = true;
    std::function<void()> cb;
};

inline std::mutex& cancelRegistryMutex() {
    static std::mutex* mu = new std::mutex();
    return *mu;
}

inline std::vector<std::shared_ptr<CancelWatchNode>>& cancelRegistryEntries() {
    static auto* entries = new std::vector<std::shared_ptr<CancelWatchNode>>();
    return *entries;
}

} // namespace detail

// Event-driven cancellation signaling: sets `flag` to true with release semantics and
// immediately invokes any active ScopedCancelWatch callbacks registered on `&flag`
// outside the registry mutex (preventing AB-BA lock inversion and eliminating polling loops).
inline void signalCancel(std::atomic<bool>& flag) {
    flag.store(true, std::memory_order_release);
    std::vector<std::shared_ptr<detail::CancelWatchNode>> matches;
    {
        std::lock_guard<std::mutex> lk(detail::cancelRegistryMutex());
        for (const auto& node : detail::cancelRegistryEntries()) {
            if (node && node->flag == &flag) matches.push_back(node);
        }
    }
    for (const auto& node : matches) {
        std::lock_guard<std::mutex> nlk(node->cbMu);
        if (node->alive && node->cb) node->cb();
    }
}

// Stack-scoped subscription that fires `onCancel` immediately if `flag` is already true
// or as soon as `signalCancel(*flag)` is called on another thread. Guarantees no callback
// is in flight or runs after `~ScopedCancelWatch()` / `reset()` returns.
class ScopedCancelWatch {
public:
    ScopedCancelWatch() = default;

    ScopedCancelWatch(const std::atomic<bool>* flag, std::function<void()> onCancel) {
        watch(flag, std::move(onCancel));
    }

    ~ScopedCancelWatch() {
        reset();
    }

    ScopedCancelWatch(const ScopedCancelWatch&) = delete;
    ScopedCancelWatch& operator=(const ScopedCancelWatch&) = delete;

    void watch(const std::atomic<bool>* flag, std::function<void()> onCancel) {
        reset();
        if (!flag || !onCancel) return;
        auto node = std::make_shared<detail::CancelWatchNode>();
        node->flag = flag;
        node->cb = std::move(onCancel);
        bool fireNow = false;
        {
            std::lock_guard<std::mutex> lk(detail::cancelRegistryMutex());
            static uint64_t sNextId = 0;
            node->id = ++sNextId;
            detail::cancelRegistryEntries().push_back(node);
            fireNow = flag->load(std::memory_order_acquire);
        }
        node_ = std::move(node);
        if (fireNow) {
            std::lock_guard<std::mutex> nlk(node_->cbMu);
            if (node_->alive && node_->cb) node_->cb();
        }
    }

    void reset() {
        if (!node_) return;
        auto node = std::move(node_);
        {
            std::lock_guard<std::mutex> lk(detail::cancelRegistryMutex());
            auto& vec = detail::cancelRegistryEntries();
            for (size_t i = 0; i < vec.size(); ++i) {
                if (vec[i].get() == node.get()) {
                    vec[i] = std::move(vec.back());
                    vec.pop_back();
                    break;
                }
            }
        }
        std::lock_guard<std::mutex> nlk(node->cbMu);
        node->alive = false;
        node->cb = nullptr;
    }

private:
    std::shared_ptr<detail::CancelWatchNode> node_;
};

// Thread-safe latest-wins cancellation slot (AbortController + switchMap equivalent).
// Starting a new operation, cancelling, or destroying the slot atomically cancels any
// superseded task via `signalCancel()` outside its lock and advances the generation token.
class LatestCancelSlot {
public:
    struct Lease {
        uint64_t gen = 0;
        std::shared_ptr<std::atomic<bool>> cancel;
        const std::atomic<bool>* flag() const { return cancel.get(); }
        bool isCancelled() const { return !cancel || cancel->load(std::memory_order_acquire); }
    };

    LatestCancelSlot() = default;
    ~LatestCancelSlot() { cancel(); }

    LatestCancelSlot(const LatestCancelSlot&) = delete;
    LatestCancelSlot& operator=(const LatestCancelSlot&) = delete;

    Lease restart(const std::atomic<bool>* parentFlag = nullptr) {
        auto next = std::make_shared<std::atomic<bool>>(false);
        std::shared_ptr<ScopedCancelWatch> nextWatch;
        if (parentFlag) {
            nextWatch = std::make_shared<ScopedCancelWatch>(parentFlag, [next]() {
                if (!next->load(std::memory_order_acquire)) signalCancel(*next);
            });
        }
        std::shared_ptr<std::atomic<bool>> prev;
        std::shared_ptr<ScopedCancelWatch> prevWatch;
        uint64_t nextGen = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            prev = std::move(active_);
            prevWatch = std::move(parentWatch_);
            active_ = next;
            parentWatch_ = std::move(nextWatch);
            nextGen = ++gen_;
        }
        prevWatch.reset();
        if (prev) signalCancel(*prev);
        return Lease{ nextGen, std::move(next) };
    }

    uint64_t cancel() {
        std::shared_ptr<std::atomic<bool>> prev;
        std::shared_ptr<ScopedCancelWatch> prevWatch;
        uint64_t nextGen = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            prev = std::move(active_);
            prevWatch = std::move(parentWatch_);
            nextGen = ++gen_;
        }
        prevWatch.reset();
        if (prev) signalCancel(*prev);
        return nextGen;
    }

    std::shared_ptr<std::atomic<bool>> currentFlag() const {
        std::lock_guard<std::mutex> lk(mu_);
        return active_;
    }

    uint64_t currentGen() const {
        std::lock_guard<std::mutex> lk(mu_);
        return gen_;
    }

    bool isCurrent(uint64_t gen) const {
        std::lock_guard<std::mutex> lk(mu_);
        return gen != 0 && gen == gen_;
    }

private:
    mutable std::mutex mu_;
    uint64_t gen_ = 0;
    std::shared_ptr<std::atomic<bool>> active_;
    std::shared_ptr<ScopedCancelWatch> parentWatch_;
};

} // namespace hoverdict
