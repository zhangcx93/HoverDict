#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace hoverdict {
namespace ui {

// Hardware VBlank frame timestamp + real measured delta passed to every frame callback.
struct FrameTime {
    std::chrono::steady_clock::time_point now{};
    float dt = 0.0f;

    float elapsedMsSince(std::chrono::steady_clock::time_point start) const {
        return std::chrono::duration<float, std::milli>(now - start).count();
    }
};

inline int32_t quantizeDipKey(float dip) {
    return static_cast<int32_t>(std::lround(dip * 4.0f));
}

// Frame-rate-independent exponential smoothing step; returns true while still in motion.
inline bool stepSmoothValue(float& cur, float target, float dt, float rate, float eps) {
    if (std::fabs(target - cur) <= eps) { cur = target; return false; }
    cur += (target - cur) * (1.0f - std::exp(-rate * dt));
    if (std::fabs(target - cur) <= eps) { cur = target; return false; }
    return true;
}

// Unified input-adaptive smooth scroll state: tracks Precision Touchpad / high-res smooth-wheel
// streams tightly (avoiding double-smoothing lag) while gliding discrete wheel detents across
// VBlanks and snapping transforms to physical pixels so 1px borders never shimmer.
struct SmoothScroller {
    float value = 0.0f;
    float target = 0.0f;
    float maxScroll = 0.0f;
    float rate = 26.0f;

    void reset(float pos = 0.0f) {
        value = target = std::max(0.0f, pos);
    }

    void syncMax(float nextMax, bool animating) {
        maxScroll = std::max(0.0f, nextMax);
        target = std::clamp(target, 0.0f, maxScroll);
        value = animating ? std::clamp(value, 0.0f, maxScroll) : target;
    }

    bool addStep(float deltaPosDip, int rawWheelDelta = 120) {
        if (maxScroll <= 0.5f || std::fabs(deltaPosDip) < 0.01f) return false;
        const bool highResStream = (rawWheelDelta != 0 && std::abs(rawWheelDelta) < 60);
        rate = highResStream ? 68.0f : 26.0f;
        const float next = std::clamp(target + deltaPosDip, 0.0f, maxScroll);
        if (std::fabs(next - value) <= 0.15f && std::fabs(next - target) <= 0.15f) return false;
        target = next;
        return true;
    }

    float eps(float dpiScale = 1.0f) const {
        return 0.25f / std::max(1.0f, dpiScale);
    }

    bool isMoving(float dpiScale = 1.0f) const {
        return std::fabs(target - value) > eps(dpiScale);
    }

    bool step(float dt, float dpiScale = 1.0f) {
        target = std::clamp(target, 0.0f, maxScroll);
        return stepSmoothValue(value, target, dt, rate, eps(dpiScale));
    }

    float snappedDip(float dpiScale = 1.0f) const {
        const float sc = std::max(1.0f, dpiScale);
        return std::round(std::clamp(value, 0.0f, maxScroll) * sc) / sc;
    }
};

// React `useMemo` primitive: recomputes only when `nextKey != key_`, bumping `version()`
// so downstream memos can depend on upstream `.version()` without manual dirty flags.
template <typename Key, typename Value = uint8_t>
class MemoCell {
public:
    template <typename MutateFn>
    bool reconcile(const Key& nextKey, MutateFn&& mutate) {
        if (valid_ && key_ == nextKey) return false;
        key_ = nextKey;
        mutate(value_);
        valid_ = true;
        ++version_;
        return true;
    }

    void invalidate() {
        if (valid_) { valid_ = false; key_ = Key{}; value_ = Value{}; ++version_; }
    }

    bool valid() const { return valid_; }
    uint64_t version() const { return version_; }
    const Value& value() const { return value_; }

private:
    bool valid_ = false;
    uint64_t version_ = 0;
    Key key_{};
    Value value_{};
};

// Fixed-capacity earliest-deadline scheduler (OS-neutral): keeps discrete future
// transitions off continuous VSync loops so idle/static windows run at 0.0 Hz.
template <size_t MaxSlots = 8>
class DeadlineTable {
public:
    void arm(size_t slot, uint64_t absMs) {
        if (slot < MaxSlots) { slots_[slot] = { true, absMs }; }
    }
    void armAfter(size_t slot, uint64_t nowMs, uint64_t delayMs) { arm(slot, nowMs + delayMs); }
    void disarm(size_t slot) { if (slot < MaxSlots) slots_[slot] = {}; }
    void disarmAll() { slots_ = {}; }
    bool isArmed(size_t slot) const { return slot < MaxSlots && slots_[slot].armed; }

    uint64_t nextDeadlineMs() const {
        uint64_t best = 0;
        for (const auto& s : slots_) {
            if (s.armed && (best == 0 || s.ms < best)) best = s.ms;
        }
        return best;
    }

    uint64_t delayUntilNextMs(uint64_t nowMs, uint64_t minDelayMs = 1) const {
        const uint64_t next = nextDeadlineMs();
        if (next == 0) return 0;
        return (next <= nowMs) ? minDelayMs : std::max(minDelayMs, next - nowMs);
    }

    template <typename Fn>
    bool fireDue(uint64_t nowMs, Fn&& onDue) {
        std::array<bool, MaxSlots> due{};
        bool any = false;
        for (size_t i = 0; i < MaxSlots; ++i) {
            if (slots_[i].armed && slots_[i].ms <= nowMs) { slots_[i] = {}; due[i] = any = true; }
        }
        if (!any) return false;
        for (size_t i = 0; i < MaxSlots; ++i) if (due[i]) onDue(i);
        return true;
    }

private:
    struct Slot { bool armed = false; uint64_t ms = 0; };
    std::array<Slot, MaxSlots> slots_{};
};

// OS-neutral `requestAnimationFrame` + exact-deadline state machine:
// frame callbacks return `bool keepAnimating`; returning `false` automatically stops VSync.
template <size_t MaxDeadlines = 8>
class ReactiveFrameController {
public:
    enum class VSyncAction : uint8_t { None = 0, StartContinuous, StopContinuous, RequestSingleFrame };

    VSyncAction requestAnimation() {
        frameRequested_ = false;
        if (animating_) return VSyncAction::None;
        animating_ = true;
        return VSyncAction::StartContinuous;
    }

    VSyncAction requestFrame() {
        if (animating_ || frameRequested_) return VSyncAction::None;
        frameRequested_ = true;
        return VSyncAction::RequestSingleFrame;
    }

    VSyncAction cancelAnimation() {
        if (!animating_ && !frameRequested_) return VSyncAction::None;
        animating_ = frameRequested_ = false;
        return VSyncAction::StopContinuous;
    }

    bool beginTick() {
        if (!animating_ && !frameRequested_) return false;
        frameRequested_ = false;
        return true;
    }

    VSyncAction finishTick(bool keepAnimating) {
        if (keepAnimating) return requestAnimation();
        if (!animating_) return VSyncAction::None;
        animating_ = false;
        return frameRequested_ ? VSyncAction::RequestSingleFrame : VSyncAction::StopContinuous;
    }

    bool isAnimating() const { return animating_; }
    bool hasPendingFrame() const { return frameRequested_; }
    DeadlineTable<MaxDeadlines>& deadlines() { return deadlines_; }
    const DeadlineTable<MaxDeadlines>& deadlines() const { return deadlines_; }
    void reset() { animating_ = frameRequested_ = false; deadlines_.disarmAll(); }

private:
    bool animating_ = false;
    bool frameRequested_ = false;
    DeadlineTable<MaxDeadlines> deadlines_;
};

} // namespace ui
} // namespace hoverdict
