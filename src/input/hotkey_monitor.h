#pragma once

#include "input/hotkey_state.h"
#include <atomic>
#include <mutex>
#include <thread>

namespace hoverdict {

// Global low-level keyboard & mouse hook monitor running on a DEDICATED THREAD_PRIORITY_HIGHEST
// message-pump thread so UI rendering, startup, disk I/O, or model loading NEVER jam global input.
class HotkeyMonitor {
public:
    HotkeyMonitor() = default;
    ~HotkeyMonitor();

    HotkeyMonitor(const HotkeyMonitor&) = delete;
    HotkeyMonitor& operator=(const HotkeyMonitor&) = delete;

    bool start(HWND targetCtrlHwnd, const AppConfig& cfg);
    void stop();
    void updateConfig(const AppConfig& cfg);
    void resetKeyState();
    void resetAndReinstall();
    void updatePopupState(bool visible, const RectI& cardRect, const RectI& anchorWordRect,
                          bool isNewShow = false, bool pinned = false,
                          bool requireEnterBeforeAutoLeave = false);

    DWORD hookThreadId() const { return hookThreadId_.load(std::memory_order_acquire); }

    // Deterministic unit-test seam (zero overhead in production).
    struct TestHooks {
        uint64_t (*nowTickMs)(void* ctx) = nullptr;
        bool (*isVkPhysicallyDown)(void* ctx, int canonicalVk) = nullptr;
        POINT (*getCursorPos)(void* ctx) = nullptr;
        void (*postEvent)(void* ctx, UINT msg, WPARAM wParam, LPARAM lParam) = nullptr;
        void (*setHoldTimer)(void* ctx, UINT delayMs) = nullptr;
        void (*killHoldTimer)(void* ctx) = nullptr;
        uint32_t (*getDpiAtPoint)(void* ctx, POINT pt) = nullptr;
        void (*replayMouseClick)(void* ctx, int mouseVk) = nullptr;
        void* ctx = nullptr;
    };

    void attachTestHooks(const TestHooks* hooks, const AppConfig& cfg);
    LRESULT feedKeyForTest(WPARAM wParam, DWORD vkCode);
    LRESULT feedMouseForTest(WPARAM wParam, POINT pt, DWORD mouseData = 0);
    void fireHoldTimerForTest();
    void resetKeyStateForTest();

private:
    static constexpr UINT_PTR kHoldTimerId = 2001;
    static constexpr UINT WM_HOOK_APPLY_CONFIG        = WM_APP + 1;
    static constexpr UINT WM_HOOK_SHUTDOWN            = WM_APP + 2;
    static constexpr UINT WM_HOOK_RESET_KEYS          = WM_APP + 3;
    static constexpr UINT WM_HOOK_RESET_AND_REINSTALL = WM_APP + 4;
    static constexpr UINT WM_HOOK_REPLAY_MOUSE        = WM_APP + 5;

    static LRESULT CALLBACK hookWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK kbProc(int code, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK mouseProc(int code, WPARAM wParam, LPARAM lParam);

    void hookThreadMain(HookConfig initialCfg, HANDLE readyEvent, bool* outOk);
    bool installHooks();
    void uninstallHooks();
    bool readPopupSnapshotLockFree(PopupSnapshot& out) const;
    HotkeyOps makeOps();

    static std::atomic<HotkeyMonitor*> sInstance_;

    HWND targetCtrlHwnd_ = nullptr;
    const TestHooks* testHooks_ = nullptr;
    std::thread hookThread_;
    std::atomic<DWORD> hookThreadId_{ 0 };
    std::atomic<HWND> hookHwnd_{ nullptr };

    std::mutex cfgMu_;
    HookConfig pendingCfg_{};

    mutable std::atomic<uint32_t> popupSeq_{ 0 };
    PopupSnapshot popupSnap_{};
    uint64_t popupGenCounter_ = 0;

    HHOOK kbHook_ = nullptr;
    HHOOK mouseHook_ = nullptr;
    HotkeyStateMachine state_;
};

} // namespace hoverdict
