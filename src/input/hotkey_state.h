#pragma once

#include "input/hotkey_events.h"

#include <array>
#include <cstdint>

namespace hoverdict {

// Pure zero-allocation, zero-thread, 100% cross-platform chord/hold, box-drag intention,
// and popup-dismiss state machine shared identically between Windows and macOS.
class HotkeyStateMachine {
public:
    static constexpr uint32_t kTtsAutoLeaveDelayMs = 1000;

    static int canonicalVk(int vk);
    static HookConfig buildHookConfig(const AppConfig& cfg);

    // Judges whether the drawn screen box represents an intentional paragraph crop vs. an accidental
    // click/swipe with the mouse side button (so Forward/Back click is preserved when it isn't a box).
    static bool isIntentionalCropBox(const RectI& rect, uint32_t dpi, uint64_t durationMs = 200);
    // Lightweight visual activation threshold so normal clicks/horizontal swipes never flicker an overlay.
    static bool shouldShowRegionPreview(const RectI& rect, uint32_t dpi);

    void reset(const HookConfig& cfg, bool resetDismissGen = false);
    void resetKeys();
    void cancelPendingHold(const HotkeyOps& ops);
    void cancelDeferredAutoLeave(const HotkeyOps& ops);
    void cancelActiveRegionDrag(const HotkeyOps& ops);

    // Returns true if the platform hook should swallow this input event.
    bool handleKey(const KeyEvent& ev, const HotkeyOps& ops);
    bool handleMouse(const MouseEvent& ev, const HotkeyOps& ops);
    void onHoldTimer(const HotkeyOps& ops);
    void onDismissTimer(const HotkeyOps& ops);
    void onPopupStateChanged(const HotkeyOps& ops);

    // Cross-platform standby efficiency predicates shared by macOS and Windows hooks:
    // allow disabling high-frequency mouse-move taps / mouse hooks when idle or paused.
    bool isEnabled() const { return activeCfg_.enabled; }
    bool isHoldPending() const { return holdPending_; }
    bool isRegionDragActive() const { return regionDragActive_; }
    bool autoDismissOnLeave() const { return activeCfg_.autoDismissOnLeave; }
    bool hasMouseTriggerConfigured() const;
    bool hasActiveState() const;
    bool needsMouseMoveTracking(const PopupSnapshot& snap) const;
    bool needsKeyDownUpTap(const PopupSnapshot& snap, bool snipActive = false) const;
    bool needsMouseHook(const PopupSnapshot& snap, const HotkeyOps* ops = nullptr) const;
    bool needsMouseButtonTapMac(const PopupSnapshot& snap, const HotkeyOps* ops = nullptr) const;

private:
    bool isTargetVk(int vk) const;
    bool targetHasNonModifierKey() const;
    bool isBlockedByPreHeldMouseButton(const HotkeyOps& ops) const;
    bool canTolerateGameAltUnlockFor(const uint8_t* vks, uint8_t count, const HotkeyOps& ops) const;
    bool hasUnassignedModifierDown(const uint8_t* vks, uint8_t count, bool allowGameAltUnlock = false) const;
    bool isBareMouseDragSuppressed(const HotkeyOps& ops) const;
    bool matchesTargetExact(const HotkeyOps& ops) const;
    bool isParaShortcutVk(int vk) const;
    bool matchesParaShortcutExact(const HotkeyOps& ops) const;
    bool isCaptionShortcutVk(int vk) const;
    bool matchesCaptionShortcutExact() const;
    bool paraDragModifiersDown(const HotkeyOps& ops) const;
    void clearModSideMask(int canonicalVk);
    void cancelPrefetch(const HotkeyOps& ops);
    void clearIfNonePressed(const HotkeyOps& ops);
    bool isCursorInsideAutoLeaveZone(const PopupSnapshot& snap, const PointI& pt) const;
    void tryDismissPopup(DismissReason reason, const HotkeyOps& ops, const PointI* outsidePt = nullptr, bool autoLeave = false);
    void pruneStaleKeys(uint64_t now, int skipVk, const HotkeyOps& ops);
    void evaluateHoldState(int justPressedVk, const HotkeyOps& ops);
    void handleMouseBtn(int vk, bool down, const HotkeyOps& ops);
    bool handleRegionDragBtn(int vk, bool down, PointI pt, const HotkeyOps& ops);

    HookConfig activeCfg_{};
    std::array<uint64_t, 256> pressedDownAt_{};
    std::array<uint8_t, 4> modSideMask_{};
    int pressedCount_ = 0;
    bool holdPending_ = false;
    bool prefetchActive_ = false;
    bool firedThisHold_ = false;
    bool contaminated_ = false;
    PointI holdStartCursor_{};
    uint64_t lastDismissedGen_ = 0;
    uint64_t enteredPopupGen_ = 0;
    uint64_t inCardClickGen_ = 0;
    PointI inCardClickPt_{};
    uint64_t lastTtsHoldGen_ = 0;
    uint64_t dismissTimerGen_ = 0;

    // Region drag state (Mouse5 / Mouse4 / Middle / Alt+RightDrag)
    bool regionDragActive_ = false;
    bool regionDragOverlayShown_ = false;
    bool regionDragCancelled_ = false;
    int regionDragBtnVk_ = 0;
    PointI regionDragStart_{};
    PointI regionDragCur_{};
    uint64_t regionDragStartTick_ = 0;
    uint32_t regionDragDpi_ = 96;
    int64_t regionDragMaxDiagSq_ = 0;

    // Keyboard snip, Live Caption & non-modifier lookup shortcut swallow state
    int swallowedTargetKeyVk_ = 0;
    bool paraShortcutFired_ = false;
    int swallowedParaKeyVk_ = 0;
    bool captionShortcutFired_ = false;
    int swallowedCaptionKeyVk_ = 0;
    bool swallowedEscapeKey_ = false;
};

} // namespace hoverdict
