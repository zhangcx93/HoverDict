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
constexpr UINT WM_APP_HOOK_REGION_UPDATE   = WM_APP + 125; // wParam = pack(left,top), lParam = pack(right,bottom)
constexpr UINT WM_APP_HOOK_REGION_COMMIT   = WM_APP + 126; // wParam = pack(left,top), lParam = pack(right,bottom)
constexpr UINT WM_APP_HOOK_REGION_CANCEL   = WM_APP + 127;
constexpr UINT WM_APP_HOOK_SNIP_START      = WM_APP + 128; // Instant keyboard snip trigger (0ms delay)

// Magic dwExtraInfo tag placed on synthetic mouse clicks replayed when a drag did not form a box,
// so WH_MOUSE_LL passes our replayed click straight through to the foreground app.
constexpr ULONG_PTR kReplayMouseExtraInfo = 0x48445250ULL; // "HDRP"

static_assert(sizeof(WPARAM) == 8 && sizeof(LPARAM) == 8, "64-bit Windows required for packed RectI messages");

inline WPARAM packRectLeftTop(const RectI& r) {
    return (static_cast<WPARAM>(static_cast<uint32_t>(r.left)) << 32) |
            static_cast<WPARAM>(static_cast<uint32_t>(r.top));
}

inline LPARAM packRectRightBottom(const RectI& r) {
    return static_cast<LPARAM>((static_cast<uint64_t>(static_cast<uint32_t>(r.right)) << 32) |
                                static_cast<uint64_t>(static_cast<uint32_t>(r.bottom)));
}

inline RectI unpackHookRect(WPARAM wp, LPARAM lp) {
    const uint64_t w = static_cast<uint64_t>(wp);
    const uint64_t l = static_cast<uint64_t>(lp);
    return {
        static_cast<int32_t>(static_cast<uint32_t>(w >> 32)),
        static_cast<int32_t>(static_cast<uint32_t>(w & 0xFFFFFFFFULL)),
        static_cast<int32_t>(static_cast<uint32_t>(l >> 32)),
        static_cast<int32_t>(static_cast<uint32_t>(l & 0xFFFFFFFFULL))
    };
}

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

    // Region / paragraph translation triggers (0ms hold delay)
    bool paragraphEnabled = true;
    uint8_t paraDragBtnVk = 0;      // VK_XBUTTON2 / VK_XBUTTON1 / VK_MBUTTON / VK_RBUTTON (0 = off)
    uint8_t paraDragModVks[4]{};    // Optional modifiers required at button-down (e.g. VK_MENU for Alt+RightDrag)
    uint8_t paraDragModCount = 0;
    uint8_t paraShortcutVks[8]{};   // Instant keyboard snip trigger (e.g. Ctrl+Shift+Q)
    uint8_t paraShortcutCount = 0;
};

struct PopupSnapshot {
    bool visible = false;
    uint64_t showGeneration = 0;
    RectI cardRect{};
    RectI anchorWordRect{};
    bool pinned = false;
    bool requireEnterBeforeAutoLeave = false;
};

struct HotkeyOps {
    uint64_t (*nowTickMs)(void* ctx) = nullptr;
    bool (*isVkPhysicallyDown)(void* ctx, int canonicalVk) = nullptr;
    POINT (*getCursorPos)(void* ctx) = nullptr;
    void (*postEvent)(void* ctx, UINT msg, WPARAM wParam, LPARAM lParam) = nullptr;
    void (*setHoldTimer)(void* ctx, UINT delayMs) = nullptr;
    void (*killHoldTimer)(void* ctx) = nullptr;
    bool (*readPopupSnapshot)(void* ctx, PopupSnapshot& out) = nullptr;
    uint32_t (*getDpiAtPoint)(void* ctx, POINT pt) = nullptr;
    void (*replayMouseClick)(void* ctx, int mouseVk) = nullptr;
    void* ctx = nullptr;
};

// Pure zero-allocation, zero-thread chord/hold, box-drag intention, and popup-dismiss state machine.
class HotkeyStateMachine {
public:
    static int canonicalVk(int vk);
    static bool isCanonicalVkPhysicallyDownWin32(int vk);
    static HookConfig buildHookConfig(const AppConfig& cfg);

    // Judges whether the drawn screen box represents an intentional paragraph crop vs. an accidental
    // click/swipe with the mouse side button (so Forward/Back click is preserved when it isn't a box).
    static bool isIntentionalCropBox(const RectI& rect, uint32_t dpi, uint64_t durationMs = 200);
    // Lightweight visual activation threshold so normal clicks/horizontal swipes never flicker an overlay.
    static bool shouldShowRegionPreview(const RectI& rect, uint32_t dpi);

    void reset(const HookConfig& cfg, bool resetDismissGen = false);
    void resetKeys();
    void cancelPendingHold(const HotkeyOps& ops);
    void cancelActiveRegionDrag(const HotkeyOps& ops);

    LRESULT handleKey(WPARAM wParam, DWORD vkCode, const HotkeyOps& ops);
    LRESULT handleMouse(WPARAM wParam, POINT pt, DWORD mouseData, const HotkeyOps& ops);
    void onHoldTimer(const HotkeyOps& ops);

private:
    bool isTargetVk(int vk) const;
    bool matchesTargetExact() const;
    bool isParaShortcutVk(int vk) const;
    bool matchesParaShortcutExact() const;
    bool paraDragModifiersDown(const HotkeyOps& ops) const;
    void clearModSideMask(int canonicalVk);
    void cancelPrefetch(const HotkeyOps& ops);
    void clearIfNonePressed(const HotkeyOps& ops);
    void tryDismissPopup(DismissReason reason, const HotkeyOps& ops, const POINT* outsidePt = nullptr, bool autoLeave = false);
    void pruneStaleKeys(uint64_t now, int skipVk, const HotkeyOps& ops);
    void evaluateHoldState(int justPressedVk, const HotkeyOps& ops);
    void handleMouseBtn(int vk, bool down, const HotkeyOps& ops);
    LRESULT handleRegionDragBtn(int vk, bool down, POINT pt, const HotkeyOps& ops);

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
    uint64_t enteredPopupGen_ = 0;

    // Region drag state (Mouse5 / Mouse4 / Middle / Alt+RightDrag)
    bool regionDragActive_ = false;
    bool regionDragOverlayShown_ = false;
    bool regionDragCancelled_ = false;
    int regionDragBtnVk_ = 0;
    POINT regionDragStart_{};
    POINT regionDragCur_{};
    uint64_t regionDragStartTick_ = 0;
    uint32_t regionDragDpi_ = 96;
    int64_t regionDragMaxDiagSq_ = 0;

    // Keyboard snip shortcut state
    bool paraShortcutFired_ = false;
    int swallowedParaKeyVk_ = 0;
};

} // namespace hoverdict
