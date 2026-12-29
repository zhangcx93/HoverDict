#include "input/hotkey_state.h"
#include "platform/platform.h"

#include <algorithm>
#include <cmath>

namespace hoverdict {

namespace {

struct ModifierFamily {
    int canonical;
    int left;
    int right;
    bool hasGeneric;
};

constexpr ModifierFamily kModFamilies[4] = {
    { KeyCode::Control, KeyCode::LControl, KeyCode::RControl, true  },
    { KeyCode::Shift,   KeyCode::LShift,   KeyCode::RShift,   true  },
    { KeyCode::Alt,     KeyCode::LAlt,     KeyCode::RAlt,     true  },
    { KeyCode::Super,   KeyCode::Super,    KeyCode::RSuper,   false },
};

int modifierGroupIndex(int canonicalVk) {
    for (int i = 0; i < 4; ++i) {
        if (kModFamilies[i].canonical == canonicalVk) return i;
    }
    return -1;
}

uint8_t modifierSideBit(int rawVk) {
    for (const auto& f : kModFamilies) {
        if (rawVk == f.left) return 0x01;
        if (rawVk == f.right) return 0x02;
        if (f.hasGeneric && rawVk == f.canonical) return 0x04;
    }
    return 0;
}

bool isIgnorableAuxVk(int vk) {
    switch (vk) {
        case KeyCode::VendorMax: case KeyCode::Packet: case KeyCode::ProcessKey: case KeyCode::NoName:
        case KeyCode::Kana: case KeyCode::ImeOn: case KeyCode::Junja: case KeyCode::Final:
        case KeyCode::Kanji: case KeyCode::ImeOff: case KeyCode::Convert: case KeyCode::NonConvert:
        case KeyCode::Accept: case KeyCode::ModeChange:
            return true;
        default: return false;
    }
}

bool isMouseButtonVk(int vk) {
    return vk == KeyCode::LButton || vk == KeyCode::RButton || vk == KeyCode::MButton ||
           vk == KeyCode::XButton1 || vk == KeyCode::XButton2;
}

bool hasAnyPressedMouseButton(const std::array<uint64_t, 256>& downAt) {
    return downAt[KeyCode::LButton] != 0 || downAt[KeyCode::RButton] != 0 ||
           downAt[KeyCode::MButton] != 0 || downAt[KeyCode::XButton1] != 0 ||
           downAt[KeyCode::XButton2] != 0;
}

bool chordNeedsIdleKeyTap(const uint8_t* vks, uint8_t count) {
    bool hasNonMouseKey = false;
    for (uint8_t i = 0; i < count; ++i) {
        if (modifierGroupIndex(vks[i]) >= 0) return false;
        if (!isMouseButtonVk(vks[i])) hasNonMouseKey = true;
    }
    return hasNonMouseKey;
}

bool isSupportedDragMouseVk(int vk) {
    return vk == KeyCode::XButton2 || vk == KeyCode::XButton1 ||
           vk == KeyCode::MButton  || vk == KeyCode::RButton;
}

bool isAutoLeaveSuppressedByCursorLock(const HotkeyOps& ops, const PointI* pt) {
    if (ops.isCursorVisible && !ops.isCursorVisible(ops.ctx)) return true;
    if (pt && ops.isCursorCenterWarp && ops.isCursorCenterWarp(ops.ctx, *pt)) return true;
    return false;
}

bool isLookupSuppressedByHiddenGameCursor(const HotkeyOps& ops) {
    return (ops.isFullscreenGameActive && ops.isFullscreenGameActive(ops.ctx)) &&
           (ops.isCursorVisible && !ops.isCursorVisible(ops.ctx));
}

bool isSystemAltComboConflictVk(int vk) {
    return vk == KeyCode::Tab || vk == 0x0D /* VK_RETURN */ ||
           vk == KeyCode::Escape || vk == KeyCode::Space ||
           vk == (KeyCode::F1 + 3) /* VK_F4 */;
}

uint64_t safeNow(const HotkeyOps& ops) {
    uint64_t t = ops.nowTickMs ? ops.nowTickMs(ops.ctx) : platform::monotonicMs();
    return t == 0 ? 1ULL : t;
}

uint32_t safeDpi(const HotkeyOps& ops, PointI pt) {
    uint32_t d = ops.getDpiAtPoint ? ops.getDpiAtPoint(ops.ctx, pt) : 96u;
    return d >= 72u ? d : 96u;
}

RectI normalizePointsToRect(PointI a, PointI b) {
    return { std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y) };
}

void emitEvent(const HotkeyOps& ops, const HookEvent& ev) {
    if (ops.postEvent) ops.postEvent(ops.ctx, ev);
}

void emitSimpleEvent(const HotkeyOps& ops, HookEventKind kind) {
    HookEvent ev{}; ev.kind = kind; emitEvent(ops, ev);
}

} // namespace

int HotkeyStateMachine::canonicalVk(int vk) {
    for (const auto& f : kModFamilies) {
        if (vk == f.left || vk == f.right) return f.canonical;
    }
    return vk;
}

