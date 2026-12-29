#pragma once

#include "input/hotkey_state.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace hoverdict {

// Cross-platform global keyboard & mouse monitor driving the shared HotkeyStateMachine
// on a dedicated high-priority background event loop (Win32 WH_KEYBOARD_LL/WH_MOUSE_LL on Windows;
// CGEventTap + CFRunLoop on macOS).
class HotkeyMonitor {
public:
    using EventCallback = std::function<void(const HookEvent&)>;

    HotkeyMonitor();
    ~HotkeyMonitor();

    HotkeyMonitor(const HotkeyMonitor&) = delete;
    HotkeyMonitor& operator=(const HotkeyMonitor&) = delete;

    // Starts the global input monitor; `onEvent` is invoked non-blockingly on the hook thread
    // (callers should post/dispatch to their UI main loop without blocking).
    bool start(EventCallback onEvent, const AppConfig& cfg);
    void stop();
    void updateConfig(const AppConfig& cfg);
    void resetKeyState();
    void resetAndReinstall();
    bool isHealthy() const;
    void updatePopupState(bool visible, const RectI& cardRect, const RectI& anchorWordRect,
                          bool isNewShow = false, bool pinned = false,
                          bool requireEnterBeforeAutoLeave = false,
                          bool ttsHoldAutoLeave = false);
    void setSnipActive(bool active);
    void notifyWorkspaceChanged(int64_t frontPid = 0, const std::string& bundleIdUtf8 = {});

    uint64_t hookThreadId() const;

    // Deterministic cross-platform unit-test seam (zero overhead in production).
    struct TestHooks {
        uint64_t (*nowTickMs)(void* ctx) = nullptr;
        bool (*isVkPhysicallyDown)(void* ctx, int canonicalVk) = nullptr;
        PointI (*getCursorPos)(void* ctx) = nullptr;
        void (*postEvent)(void* ctx, const HookEvent& ev) = nullptr;
        void (*setHoldTimer)(void* ctx, uint32_t delayMs) = nullptr;
        void (*killHoldTimer)(void* ctx) = nullptr;
        void (*setDismissTimer)(void* ctx, uint32_t delayMs) = nullptr;
        void (*killDismissTimer)(void* ctx) = nullptr;
        uint32_t (*getDpiAtPoint)(void* ctx, PointI pt) = nullptr;
        void (*replayMouseClick)(void* ctx, int mouseVk) = nullptr;
        void* ctx = nullptr;
        bool (*isCursorVisible)(void* ctx) = nullptr;
        bool (*isFullscreenGameActive)(void* ctx) = nullptr;
        bool (*isCursorCenterWarp)(void* ctx, PointI pt) = nullptr;
        bool (*isSnipActive)(void* ctx) = nullptr;
    };

    void attachTestHooks(const TestHooks* hooks, const AppConfig& cfg);
    bool feedKeyForTest(const KeyEvent& ev);
    bool feedMouseForTest(const MouseEvent& ev);
    void fireHoldTimerForTest();
    void fireDismissTimerForTest();
    void resetKeyStateForTest();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace hoverdict
