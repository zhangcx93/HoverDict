#pragma once

#include "platform/platform.h"
#include "platform/win/win32_window_utils.h"
#include "ui/reactive_kit.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace hoverdict {
namespace platform {
namespace win32 {

// Win32 binding for OS-neutral `ui::ReactiveFrameController`: unifies native-Hz VSync,
// non-VSync fallback pacing, frame dt tracking, and single-timer exact-deadline multiplexing.
class WindowFrameDriver {
public:
    static constexpr size_t kMaxDeadlines = 8;

    WindowFrameDriver() = default;
    ~WindowFrameDriver() { reset(); }
    WindowFrameDriver(const WindowFrameDriver&) = delete;
    WindowFrameDriver& operator=(const WindowFrameDriver&) = delete;

    void attach(HWND hwnd, UINT vsyncMsg, UINT_PTR deadlineTimerId,
                UINT_PTR fallbackAnimTimerId = 0, bool enableVsync = true) {
        reset();
        hwnd_ = hwnd;
        deadlineTimerId_ = deadlineTimerId;
        fallbackAnimTimerId_ = fallbackAnimTimerId;
        if (hwnd_ && enableVsync && vsyncMsg != 0) vsyncReady_ = vsyncPacer_.start(hwnd_, vsyncMsg);
    }

    void reset() {
        ctrl_.reset();
        if (hwnd_) {
            if (deadlineTimerArmed_ && deadlineTimerId_ != 0) KillTimer(hwnd_, deadlineTimerId_);
            if (fallbackTimerArmed_ && fallbackAnimTimerId_ != 0) KillTimer(hwnd_, fallbackAnimTimerId_);
        }
        deadlineTimerArmed_ = fallbackTimerArmed_ = false;
        armedDeadlineTargetMs_ = 0;
        if (vsyncReady_) { vsyncPacer_.shutdown(); vsyncReady_ = false; }
        hwnd_ = nullptr;
    }

    void requestAnimation() {
        if (!canDriveFrames() || IsIconic(hwnd_)) { cancelAnimation(); return; }
        if (!ctrl_.isAnimating() && !ctrl_.hasPendingFrame()) lastTick_ = std::chrono::steady_clock::now();
        applyVSyncAction(ctrl_.requestAnimation());
    }

    void requestFrame() {
        if (!canDriveFrames()) return;
        if (!ctrl_.isAnimating() && !ctrl_.hasPendingFrame()) lastTick_ = std::chrono::steady_clock::now();
        applyVSyncAction(ctrl_.requestFrame());
    }

    void cancelAnimation() { applyVSyncAction(ctrl_.cancelAnimation()); }

    void requestRepaint() {
        if (!hwnd_) return;
        if (vsyncReady_) requestFrame();
        else InvalidateRect(hwnd_, nullptr, FALSE);
    }
    bool isAnimating() const { return ctrl_.isAnimating(); }
    bool isVsyncReady() const { return vsyncReady_; }
    void updateTargetMonitor() { if (vsyncReady_ && hwnd_) vsyncPacer_.updateTargetMonitor(hwnd_); }
    void updateTargetMonitorAt(POINT pt) { if (vsyncReady_) vsyncPacer_.updateTargetMonitorAt(pt); }
    void handleWindowPosChanged(LPARAM lParam) {
        if (lParam && (reinterpret_cast<const WINDOWPOS*>(lParam)->flags & SWP_NOMOVE) == 0) updateTargetMonitor();
    }

    void armDeadlineAt(size_t slot, uint64_t absMs) { ctrl_.deadlines().arm(slot, absMs); syncDeadlineTimer(); }
    void armDeadlineAfter(size_t slot, uint64_t delayMs) { ctrl_.deadlines().armAfter(slot, platform::monotonicMs(), delayMs); syncDeadlineTimer(); }
    void disarmDeadline(size_t slot) { ctrl_.deadlines().disarm(slot); syncDeadlineTimer(); }
    void disarmAllDeadlines() { ctrl_.deadlines().disarmAll(); syncDeadlineTimer(); }
    bool isDeadlineArmed(size_t slot) const { return ctrl_.deadlines().isArmed(slot); }

    template <typename FrameFn>
    void handleVsync(FrameFn&& onFrame) {
        VsyncFramePacer::ScopedTickAck ack(vsyncPacer_);
        dispatchFrameTick(onFrame);
    }