HookConfig HotkeyStateMachine::buildHookConfig(const AppConfig& cfg) {
    HookConfig hc{};
    hc.enabled = cfg.enabled;
    hc.holdMs = std::clamp(cfg.holdMs, 50, 2000);
    hc.prefetchOnPress = cfg.shouldPrefetchOnPress();
    hc.autoDismissOnLeave = cfg.autoDismissOnLeave;
    auto addUniqueVk = [](uint8_t* dst, uint8_t& cnt, uint8_t cap, int c) {
        if (c <= 0 || c >= 256 || cnt >= cap) return;
        for (uint8_t i = 0; i < cnt; ++i) if (dst[i] == static_cast<uint8_t>(c)) return;
        dst[cnt++] = static_cast<uint8_t>(c);
    };
    for (int vk : cfg.shortcutVks) addUniqueVk(hc.targetVks, hc.targetCount, 8, canonicalVk(vk));
    if (hc.targetCount == 0) {
        hc.targetVks[0] = KeyCode::Control;
        hc.targetVks[1] = KeyCode::Shift;
        hc.targetVks[2] = KeyCode::Alt;
        hc.targetCount = 3;
    }

    hc.paragraphEnabled = cfg.paragraphTranslateEnabled;
    bool sawLeftDragBtn = false;
    for (int vk : cfg.paragraphDragVks) {
        int c = canonicalVk(vk);
        if (c <= 0 || c >= 256) continue;
        if (isSupportedDragMouseVk(c)) {
            if (hc.paraDragBtnVk == 0) hc.paraDragBtnVk = static_cast<uint8_t>(c);
        } else if (c == KeyCode::LButton) {
            sawLeftDragBtn = true;
        } else if (modifierGroupIndex(c) >= 0) {
            addUniqueVk(hc.paraDragModVks, hc.paraDragModCount, 4, c);
        }
    }
    // Allow Left-Click Drag ONLY when paired with >= 1 modifier key (e.g. Alt/Option + Left-Click Drag on touchpads).
    // Bare Left-Click is never accepted as a drag trigger so normal clicking & text selection stay untouched.
    if (hc.paraDragBtnVk == 0 && sawLeftDragBtn && hc.paraDragModCount >= 1) {
        hc.paraDragBtnVk = static_cast<uint8_t>(KeyCode::LButton);
    }
    for (int vk : cfg.paragraphShortcutVks) addUniqueVk(hc.paraShortcutVks, hc.paraShortcutCount, 8, canonicalVk(vk));
    for (int vk : cfg.captionShortcutVks) addUniqueVk(hc.captionShortcutVks, hc.captionShortcutCount, 8, canonicalVk(vk));
    return hc;
}

bool HotkeyStateMachine::isIntentionalCropBox(const RectI& rect, uint32_t dpi, uint64_t durationMs) {
    if (rect.empty()) return false;
    const float scale = std::max(1.0f, static_cast<float>(dpi) / 96.0f);
    const float wDip = static_cast<float>(rect.width()) / scale;
    const float hDip = static_cast<float>(rect.height()) / scale;
    const float areaDip = wDip * hDip;

    if (wDip < 36.0f || hDip < 18.0f) return false;
    if (areaDip < 1200.0f) return false;

    if (durationMs > 0 && durationMs < 75ULL && areaDip < 3600.0f) return false;
    return true;
}

bool HotkeyStateMachine::shouldShowRegionPreview(const RectI& rect, uint32_t dpi) {
    if (rect.empty()) return false;
    const float scale = std::max(1.0f, static_cast<float>(dpi) / 96.0f);
    const float wDip = static_cast<float>(rect.width()) / scale;
    const float hDip = static_cast<float>(rect.height()) / scale;
    return (wDip >= 16.0f && hDip >= 10.0f);
}

void HotkeyStateMachine::reset(const HookConfig& cfg, bool resetDismissGen) {
    activeCfg_ = cfg;
    resetKeys();
    holdPending_ = prefetchActive_ = false;
    holdStartCursor_ = {};
    regionDragActive_ = regionDragOverlayShown_ = regionDragCancelled_ = false;
    regionDragBtnVk_ = 0;
    regionDragMaxDiagSq_ = 0;
    if (resetDismissGen) {
        lastDismissedGen_ = enteredPopupGen_ = inCardClickGen_ = 0;
        inCardClickPt_ = {};
    }
    lastTtsHoldGen_ = dismissTimerGen_ = 0;
}

void HotkeyStateMachine::resetKeys() {
    pressedDownAt_.fill(0);
    modSideMask_.fill(0);
    pressedCount_ = 0;
    firedThisHold_ = contaminated_ = false;
    swallowedTargetKeyVk_ = swallowedParaKeyVk_ = swallowedCaptionKeyVk_ = 0;
    paraShortcutFired_ = captionShortcutFired_ = swallowedEscapeKey_ = false;
}

void HotkeyStateMachine::cancelActiveRegionDrag(const HotkeyOps& ops) {
    if (!regionDragActive_) return;
    const bool hadOverlay = regionDragOverlayShown_;
    regionDragActive_ = regionDragOverlayShown_ = regionDragCancelled_ = false;
    regionDragBtnVk_ = 0;
    regionDragMaxDiagSq_ = 0;
    if (hadOverlay) emitSimpleEvent(ops, HookEventKind::RegionCancel);
}

bool HotkeyStateMachine::isTargetVk(int vk) const {
    if (vk <= 0 || vk >= 256) return false;
    for (uint8_t i = 0; i < activeCfg_.targetCount; ++i) {
        if (activeCfg_.targetVks[i] == static_cast<uint8_t>(vk)) return true;
    }
    return false;
}

bool HotkeyStateMachine::targetHasNonModifierKey() const {
    for (uint8_t i = 0; i < activeCfg_.targetCount; ++i) {
        const int vk = activeCfg_.targetVks[i];
        if (modifierGroupIndex(vk) < 0 && !isMouseButtonVk(vk)) return true;
    }
    return false;
}

bool HotkeyStateMachine::isBlockedByPreHeldMouseButton(const HotkeyOps& ops) const {
    for (uint8_t i = 0; i < activeCfg_.targetCount; ++i) {
        if (isMouseButtonVk(activeCfg_.targetVks[i])) return false;
    }
    return ops.isVkPhysicallyDown &&
           (ops.isVkPhysicallyDown(ops.ctx, KeyCode::LButton) ||
            ops.isVkPhysicallyDown(ops.ctx, KeyCode::RButton));
}

bool HotkeyStateMachine::canTolerateGameAltUnlockFor(const uint8_t* vks, uint8_t count, const HotkeyOps& ops) const {
    if (!ops.isFullscreenGameActive || !ops.isFullscreenGameActive(ops.ctx)) return false;
    if (count == 0) return false;
    for (uint8_t i = 0; i < count; ++i) {
        if (vks[i] == static_cast<uint8_t>(KeyCode::Alt)) return false;
    }
    if (count == 1 && modifierGroupIndex(vks[0]) >= 0) return false;
    const uint64_t altDownAt = pressedDownAt_[KeyCode::Alt];
    if (altDownAt == 0) return false;
    for (uint8_t i = 0; i < count; ++i) {
        const int tvk = vks[i];
        if (isSystemAltComboConflictVk(tvk)) return false;
        const uint64_t tDown = pressedDownAt_[tvk];
        if (tDown != 0 && altDownAt > tDown) return false;
    }
    return true;
}

