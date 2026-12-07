#pragma once

#include "common/types.h"
#include <windows.h>
#include <array>
#include <atomic>
#include <mutex>
#include <thread>

namespace hoverdict {

// Messages posted non-blockingly from the dedicated hook thread to the app's controller HWND.
constexpr UINT WM_APP_HOOK_PREFETCH        = WM_APP + 120; // wParam = (intptr_t)x, lParam = (intptr_t)y
constexpr UINT WM_APP_HOOK_CANCEL_PREFETCH = WM_APP + 121;
constexpr UINT WM_APP_HOOK_TRIGGER         = WM_APP + 122; // wParam = (intptr_t)x, lParam = (intptr_t)y
constexpr UINT WM_APP_HOOK_DISMISS         = WM_APP + 123; // wParam = DismissReason
constexpr UINT WM_APP_HOOK_WHEEL           = WM_APP + 124; // wParam = (intptr_t)wheelDelta

enum class DismissReason : WPARAM {
    AutoLeave = 0,
    Escape = 1,
    ClickOutside = 2
};

// Global low-level keyboard & mouse hook monitor running on a DEDICATED THREAD_PRIORITY_HIGHEST
// message-pump thread so UI rendering, startup, disk I/O, dialogs, or model loading NEVER jam
// the user's global mouse cursor or keyboard input!
class HotkeyMonitor {
public:
    HotkeyMonitor() = default;
    ~HotkeyMonitor();

    HotkeyMonitor(const HotkeyMonitor&) = delete;
    HotkeyMonitor& operator=(const HotkeyMonitor&) = delete;

    bool start(HWND targetCtrlHwnd, const AppConfig& cfg);
    void stop();

    // Non-blocking config update forwarded to hook thread.
    void updateConfig(const AppConfig& cfg);

    // Non-blocking reset of tracked key/contamination state (e.g. on workstation lock).
    void resetKeyState();

    // Non-blocking key-state reset + global hook reinstallation (e.g. after sleep/unlock/RDP).
    void resetAndReinstall();

    // Lock-free seqlock update called by UI thread whenever popup visibility/bounds change.
    void updatePopupState(bool visible, const RectI& cardRect, const RectI& anchorWordRect, bool isNewShow = false);

    DWORD hookThreadId() const { return hookThreadId_.load(std::memory_order_acquire); }

    // Zero-overhead deterministic test seam (never set in production: single predicted-not-taken null check).
    struct TestHooks {
        uint64_t (*nowTickMs)(void* ctx) = nullptr;
        bool (*isVkPhysicallyDown)(void* ctx, int canonicalVk) = nullptr;
        POINT (*getCursorPos)(void* ctx) = nullptr;
        void (*postEvent)(void* ctx, UINT msg, WPARAM wParam, LPARAM lParam) = nullptr;
        void (*setHoldTimer)(void* ctx, UINT delayMs) = nullptr;
        void (*killHoldTimer)(void* ctx) = nullptr;
        void* ctx = nullptr;
    };

    void attachTestHooks(const TestHooks* hooks, const AppConfig& cfg);
    LRESULT feedKeyForTest(WPARAM wParam, DWORD vkCode);
    LRESULT feedMouseForTest(WPARAM wParam, POINT pt, DWORD mouseData = 0);
    void fireHoldTimerForTest();
    void resetKeyStateForTest();

private:
    struct HookConfig {
        bool enabled = true;
        int holdMs = 200;
        bool prefetchOnPress = true;
        bool autoDismissOnLeave = true;
        uint8_t targetVks[8]{};
        uint8_t targetCount = 0;
    };

    struct PopupSnapshot {
        bool visible = false;
        uint64_t showGeneration = 0;
        RectI cardRect{};
        RectI anchorWordRect{};
    };

    static constexpr UINT_PTR kHoldTimerId = 2001;
    static constexpr UINT WM_HOOK_APPLY_CONFIG          = WM_APP + 1;
    static constexpr UINT WM_HOOK_SHUTDOWN              = WM_APP + 2;
    static constexpr UINT WM_HOOK_RESET_KEYS            = WM_APP + 3;
    static constexpr UINT WM_HOOK_RESET_AND_REINSTALL   = WM_APP + 4;

    static int canonicalVk(int vk);
    static HookConfig buildHookConfig(const AppConfig& cfg);

    static LRESULT CALLBACK hookWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK kbProc(int code, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK mouseProc(int code, WPARAM wParam, LPARAM lParam);

    void hookThreadMain(HWND targetCtrlHwnd, HookConfig initialCfg, HANDLE readyEvent, bool* outOk);
    void applyConfigOnHookThread(const HookConfig& cfg);
    void resetKeyStateOnHookThread();
    void resetAndReinstallOnHookThread();
    bool readPopupSnapshotLockFree(PopupSnapshot& out) const;
    bool isTargetVk(int vk) const;
    bool matchesTargetExact() const;
    void clearModSideMask(int canonicalVk);

    uint64_t nowTickMs() const;
    bool isVkPhysicallyDown(int canonicalVk) const;
    POINT getCursorPos() const;
    void postEvent(UINT msg, WPARAM wParam, LPARAM lParam);
    void startOrRestartHoldTimer();
    void killHoldTimer();

    LRESULT handleKey(WPARAM wParam, const KBDLLHOOKSTRUCT* kb);
    LRESULT handleMouse(WPARAM wParam, const MSLLHOOKSTRUCT* ms);
    void pruneStaleKeys(uint64_t now, int skipVk);
    void onHoldTimer();
    void evaluateHoldState(int justPressedVk = 0);
    void cancelPendingHold();

    static std::atomic<HotkeyMonitor*> sInstance_;

    HWND targetCtrlHwnd_ = nullptr;
    const TestHooks* testHooks_ = nullptr;
    std::thread hookThread_;
    std::atomic<DWORD> hookThreadId_{ 0 };
    std::atomic<HWND> hookHwnd_{ nullptr };

    // Pending config handoff (never touched inside kbProc/mouseProc — only on WM_HOOK_APPLY_CONFIG)
    std::mutex cfgMu_;
    HookConfig pendingCfg_{};

    // Lock-free seqlock for popup geometry (written by UI thread, read in ~5ns by mouseProc)
    mutable std::atomic<uint32_t> popupSeq_{ 0 };
    PopupSnapshot popupSnap_{};
    uint64_t popupGenCounter_ = 0;

    // Hook-thread-private state (zero locks, zero heap allocations!)
    HHOOK kbHook_ = nullptr;
    HHOOK mouseHook_ = nullptr;
    HookConfig activeCfg_{};
    std::array<uint64_t, 256> pressedDownAt_{}; // 0 = up, else GetTickCount64() when pressed
    std::array<uint8_t, 4> modSideMask_{};      // Per-side down bits for Ctrl/Shift/Alt/Win
    int pressedCount_ = 0;

    bool holdPending_ = false;
    bool prefetchActive_ = false;
    bool firedThisHold_ = false;
    bool contaminated_ = false;
    POINT holdStartCursor_{};
    uint64_t lastDismissedGen_ = 0;
};

} // namespace hoverdict
