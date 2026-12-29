#pragma once

#include "common/key_codes.h"
#include "common/types.h"

#include <atomic>
#include <cstdint>

namespace hoverdict {

enum class HookEventKind : uint8_t {
    Prefetch = 0,
    CancelPrefetch,
    Trigger,
    Dismiss,
    Wheel,
    RegionUpdate,
    RegionCommit,
    RegionCancel,
    SnipStart,
    CaptionToggle
};

enum class DismissReason : uint32_t {
    AutoLeave = 0,
    Escape = 1,
    ClickOutside = 2
};

struct HookEvent {
    HookEventKind kind = HookEventKind::Dismiss;
    PointI point{};                              // Used by Prefetch, Trigger
    RectI rect{};                                // Used by RegionUpdate, RegionCommit
    DismissReason dismissReason = DismissReason::AutoLeave; // Used by Dismiss
    int wheelDelta = 0;                          // Used by Wheel
};

enum class MouseButton : uint8_t {
    None = 0,
    Left,
    Right,
    Middle,
    X1,
    X2
};

enum class MouseEventKind : uint8_t {
    Move = 0,
    ButtonDown,
    ButtonUp,
    Wheel
};

struct KeyEvent {
    int keyCode = 0; // Platform-neutral hoverdict::KeyCode
    bool isDown = false;
};

struct MouseEvent {
    MouseEventKind kind = MouseEventKind::Move;
    MouseButton button = MouseButton::None;
    PointI point{};
    int wheelDelta = 0;
};

struct HookConfig {
    bool enabled = true;
    int holdMs = 200;
    bool prefetchOnPress = true;
    bool autoDismissOnLeave = true;
    uint8_t targetVks[8]{};
    uint8_t targetCount = 0;

    // Region / paragraph translation triggers (0ms hold delay)
    bool paragraphEnabled = true;
    uint8_t paraDragBtnVk = 0;      // KeyCode::XButton2 / XButton1 / MButton / RButton (0 = off)
    uint8_t paraDragModVks[4]{};    // Optional modifiers required at button-down (e.g. Alt+RightDrag)
    uint8_t paraDragModCount = 0;
    uint8_t paraShortcutVks[8]{};   // Instant keyboard snip trigger (e.g. Ctrl+Shift+Q)
    uint8_t paraShortcutCount = 0;

    uint8_t captionShortcutVks[8]{}; // Instant Live Caption toggle trigger (e.g. Ctrl+Shift+F7)
    uint8_t captionShortcutCount = 0;
};

struct PopupSnapshot {
    bool visible = false;
    uint64_t showGeneration = 0;
    RectI cardRect{};
    RectI anchorWordRect{};
    bool pinned = false;
    bool requireEnterBeforeAutoLeave = false;
    bool ttsHoldAutoLeave = false;
};

// Lock-free seqlock store shared by macOS and Windows HotkeyMonitor implementations
// so the high-priority input hook thread reads popup geometry without blocking the UI thread.
class PopupSnapshotStore {
public:
    // Updates the snapshot from the UI thread. Returns true if visibility, pin, TTS-hold, or show generation changed.
    bool update(bool visible, const RectI& cardRect, const RectI& anchorWordRect,
                bool isNewShow, bool pinned, bool requireEnterBeforeAutoLeave,
                bool ttsHoldAutoLeave = false) {
        const bool prevVisible = snap_.visible;
        const bool prevPinned = snap_.pinned;
        const bool prevTtsHold = snap_.ttsHoldAutoLeave;
        const bool effPinned = visible && pinned;
        const bool effTtsHold = visible && ttsHoldAutoLeave;
        uint64_t nextGen = genCounter_;
        if (visible && (!prevVisible || isNewShow)) nextGen = ++genCounter_;

        uint32_t seq = seq_.load(std::memory_order_relaxed);
        seq_.store(seq + 1, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_release);
        snap_ = { visible, nextGen, cardRect, anchorWordRect,
                  effPinned, visible && requireEnterBeforeAutoLeave, effTtsHold };
        std::atomic_thread_fence(std::memory_order_release);
        seq_.store(seq + 2, std::memory_order_release);
        return (visible != prevVisible) || (effPinned != prevPinned) ||
               (effTtsHold != prevTtsHold) || (visible && isNewShow);
    }

    bool readLockFree(PopupSnapshot& out) const {
        for (int attempt = 0; attempt < 4; ++attempt) {
            uint32_t s1 = seq_.load(std::memory_order_acquire);
            if ((s1 & 1u) != 0) continue;
            PopupSnapshot tmp = snap_;
            std::atomic_thread_fence(std::memory_order_acquire);
            if (s1 == seq_.load(std::memory_order_acquire)) {
                out = tmp;
                return true;
            }
        }
        out = PopupSnapshot{};
        return false;
    }

private:
    mutable std::atomic<uint32_t> seq_{ 0 };
    PopupSnapshot snap_{};
    uint64_t genCounter_ = 0;
};

struct HotkeyOps {
    uint64_t (*nowTickMs)(void* ctx) = nullptr;
    bool (*isVkPhysicallyDown)(void* ctx, int canonicalVk) = nullptr;
    PointI (*getCursorPos)(void* ctx) = nullptr;
    void (*postEvent)(void* ctx, const HookEvent& ev) = nullptr;
    void (*setHoldTimer)(void* ctx, uint32_t delayMs) = nullptr;
    void (*killHoldTimer)(void* ctx) = nullptr;
    void (*setDismissTimer)(void* ctx, uint32_t delayMs) = nullptr;
    void (*killDismissTimer)(void* ctx) = nullptr;
    bool (*readPopupSnapshot)(void* ctx, PopupSnapshot& out) = nullptr;
    uint32_t (*getDpiAtPoint)(void* ctx, PointI pt) = nullptr;
    void (*replayMouseClick)(void* ctx, int mouseVk) = nullptr;
    void* ctx = nullptr;
    bool (*isCursorVisible)(void* ctx) = nullptr;
    bool (*isFullscreenGameActive)(void* ctx) = nullptr;
    bool (*isCursorCenterWarp)(void* ctx, PointI pt) = nullptr;
    bool (*isSnipActive)(void* ctx) = nullptr;
};

} // namespace hoverdict