bool HotkeyStateMachine::hasUnassignedModifierDown(const uint8_t* vks, uint8_t count, bool allowGameAltUnlock) const {
    for (const auto& f : kModFamilies) {
        if (pressedDownAt_[f.canonical] == 0) continue;
        if (allowGameAltUnlock && f.canonical == KeyCode::Alt) continue;
        bool assigned = false;
        for (uint8_t i = 0; i < count; ++i) {
            if (vks[i] == static_cast<uint8_t>(f.canonical)) { assigned = true; break; }
        }
        if (!assigned) return true;
    }
    return false;
}

bool HotkeyStateMachine::isBareMouseDragSuppressed(const HotkeyOps& ops) const {
    if (!activeCfg_.paragraphEnabled || activeCfg_.paraDragBtnVk == 0 || activeCfg_.paraDragModCount > 0) {
        return false;
    }
    if (ops.isFullscreenGameActive && ops.isFullscreenGameActive(ops.ctx)) return true;
    if (ops.isCursorVisible && !ops.isCursorVisible(ops.ctx)) return true;
    return false;
}

bool HotkeyStateMachine::hasMouseTriggerConfigured() const {
    if (!activeCfg_.enabled) return false;
    if (activeCfg_.paragraphEnabled && activeCfg_.paraDragBtnVk != 0) return true;
    for (uint8_t i = 0; i < activeCfg_.targetCount; ++i) {
        if (isMouseButtonVk(activeCfg_.targetVks[i])) return true;
    }
    return false;
}

bool HotkeyStateMachine::hasActiveState() const {
    return pressedCount_ > 0 || holdPending_ || prefetchActive_ || regionDragActive_ ||
           firedThisHold_ || contaminated_ || swallowedTargetKeyVk_ != 0 ||
           swallowedParaKeyVk_ != 0 || swallowedCaptionKeyVk_ != 0 ||
           swallowedEscapeKey_ || paraShortcutFired_ || captionShortcutFired_;
}

bool HotkeyStateMachine::needsMouseMoveTracking(const PopupSnapshot& snap) const {
    if (!activeCfg_.enabled) return false;
    return holdPending_ || regionDragActive_ ||
           (snap.visible && !snap.pinned && activeCfg_.autoDismissOnLeave);
}

bool HotkeyStateMachine::needsKeyDownUpTap(const PopupSnapshot& snap, bool snipActive) const {
    if (!activeCfg_.enabled) return false;
    if (pressedCount_ > 0 || holdPending_ || regionDragActive_ || snipActive) return true;
    if (swallowedTargetKeyVk_ != 0 || swallowedParaKeyVk_ != 0 ||
        swallowedCaptionKeyVk_ != 0 || swallowedEscapeKey_) return true;
    if (snap.visible && !snap.pinned) return true;
    return chordNeedsIdleKeyTap(activeCfg_.targetVks, activeCfg_.targetCount) ||
           (activeCfg_.paragraphEnabled &&
            chordNeedsIdleKeyTap(activeCfg_.paraShortcutVks, activeCfg_.paraShortcutCount)) ||
           chordNeedsIdleKeyTap(activeCfg_.captionShortcutVks, activeCfg_.captionShortcutCount);
}

bool HotkeyStateMachine::needsMouseHook(const PopupSnapshot& snap, const HotkeyOps* ops) const {
    if (!activeCfg_.enabled) return false;
    if (snap.visible || holdPending_ || regionDragActive_ || hasAnyPressedMouseButton(pressedDownAt_)) {
        return true;
    }
    bool targetHasMouse = false, targetKeysAllDown = true;
    for (uint8_t i = 0; i < activeCfg_.targetCount; ++i) {
        const int vk = activeCfg_.targetVks[i];
        if (isMouseButtonVk(vk)) targetHasMouse = true;
        else if (pressedDownAt_[vk] == 0) targetKeysAllDown = false;
    }
    if (targetHasMouse && targetKeysAllDown) return true;
    if (activeCfg_.paragraphEnabled && activeCfg_.paraDragBtnVk != 0) {
        if (ops && isBareMouseDragSuppressed(*ops)) return false;
        for (uint8_t i = 0; i < activeCfg_.paraDragModCount; ++i) {
            if (pressedDownAt_[activeCfg_.paraDragModVks[i]] == 0) return false;
        }
        return true;
    }
    return false;
}

bool HotkeyStateMachine::needsMouseButtonTapMac(const PopupSnapshot& snap, const HotkeyOps* ops) const {
    PopupSnapshot macSnap = snap;
    if (macSnap.pinned) macSnap.visible = false;
    return needsMouseHook(macSnap, ops);
}

bool HotkeyStateMachine::matchesTargetExact(const HotkeyOps& ops) const {
    if (activeCfg_.targetCount == 0) return false;
    if (activeCfg_.targetCount == 1 && modifierGroupIndex(activeCfg_.targetVks[0]) >= 0) {
        return pressedCount_ == 1 && pressedDownAt_[activeCfg_.targetVks[0]] != 0;
    }
    if (hasUnassignedModifierDown(activeCfg_.targetVks, activeCfg_.targetCount,
                                  canTolerateGameAltUnlockFor(activeCfg_.targetVks, activeCfg_.targetCount, ops))) {
        return false;
    }
    for (uint8_t i = 0; i < activeCfg_.targetCount; ++i) {
        if (pressedDownAt_[activeCfg_.targetVks[i]] == 0) return false;
    }
    return true;
}

bool HotkeyStateMachine::isParaShortcutVk(int vk) const {
    if (vk <= 0 || vk >= 256) return false;
    for (uint8_t i = 0; i < activeCfg_.paraShortcutCount; ++i) {
        if (activeCfg_.paraShortcutVks[i] == static_cast<uint8_t>(vk)) return true;
    }
    return false;
}

