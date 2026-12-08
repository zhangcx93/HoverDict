#pragma once

#include "common/types.h"
#include <windows.h>
#include <array>
#include <cstdint>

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

struct HotkeyOps {
    uint64_t (*nowTickMs)(void* ctx) = nullptr;
    bool (*isVkPhysicallyDown)(void* ctx, int canonicalVk) = nullptr;
    POINT (*getCursorPos)(void* ctx) = nullptr;
    void (*postEvent)(void* ctx, UINT msg, WPARAM wParam, LPARAM lParam) = nullptr;
    void (*setHoldTimer)(void* ctx, UINT delayMs) = nullptr;
    void (*killHoldTimer)(void* ctx) = nullptr;
    bool (*readPopupSnapshot)(void* ctx, PopupSnapshot& out) = nullptr;
    void* ctx = nullptr;
};

// Pure zero-allocation, zero-thread chord/hold and popup-dismiss state machine.
class HotkeyStateMachine {
public:
    static int canonicalVk(int vk);
    static bool isCanonicalVkPhysicallyDownWin32(int vk);
    static HookConfig buildHookConfig(const AppConfig& cfg);

    void reset(const HookConfig& cfg, bool resetDismissGen = false);
    void resetKeys();
    void cancelPendingHold(const HotkeyOps& ops);

    LRESULT handleKey(WPARAM wParam, DWORD vkCode, const HotkeyOps& ops);
    LRESULT handleMouse(WPARAM wParam, POINT pt, DWORD mouseData, const HotkeyOps& ops);
    void onHoldTimer(const HotkeyOps& ops);

private:
    bool isTargetVk(int vk) const;
    bool matchesTargetExact() const;
    void clearModSideMask(int canonicalVk);
    void cancelPrefetch(const HotkeyOps& ops);
    void clearIfNonePressed(const HotkeyOps& ops);
    void tryDismissPopup(DismissReason reason, const HotkeyOps& ops, const POINT* outsidePt = nullptr, bool autoLeave = false);
    void pruneStaleKeys(uint64_t now, int skipVk, const HotkeyOps& ops);
    void evaluateHoldState(int justPressedVk, const HotkeyOps& ops);
    void handleMouseBtn(int vk, bool down, const HotkeyOps& ops);

    HookConfig activeCfg_{};
    std::array<uint64_t, 256> pressedDownAt_{};
    std::array<uint8_t, 4> modSideMask_{};
    int pressedCount_ = 0;
    bool holdPending_ = false;
    bool prefetchActive_ = false;
    bool firedThisHold_ = false;
    bool contaminated_ = false;
    POINT holdStartCursor_{};
    uint64_t lastDismissedGen_ = 0;
};

} // namespace hoverdict
