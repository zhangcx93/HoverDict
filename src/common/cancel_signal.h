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

} // namespace hoverdict