bool HotkeyStateMachine::matchesParaShortcutExact(const HotkeyOps& ops) const {
    if (!activeCfg_.enabled || !activeCfg_.paragraphEnabled || activeCfg_.paraShortcutCount == 0) return false;
    if (hasUnassignedModifierDown(activeCfg_.paraShortcutVks, activeCfg_.paraShortcutCount,
                                  canTolerateGameAltUnlockFor(activeCfg_.paraShortcutVks, activeCfg_.paraShortcutCount, ops))) {
        return false;
    }
    for (uint8_t i = 0; i < activeCfg_.paraShortcutCount; ++i) {
        if (pressedDownAt_[activeCfg_.paraShortcutVks[i]] == 0) return false;
    }
    return true;
}

bool HotkeyStateMachine::isCaptionShortcutVk(int vk) const {
    if (vk <= 0 || vk >= 256) return false;
    for (uint8_t i = 0; i < activeCfg_.captionShortcutCount; ++i) {
        if (activeCfg_.captionShortcutVks[i] == static_cast<uint8_t>(vk)) return true;
    }
    return false;
}

bool HotkeyStateMachine::matchesCaptionShortcutExact() const {
    if (!activeCfg_.enabled || activeCfg_.captionShortcutCount == 0) return false;
    if (hasUnassignedModifierDown(activeCfg_.captionShortcutVks, activeCfg_.captionShortcutCount)) return false;
    for (uint8_t i = 0; i < activeCfg_.captionShortcutCount; ++i) {
        if (pressedDownAt_[activeCfg_.captionShortcutVks[i]] == 0) return false;
    }
    return true;
}

bool HotkeyStateMachine::paraDragModifiersDown(const HotkeyOps& ops) const {
    for (uint8_t i = 0; i < activeCfg_.paraDragModCount; ++i) {
        int modVk = activeCfg_.paraDragModVks[i];
        bool down = (pressedDownAt_[modVk] != 0) ||
                    (ops.isVkPhysicallyDown && ops.isVkPhysicallyDown(ops.ctx, modVk));
        if (!down) return false;
    }
    return true;
}

void HotkeyStateMachine::clearModSideMask(int canonical) {
    int grp = modifierGroupIndex(canonical);
    if (grp >= 0) modSideMask_[grp] = 0;
}

void HotkeyStateMachine::cancelPrefetch(const HotkeyOps& ops) {
    if (prefetchActive_) {
        prefetchActive_ = false;
        emitSimpleEvent(ops, HookEventKind::CancelPrefetch);
    }
}

void HotkeyStateMachine::cancelPendingHold(const HotkeyOps& ops) {
    if (holdPending_) {
        if (ops.killHoldTimer) ops.killHoldTimer(ops.ctx);
        holdPending_ = false;
    }
    cancelPrefetch(ops);
}

void HotkeyStateMachine::cancelDeferredAutoLeave(const HotkeyOps& ops) {
    if (dismissTimerGen_ != 0) {
        if (ops.killDismissTimer) ops.killDismissTimer(ops.ctx);
        dismissTimerGen_ = 0;
    }
    lastTtsHoldGen_ = 0;
}

void HotkeyStateMachine::clearIfNonePressed(const HotkeyOps& ops) {
    if (pressedCount_ <= 0) {
        pressedCount_ = 0;
        cancelPendingHold(ops);
        firedThisHold_ = contaminated_ = false;
    }
}

bool HotkeyStateMachine::isCursorInsideAutoLeaveZone(const PopupSnapshot& snap, const PointI& pt) const {
    if (snap.cardRect.empty()) return true;
    constexpr int kGrace = 44;
    RectI zone = snap.cardRect;
    if (snap.requireEnterBeforeAutoLeave) {
        if (enteredPopupGen_ != snap.showGeneration) return true;
    } else if (!snap.anchorWordRect.empty()) {
        zone = { std::min(zone.left, snap.anchorWordRect.left), std::min(zone.top, snap.anchorWordRect.top),
                 std::max(zone.right, snap.anchorWordRect.right), std::max(zone.bottom, snap.anchorWordRect.bottom) };
    }
    if (inCardClickGen_ == snap.showGeneration) {
        zone = { std::min(zone.left, inCardClickPt_.x), std::min(zone.top, inCardClickPt_.y),
                 std::max(zone.right, inCardClickPt_.x), std::max(zone.bottom, inCardClickPt_.y) };
    }
    return zone.contains(pt.x, pt.y, kGrace, kGrace);
}

void HotkeyStateMachine::onPopupStateChanged(const HotkeyOps& ops) {
    PopupSnapshot snap;
    if (!ops.readPopupSnapshot || !ops.readPopupSnapshot(ops.ctx, snap) ||
        !snap.visible || snap.pinned || !activeCfg_.enabled || !activeCfg_.autoDismissOnLeave) {
        cancelDeferredAutoLeave(ops);
        return;
    }
    if (dismissTimerGen_ != 0 && dismissTimerGen_ != snap.showGeneration) {
        if (ops.killDismissTimer) ops.killDismissTimer(ops.ctx);
        dismissTimerGen_ = 0;
    }
    if (lastTtsHoldGen_ != 0 && lastTtsHoldGen_ != snap.showGeneration) lastTtsHoldGen_ = 0;

    if (snap.ttsHoldAutoLeave) {
        if (dismissTimerGen_ != 0) {
            if (ops.killDismissTimer) ops.killDismissTimer(ops.ctx);
            dismissTimerGen_ = 0;
        }
        lastTtsHoldGen_ = snap.showGeneration;
        return;
    }

    // Sentence TTS just finished for this visible popup: hold 1s if cursor is outside, else 0 timers.
    if (lastTtsHoldGen_ == snap.showGeneration) {
        lastTtsHoldGen_ = 0;
        if (!snap.cardRect.empty() && snap.showGeneration != lastDismissedGen_) {
            const PointI cur = ops.getCursorPos ? ops.getCursorPos(ops.ctx) : PointI{};
            if (!isCursorInsideAutoLeaveZone(snap, cur)) {
                dismissTimerGen_ = snap.showGeneration;
                if (ops.setDismissTimer) ops.setDismissTimer(ops.ctx, kTtsAutoLeaveDelayMs);
            }
        }
    }
}