    template <typename FrameFn, typename DeadlineFn>
    bool handleTimer(WPARAM wParam, FrameFn&& onFrame, DeadlineFn&& onDeadline) {
        if (fallbackAnimTimerId_ != 0 && wParam == fallbackAnimTimerId_) {
            dispatchFrameTick(onFrame);
            if (!ctrl_.isAnimating() && !ctrl_.hasPendingFrame() && fallbackTimerArmed_ && hwnd_) {
                KillTimer(hwnd_, fallbackAnimTimerId_);
                fallbackTimerArmed_ = false;
            }
            return true;
        }
        if (deadlineTimerId_ != 0 && wParam == deadlineTimerId_) {
            if (deadlineTimerArmed_ && hwnd_) {
                KillTimer(hwnd_, deadlineTimerId_);
                deadlineTimerArmed_ = false;
                armedDeadlineTargetMs_ = 0;
            }
            ctrl_.deadlines().fireDue(platform::monotonicMs(), onDeadline);
            syncDeadlineTimer();
            return true;
        }
        return false;
    }

    template <typename DeadlineFn>
    bool handleDeadlineTimer(WPARAM wParam, DeadlineFn&& onDeadline) {
        return handleTimer(wParam, [](const ui::FrameTime&) { return false; }, onDeadline);
    }

private:
    bool canDriveFrames() const { return hwnd_ != nullptr && (vsyncReady_ || fallbackAnimTimerId_ != 0); }

    template <typename FrameFn>
    void dispatchFrameTick(FrameFn&& onFrame, float maxDt = 0.05f) {
        if (!ctrl_.beginTick()) return;
        const auto now = std::chrono::steady_clock::now();
        const float dt = std::clamp(std::chrono::duration<float>(now - lastTick_).count(), 0.0005f, maxDt);
        lastTick_ = now;
        const bool keepAnimating = onFrame(ui::FrameTime{ now, dt });
        applyVSyncAction(ctrl_.finishTick(keepAnimating));
    }
    void applyVSyncAction(ui::ReactiveFrameController<kMaxDeadlines>::VSyncAction action) {
        using Action = ui::ReactiveFrameController<kMaxDeadlines>::VSyncAction;
        if (action == Action::None || !hwnd_) return;
        if (vsyncReady_) {
            if (action == Action::StartContinuous) vsyncPacer_.setActive(true);
            else if (action == Action::StopContinuous) vsyncPacer_.setActive(false);
            else { vsyncPacer_.setActive(false); vsyncPacer_.requestSingleFrame(); }
            return;
        }
        if (fallbackAnimTimerId_ == 0) return;
        if ((action == Action::StartContinuous || action == Action::RequestSingleFrame) && !fallbackTimerArmed_) {
            SetTimer(hwnd_, fallbackAnimTimerId_,
                     static_cast<UINT>(std::max(1, 1000 / std::max(30, vsyncPacer_.refreshHz()))), nullptr);
            fallbackTimerArmed_ = true;
        } else if (action == Action::StopContinuous && fallbackTimerArmed_) {
            KillTimer(hwnd_, fallbackAnimTimerId_);
            fallbackTimerArmed_ = false;
        }
    }

    void syncDeadlineTimer() {
        if (!hwnd_ || deadlineTimerId_ == 0) return;
        const uint64_t nextMs = ctrl_.deadlines().nextDeadlineMs();
        if (nextMs == 0) {
            if (deadlineTimerArmed_) { KillTimer(hwnd_, deadlineTimerId_); deadlineTimerArmed_ = false; armedDeadlineTargetMs_ = 0; }
            return;
        }
        if (deadlineTimerArmed_ && armedDeadlineTargetMs_ == nextMs) return;
        const uint64_t delayMs = ctrl_.deadlines().delayUntilNextMs(platform::monotonicMs(), 15ULL);
        SetTimer(hwnd_, deadlineTimerId_, static_cast<UINT>(std::min<uint64_t>(delayMs, 0x7FFFFFFFULL)), nullptr);
        deadlineTimerArmed_ = true;
        armedDeadlineTargetMs_ = nextMs;
    }

    HWND hwnd_ = nullptr;
    UINT_PTR deadlineTimerId_ = 0;
    UINT_PTR fallbackAnimTimerId_ = 0;
    VsyncFramePacer vsyncPacer_;
    bool vsyncReady_ = false;
    bool fallbackTimerArmed_ = false;
    bool deadlineTimerArmed_ = false;
    uint64_t armedDeadlineTargetMs_ = 0;
    std::chrono::steady_clock::time_point lastTick_{};
    ui::ReactiveFrameController<kMaxDeadlines> ctrl_;
};

} // namespace win32
} // namespace platform
} // namespace hoverdict
