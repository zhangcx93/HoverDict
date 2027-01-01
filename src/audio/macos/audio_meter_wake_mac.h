#pragma once

#include <dispatch/dispatch.h>

#include <atomic>
#include <functional>
#include <mutex>

namespace hoverdict {

namespace detail {

inline std::mutex& macCaptionMeterWakeMutex() {
    static auto* mu = new std::mutex();
    return *mu;
}

inline std::function<void()>& macCaptionMeterWakeFn() {
    static auto* fn = new std::function<void()>();
    return *fn;
}

inline std::atomic<bool> g_macCaptionMeterWakeArmed{ false };
inline std::atomic<bool> g_macCaptionMeterWakeRegistered{ false };

} // namespace detail

// Registers (or clears when `onWake == nullptr`) the MacCaptionPanel wake callback to receive a
// single coalesced main-queue wake as soon as macOS audio exceeds the audible meter threshold
// while the caption panel's idle meter timer is asleep (0.0 Hz).
inline void setMacCaptionMeterWakeHandler(std::function<void()> onWake, bool sleepingOnMeter = false) {
    std::lock_guard<std::mutex> lk(detail::macCaptionMeterWakeMutex());
    detail::macCaptionMeterWakeFn() = std::move(onWake);
    const bool hasFn = static_cast<bool>(detail::macCaptionMeterWakeFn());
    detail::g_macCaptionMeterWakeRegistered.store(hasFn, std::memory_order_release);
    detail::g_macCaptionMeterWakeArmed.store(hasFn && sleepingOnMeter, std::memory_order_seq_cst);
}

inline void setMacCaptionMeterSleeping(bool sleepingOnMeter) {
    if (!detail::g_macCaptionMeterWakeRegistered.load(std::memory_order_acquire)) {
        detail::g_macCaptionMeterWakeArmed.store(false, std::memory_order_release);
        return;
    }
    detail::g_macCaptionMeterWakeArmed.store(sleepingOnMeter, std::memory_order_seq_cst);
}

inline void notifyMacCaptionMeterAudible(float level) {
    if (level <= 0.012f) return;
    if (!detail::g_macCaptionMeterWakeArmed.load(std::memory_order_acquire)) return;
    if (!detail::g_macCaptionMeterWakeArmed.exchange(false, std::memory_order_seq_cst)) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        std::function<void()> fn;
        {
            std::lock_guard<std::mutex> lk(detail::macCaptionMeterWakeMutex());
            fn = detail::macCaptionMeterWakeFn();
        }
        if (fn) fn();
    });
}

} // namespace hoverdict