void HotkeyStateMachine::onDismissTimer(const HotkeyOps& ops) {
    if (ops.killDismissTimer) ops.killDismissTimer(ops.ctx);
    const uint64_t armedGen = dismissTimerGen_;
    dismissTimerGen_ = 0;
    if (armedGen == 0 || !activeCfg_.enabled || !activeCfg_.autoDismissOnLeave) return;

    PopupSnapshot snap;
    if (!ops.readPopupSnapshot || !ops.readPopupSnapshot(ops.ctx, snap) ||
        !snap.visible || snap.showGeneration != armedGen ||
        snap.showGeneration == lastDismissedGen_ || snap.pinned || snap.ttsHoldAutoLeave) {
        return;
    }
    const PointI cur = ops.getCursorPos ? ops.getCursorPos(ops.ctx) : PointI{};
    if (isCursorInsideAutoLeaveZone(snap, cur) || isAutoLeaveSuppressedByCursorLock(ops, &cur)) return;

    lastDismissedGen_ = snap.showGeneration;
    HookEvent ev{};
    ev.kind = HookEventKind::Dismiss;
    ev.dismissReason = DismissReason::AutoLeave;
    emitEvent(ops, ev);
}

void HotkeyStateMachine::tryDismissPopup(DismissReason reason, const HotkeyOps& ops,
                                         const PointI* pt, bool autoLeave) {
    PopupSnapshot snap;
    if (!ops.readPopupSnapshot || !ops.readPopupSnapshot(ops.ctx, snap) ||
        !snap.visible || snap.showGeneration == lastDismissedGen_) {
        if (!snap.visible) cancelDeferredAutoLeave(ops);
        return;
    }
    if (dismissTimerGen_ != 0 && dismissTimerGen_ != snap.showGeneration) {
        if (ops.killDismissTimer) ops.killDismissTimer(ops.ctx);
        dismissTimerGen_ = 0;
    }
    if (lastTtsHoldGen_ != 0 && lastTtsHoldGen_ != snap.showGeneration) lastTtsHoldGen_ = 0;
    if (pt && !snap.cardRect.empty() && snap.cardRect.contains(pt->x, pt->y)) {
        enteredPopupGen_ = snap.showGeneration;
        if (autoLeave && inCardClickGen_ == snap.showGeneration) inCardClickGen_ = 0;
    } else if (autoLeave && pt && !snap.cardRect.empty() && inCardClickGen_ == snap.showGeneration) {
        // Ratchet post-click bridge toward shrunk card: safe on rest/jitter, clears on re-entry, dismisses on move-away.
        if (inCardClickPt_.x < snap.cardRect.left && pt->x > inCardClickPt_.x) inCardClickPt_.x = std::min(snap.cardRect.left, pt->x);
        else if (inCardClickPt_.x > snap.cardRect.right && pt->x < inCardClickPt_.x) inCardClickPt_.x = std::max(snap.cardRect.right, pt->x);
        if (inCardClickPt_.y < snap.cardRect.top && pt->y > inCardClickPt_.y) inCardClickPt_.y = std::min(snap.cardRect.top, pt->y);
        else if (inCardClickPt_.y > snap.cardRect.bottom && pt->y < inCardClickPt_.y) inCardClickPt_.y = std::max(snap.cardRect.bottom, pt->y);
    }
    if (snap.pinned) { cancelDeferredAutoLeave(ops); return; }
    if (autoLeave) {
        if (snap.cardRect.empty()) return;
        if ((!pt) || isCursorInsideAutoLeaveZone(snap, *pt)) {
            if (dismissTimerGen_ != 0) {
                if (ops.killDismissTimer) ops.killDismissTimer(ops.ctx);
                dismissTimerGen_ = 0;
            }
            return;
        }
        if (isAutoLeaveSuppressedByCursorLock(ops, pt)) return;
        if (snap.ttsHoldAutoLeave) {
            if (dismissTimerGen_ != 0) {
                if (ops.killDismissTimer) ops.killDismissTimer(ops.ctx);
                dismissTimerGen_ = 0;
            }
            lastTtsHoldGen_ = snap.showGeneration;
            return;
        }
        if (dismissTimerGen_ == snap.showGeneration) return;
    } else if (pt && snap.cardRect.contains(pt->x, pt->y, 2, 2)) {
        if (reason == DismissReason::ClickOutside) { inCardClickGen_ = snap.showGeneration; inCardClickPt_ = *pt; }
        if (dismissTimerGen_ != 0) {
            if (ops.killDismissTimer) ops.killDismissTimer(ops.ctx);
            dismissTimerGen_ = 0;
        }
        return;
    }
    cancelDeferredAutoLeave(ops);
    lastDismissedGen_ = snap.showGeneration;
    HookEvent ev{};
    ev.kind = HookEventKind::Dismiss;
    ev.dismissReason = reason;
    emitEvent(ops, ev);
}

void HotkeyStateMachine::pruneStaleKeys(uint64_t now, int skipVk, const HotkeyOps& ops) {
    if (pressedCount_ <= 0) { pressedCount_ = 0; return; }
    for (int vk = 1; vk < 256; ++vk) {
        uint64_t t = pressedDownAt_[vk];
        if (t != 0 && vk != skipVk && now >= t && (now - t) > 250ULL &&
            ops.isVkPhysicallyDown && !ops.isVkPhysicallyDown(ops.ctx, vk)) {
            pressedDownAt_[vk] = 0;
            clearModSideMask(vk);
            --pressedCount_;
        }
    }
    clearIfNonePressed(ops);
}

