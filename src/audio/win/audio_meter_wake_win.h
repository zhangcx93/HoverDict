#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>

namespace hoverdict {

namespace detail {

inline std::atomic<uintptr_t> g_captionMeterWakeHwnd{ 0 };
inline std::atomic<UINT> g_captionMeterWakeMsg{ 0 };
inline std::atomic<bool> g_captionMeterWakeArmed{ false };

} // namespace detail

// Registers (or clears when `hwnd == nullptr`) the CaptionWindow target to receive a single
// coalesced `PostMessageW(hwnd, msg, 0, 0)` wake as soon as WASAPI audio exceeds the audible
// meter threshold while the caption window's VSync animation loop is idle (0.0 Hz).
inline void setWin32CaptionMeterWakeTarget(HWND hwnd, UINT msg, bool sleepingOnMeter = true) {
    if (!hwnd || msg == 0) {
        detail::g_captionMeterWakeArmed.store(false, std::memory_order_seq_cst);
        detail::g_captionMeterWakeHwnd.store(0, std::memory_order_release);
        detail::g_captionMeterWakeMsg.store(0, std::memory_order_release);
        return;
    }
    detail::g_captionMeterWakeHwnd.store(reinterpret_cast<uintptr_t>(hwnd), std::memory_order_release);
    detail::g_captionMeterWakeMsg.store(msg, std::memory_order_release);
    detail::g_captionMeterWakeArmed.store(sleepingOnMeter, std::memory_order_seq_cst);
}

inline void setWin32CaptionMeterSleeping(bool sleepingOnMeter) {
    if (detail::g_captionMeterWakeHwnd.load(std::memory_order_acquire) == 0) {
        detail::g_captionMeterWakeArmed.store(false, std::memory_order_release);
        return;
    }
    detail::g_captionMeterWakeArmed.store(sleepingOnMeter, std::memory_order_seq_cst);
}

inline void notifyWin32CaptionMeterAudible(float level) {
    if (level <= 0.005f) return;
    if (!detail::g_captionMeterWakeArmed.load(std::memory_order_acquire)) return;
    if (!detail::g_captionMeterWakeArmed.exchange(false, std::memory_order_seq_cst)) return;
    const HWND hwnd = reinterpret_cast<HWND>(
        detail::g_captionMeterWakeHwnd.load(std::memory_order_acquire));
    const UINT msg = detail::g_captionMeterWakeMsg.load(std::memory_order_acquire);
    if (hwnd && msg != 0) {
        if (!PostMessageW(hwnd, msg, 0, 0) && IsWindow(hwnd)) {
            detail::g_captionMeterWakeArmed.store(true, std::memory_order_release);
        }
    }
}

} // namespace hoverdict