void HotkeyStateMachine::evaluateHoldState(int justPressedVk, const HotkeyOps& ops) {
    if (!activeCfg_.enabled) { cancelPendingHold(ops); return; }
    pruneStaleKeys(safeNow(ops), justPressedVk, ops);
    if (pressedCount_ <= 0) { clearIfNonePressed(ops); return; }

    if (!contaminated_ && !firedThisHold_ && matchesTargetExact(ops) && !isBlockedByPreHeldMouseButton(ops)) {
        const bool hiddenGameCursor = isLookupSuppressedByHiddenGameCursor(ops);
        // Only allow arming a hold timer while the game cursor is currently hidden for multi-key Alt
        // chords (e.g. Ctrl+Shift+Alt in Genshin where Alt reveals the cursor ~30ms after keydown);
        // single-key Hold Alt must not arm from 3D mouselook so unlocking Genshin's cursor never misfires.
        if (hiddenGameCursor && !(isTargetVk(KeyCode::Alt) && activeCfg_.targetCount >= 2)) {
            cancelPendingHold(ops);
            return;
        }
        if (!holdPending_) {
            holdStartCursor_ = ops.getCursorPos ? ops.getCursorPos(ops.ctx) : PointI{};
            holdPending_ = true;
            if (ops.setHoldTimer) ops.setHoldTimer(ops.ctx, static_cast<uint32_t>(activeCfg_.holdMs));
            if (activeCfg_.prefetchOnPress && !prefetchActive_ && !hiddenGameCursor) {
                prefetchActive_ = true;
                HookEvent ev{};
                ev.kind = HookEventKind::Prefetch;
                ev.point = holdStartCursor_;
                emitEvent(ops, ev);
            }
        }
    } else {
        cancelPendingHold(ops);
    }
}

void HotkeyStateMachine::onHoldTimer(const HotkeyOps& ops) {
    const bool wasPending = holdPending_;
    if (holdPending_) {
        if (ops.killHoldTimer) ops.killHoldTimer(ops.ctx);
        holdPending_ = false;
    }
    if (!wasPending || !activeCfg_.enabled || contaminated_ || firedThisHold_ ||
        isLookupSuppressedByHiddenGameCursor(ops) || isBlockedByPreHeldMouseButton(ops)) {
        cancelPrefetch(ops);
        return;
    }

    pruneStaleKeys(safeNow(ops), 0, ops);
    const bool singleModTarget =
        (activeCfg_.targetCount == 1 && modifierGroupIndex(activeCfg_.targetVks[0]) >= 0);
    bool exactMatch = singleModTarget
        ? (pressedCount_ == 1)
        : !hasUnassignedModifierDown(activeCfg_.targetVks, activeCfg_.targetCount,
                                     canTolerateGameAltUnlockFor(activeCfg_.targetVks, activeCfg_.targetCount, ops));
    for (uint8_t i = 0; i < activeCfg_.targetCount; ++i) {
        int vk = activeCfg_.targetVks[i];
        if (pressedDownAt_[vk] == 0 || (ops.isVkPhysicallyDown && !ops.isVkPhysicallyDown(ops.ctx, vk))) {
            if (pressedDownAt_[vk] != 0) {
                pressedDownAt_[vk] = 0;
                clearModSideMask(vk);
                --pressedCount_;
            }
            exactMatch = false;
        }
    }
    if (pressedCount_ <= 0) { pressedCount_ = 0; firedThisHold_ = false; contaminated_ = false; }
    if (!exactMatch) { cancelPrefetch(ops); return; }

    if (regionDragActive_ && !regionDragOverlayShown_) {
        regionDragCancelled_ = true;
    }

    prefetchActive_ = false;
    PointI cur = ops.getCursorPos ? ops.getCursorPos(ops.ctx) : PointI{};
    firedThisHold_ = true;
    HookEvent ev{};
    ev.kind = HookEventKind::Trigger;
    ev.point = cur;
    emitEvent(ops, ev);
}

bool HotkeyStateMachine::handleKey(const KeyEvent& ev, const HotkeyOps& ops) {
    const int rawVk = ev.keyCode;
    const int vk = canonicalVk(rawVk);
    if (vk <= 0 || vk >= 256 || (!isTargetVk(vk) && !isParaShortcutVk(vk) && !isCaptionShortcutVk(vk) && isIgnorableAuxVk(vk))) return false;

    if (ev.isDown) {
        if (vk == KeyCode::Escape) {
            if (regionDragActive_) {
                regionDragCancelled_ = true;
                swallowedEscapeKey_ = true;
                if (regionDragOverlayShown_) {
                    regionDragOverlayShown_ = false;
                    emitSimpleEvent(ops, HookEventKind::RegionCancel);
                }
                return true;
            }
            if (ops.isSnipActive && ops.isSnipActive(ops.ctx)) {
                swallowedEscapeKey_ = true;
                emitSimpleEvent(ops, HookEventKind::RegionCancel);
                return true;
            }
            if (swallowedEscapeKey_) return true;
            tryDismissPopup(DismissReason::Escape, ops);
        }
        const uint64_t now = safeNow(ops);
        pruneStaleKeys(now, 0, ops);

        int grp = modifierGroupIndex(vk);
        uint8_t sideBit = (grp >= 0) ? modifierSideBit(rawVk) : 0;
        bool sameSideAlreadyDown = (grp < 0) || ((modSideMask_[grp] & sideBit) != 0);
        if (pressedDownAt_[vk] != 0 && sameSideAlreadyDown &&
            now >= pressedDownAt_[vk] && (now - pressedDownAt_[vk]) > 1500ULL) {
            pressedDownAt_[vk] = 0;
            clearModSideMask(vk);
            --pressedCount_;
            clearIfNonePressed(ops);
        }

        const bool wasAlreadyDown = (pressedDownAt_[vk] != 0);
        const bool singleModTarget =
            (activeCfg_.targetCount == 1 && modifierGroupIndex(activeCfg_.targetVks[0]) >= 0);
        if (!isTargetVk(vk)) {
            if (singleModTarget || (!wasAlreadyDown && (holdPending_ || matchesTargetExact(ops)))) {
                contaminated_ = true;
                cancelPendingHold(ops);
            }
        } else if (!singleModTarget && !wasAlreadyDown) {
            contaminated_ = false;
        }
        if (grp >= 0) modSideMask_[grp] |= sideBit;
        if (!wasAlreadyDown) ++pressedCount_;
        pressedDownAt_[vk] = now;

        // Instant keyboard snip shortcut (0ms delay, independent of holdMs)
        if (matchesParaShortcutExact(ops)) {
            const bool swallowKey = (modifierGroupIndex(vk) < 0);
            if (!paraShortcutFired_) {
                paraShortcutFired_ = true;
                contaminated_ = true;
                cancelPendingHold(ops);
                if (swallowKey) swallowedParaKeyVk_ = vk;
                emitSimpleEvent(ops, HookEventKind::SnipStart);
            }
            return swallowKey;
        }

        // Instant Live Caption toggle shortcut (0ms delay, e.g. Ctrl+Shift+F7)
        if (matchesCaptionShortcutExact()) {
            const bool swallowKey = (modifierGroupIndex(vk) < 0);
            if (!captionShortcutFired_) {
                captionShortcutFired_ = true;
                contaminated_ = true;
                cancelPendingHold(ops);
                if (swallowKey) swallowedCaptionKeyVk_ = vk;
                emitSimpleEvent(ops, HookEventKind::CaptionToggle);
            }
            return swallowKey;
        }

        // Instant non-modifier lookup shortcut (0ms delay, e.g. F8 or Alt + `):
        // swallows ONLY the terminal non-modifier key so modifiers (e.g. Left Alt in Genshin) pass through cleanly.
        if (activeCfg_.enabled && targetHasNonModifierKey() && matchesTargetExact(ops) &&
            !isLookupSuppressedByHiddenGameCursor(ops)) {
            const bool swallowKey = (modifierGroupIndex(vk) < 0);
            if (!firedThisHold_) {
                firedThisHold_ = true;
                cancelPendingHold(ops);
                if (swallowKey) swallowedTargetKeyVk_ = vk;
                if (regionDragActive_ && !regionDragOverlayShown_) regionDragCancelled_ = true;
                HookEvent trig{};
                trig.kind = HookEventKind::Trigger;
                trig.point = ops.getCursorPos ? ops.getCursorPos(ops.ctx) : PointI{};
                emitEvent(ops, trig);
            }
            return swallowKey;
        }

        evaluateHoldState(vk, ops);
    } else {
        bool stillDownOtherSide = false;
        int grp = modifierGroupIndex(vk);
        if (grp >= 0) {
            uint8_t bit = modifierSideBit(rawVk);
            if (bit == 0x04) modSideMask_[grp] = 0;
            else if (bit != 0) {
                if ((modSideMask_[grp] & bit) != 0) modSideMask_[grp] &= static_cast<uint8_t>(~bit);
                else if ((modSideMask_[grp] & 0x04) != 0) modSideMask_[grp] &= static_cast<uint8_t>(~0x04);
            }
            stillDownOtherSide = (modSideMask_[grp] != 0);
        }
        if (!stillDownOtherSide && pressedDownAt_[vk] != 0) {
            pressedDownAt_[vk] = 0;
            pressedCount_ = std::max(0, pressedCount_ - 1);
        }
        bool swallowUp = false;
        if (vk == KeyCode::Escape && swallowedEscapeKey_) {
            swallowedEscapeKey_ = false;
            swallowUp = true;
        }
        if (!stillDownOtherSide && isTargetVk(vk) && swallowedTargetKeyVk_ == vk) {
            swallowedTargetKeyVk_ = 0;
            swallowUp = true;
        }
        if (!stillDownOtherSide && isParaShortcutVk(vk)) {
            paraShortcutFired_ = false;
            if (swallowedParaKeyVk_ == vk) {
                swallowedParaKeyVk_ = 0;
                swallowUp = true;
            }
        }
        if (!stillDownOtherSide && isCaptionShortcutVk(vk)) {
            captionShortcutFired_ = false;
            if (swallowedCaptionKeyVk_ == vk) {
                swallowedCaptionKeyVk_ = 0;
                swallowUp = true;
            }
        }
        if (pressedCount_ == 0) {
            firedThisHold_ = false;
            contaminated_ = false;
            swallowedTargetKeyVk_ = 0;
            paraShortcutFired_ = false;
            captionShortcutFired_ = false;
        } else if (!stillDownOtherSide && isTargetVk(vk)) {
            firedThisHold_ = false;
        }
        evaluateHoldState(0, ops);
        if (swallowUp) return true;
    }
    return false;
}

void HotkeyStateMachine::handleMouseBtn(int vk, bool down, const HotkeyOps& ops) {
    if (isTargetVk(vk)) {
        const uint64_t now = safeNow(ops);
        if (down) {
            pruneStaleKeys(now, 0, ops);
            if (pressedDownAt_[vk] == 0) ++pressedCount_;
            pressedDownAt_[vk] = now;
            evaluateHoldState(vk, ops);
        } else {
            if (pressedDownAt_[vk] != 0) {
                pressedDownAt_[vk] = 0;
                pressedCount_ = std::max(0, pressedCount_ - 1);
            }
            firedThisHold_ = false;
            if (pressedCount_ == 0) contaminated_ = false;
            evaluateHoldState(0, ops);
        }
    } else if (down) {
        pruneStaleKeys(safeNow(ops), 0, ops);
        if (pressedCount_ > 0) contaminated_ = true;
        cancelPendingHold(ops);
    }
}

bool HotkeyStateMachine::handleRegionDragBtn(int vk, bool down, PointI pt, const HotkeyOps& ops) {
    const uint64_t now = safeNow(ops);
    if (down) {
        if (!activeCfg_.enabled || !activeCfg_.paragraphEnabled ||
            activeCfg_.paraDragBtnVk != static_cast<uint8_t>(vk) ||
            isBareMouseDragSuppressed(ops)) {
            return false;
        }
        pruneStaleKeys(now, 0, ops);
        if (!paraDragModifiersDown(ops)) return false;

        regionDragActive_ = true;
        regionDragOverlayShown_ = false;
        regionDragCancelled_ = false;
        regionDragBtnVk_ = vk;
        regionDragStart_ = pt;
        regionDragCur_ = pt;
        regionDragStartTick_ = now;
        regionDragDpi_ = safeDpi(ops, pt);
        regionDragMaxDiagSq_ = 0;

        if (isTargetVk(vk)) {
            handleMouseBtn(vk, true, ops);
        } else {
            // Prevent modifier-only hold shortcut (e.g. Option) from firing during/after Option+LeftDrag
            contaminated_ = true;
            cancelPendingHold(ops);
        }
        return true;
    }

    if (!regionDragActive_ || regionDragBtnVk_ != vk) return false;

    const bool wasCancelled = regionDragCancelled_;
    const bool hadOverlay = regionDragOverlayShown_;
    const RectI box = normalizePointsToRect(regionDragStart_, pt);
    const uint64_t durMs = (now >= regionDragStartTick_) ? (now - regionDragStartTick_) : 0;
    const uint32_t dpi = regionDragDpi_;
    const float scale = std::max(1.0f, static_cast<float>(dpi) / 96.0f);
    const float maxDiagDip = std::sqrt(static_cast<float>(regionDragMaxDiagSq_)) / scale;

    regionDragActive_ = false;
    regionDragOverlayShown_ = false;
    regionDragCancelled_ = false;
    regionDragBtnVk_ = 0;
    regionDragMaxDiagSq_ = 0;

    if (isTargetVk(vk)) {
        handleMouseBtn(vk, false, ops);
    }

    if (wasCancelled) {
        if (hadOverlay) emitSimpleEvent(ops, HookEventKind::RegionCancel);
        return true;
    }

    if (isIntentionalCropBox(box, dpi, durMs)) {
        HookEvent commitEv{};
        commitEv.kind = HookEventKind::RegionCommit;
        commitEv.rect = box;
        emitEvent(ops, commitEv);
        return true;
    }

    if (hadOverlay) {
        emitSimpleEvent(ops, HookEventKind::RegionCancel);
    }
    const bool looksLikeAbortedBigDrag = (durMs > 450ULL && maxDiagDip > 120.0f);
    if (!looksLikeAbortedBigDrag && ops.replayMouseClick) {
        ops.replayMouseClick(ops.ctx, vk);
    }
    return true;
}

bool HotkeyStateMachine::handleMouse(const MouseEvent& ev, const HotkeyOps& ops) {
    const PointI pt = ev.point;
    if (ev.kind == MouseEventKind::Move) {
        if (regionDragActive_) {
            regionDragCur_ = pt;
            if (!regionDragCancelled_) {
                const int64_t dx = static_cast<int64_t>(pt.x) - regionDragStart_.x;
                const int64_t dy = static_cast<int64_t>(pt.y) - regionDragStart_.y;
                const int64_t d2 = dx * dx + dy * dy;
                if (d2 > regionDragMaxDiagSq_) regionDragMaxDiagSq_ = d2;

                const RectI box = normalizePointsToRect(regionDragStart_, pt);
                if (regionDragOverlayShown_ || shouldShowRegionPreview(box, regionDragDpi_)) {
                    if (!regionDragOverlayShown_) {
                        regionDragOverlayShown_ = true;
                        cancelPendingHold(ops);
                        if (isTargetVk(regionDragBtnVk_)) firedThisHold_ = true;
                    }
                    HookEvent upd{};
                    upd.kind = HookEventKind::RegionUpdate;
                    upd.rect = box;
                    emitEvent(ops, upd);
                }
            }
            return false;
        }

        if (holdPending_) {
            int dx = pt.x - holdStartCursor_.x, dy = pt.y - holdStartCursor_.y;
            if (dx * dx + dy * dy > 64 * 64) {
                cancelPrefetch(ops);
                holdStartCursor_ = pt;
                if (ops.setHoldTimer) ops.setHoldTimer(ops.ctx, static_cast<uint32_t>(activeCfg_.holdMs));
            }
        }
        if (activeCfg_.autoDismissOnLeave) tryDismissPopup(DismissReason::AutoLeave, ops, &pt, true);
        return false;
    }

    if (ev.kind == MouseEventKind::Wheel) {
        PopupSnapshot snap;
        if (ops.readPopupSnapshot && ops.readPopupSnapshot(ops.ctx, snap) &&
            snap.visible && snap.cardRect.contains(pt.x, pt.y, 0, 0)) {
            enteredPopupGen_ = snap.showGeneration;
            if (dismissTimerGen_ != 0) {
                if (ops.killDismissTimer) ops.killDismissTimer(ops.ctx);
                dismissTimerGen_ = 0;
            }
            HookEvent whev{};
            whev.kind = HookEventKind::Wheel;
            whev.wheelDelta = ev.wheelDelta;
            emitEvent(ops, whev);
            return true;
        }
        return false;
    }

    auto updateInCardClickOnUp = [&]() {
        if (inCardClickGen_ == 0 || !ops.readPopupSnapshot) return;
        PopupSnapshot snap;
        if (ops.readPopupSnapshot(ops.ctx, snap) && snap.visible &&
            snap.showGeneration == inCardClickGen_ && snap.cardRect.contains(pt.x, pt.y, 6, 6)) {
            inCardClickPt_ = pt;
        }
    };
    const bool down = (ev.kind == MouseEventKind::ButtonDown);
    if (ev.button == MouseButton::X1 || ev.button == MouseButton::X2) {
        const int vk = (ev.button == MouseButton::X1) ? KeyCode::XButton1 : KeyCode::XButton2;
        if (handleRegionDragBtn(vk, down, pt, ops)) return true;
        handleMouseBtn(vk, down, ops);
    } else if (ev.button == MouseButton::Middle) {
        if (handleRegionDragBtn(KeyCode::MButton, down, pt, ops)) return true;
        handleMouseBtn(KeyCode::MButton, down, ops);
    } else if (ev.button == MouseButton::Right) {
        if (regionDragActive_ && regionDragBtnVk_ != KeyCode::RButton && down) {
            regionDragCancelled_ = true;
            if (regionDragOverlayShown_) { regionDragOverlayShown_ = false; emitSimpleEvent(ops, HookEventKind::RegionCancel); }
            return true;
        }
        if (handleRegionDragBtn(KeyCode::RButton, down, pt, ops)) return true;
        if (down) { cancelPendingHold(ops); tryDismissPopup(DismissReason::ClickOutside, ops, &pt, false); }
        else updateInCardClickOnUp();
    } else if (ev.button == MouseButton::Left) {
        if (handleRegionDragBtn(KeyCode::LButton, down, pt, ops)) return true;
        if (down) {
            if (regionDragActive_) {
                regionDragCancelled_ = true;
                if (regionDragOverlayShown_) { regionDragOverlayShown_ = false; emitSimpleEvent(ops, HookEventKind::RegionCancel); }
                return true;
            }
            cancelPendingHold(ops);
            tryDismissPopup(DismissReason::ClickOutside, ops, &pt, false);
        } else updateInCardClickOnUp();
    }
    return false;
}

} // namespace hoverdict
