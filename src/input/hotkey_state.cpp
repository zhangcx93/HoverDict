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

bool isSupportedDragMouseVk(int vk) {
    return vk == KeyCode::XButton2 || vk == KeyCode::XButton1 ||
           vk == KeyCode::MButton  || vk == KeyCode::RButton;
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
    return {
        std::min(a.x, b.x),
        std::min(a.y, b.y),
        std::max(a.x, b.x),
        std::max(a.y, b.y)
    };
}

void emitEvent(const HotkeyOps& ops, const HookEvent& ev) {
    if (ops.postEvent) ops.postEvent(ops.ctx, ev);
}

void emitSimpleEvent(const HotkeyOps& ops, HookEventKind kind) {
    HookEvent ev{};
    ev.kind = kind;
    emitEvent(ops, ev);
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
    for (int vk : cfg.shortcutVks) {
        int c = canonicalVk(vk);
        if (c <= 0 || c >= 256) continue;
        bool dup = false;
        for (uint8_t i = 0; i < hc.targetCount; ++i) {
            if (hc.targetVks[i] == static_cast<uint8_t>(c)) { dup = true; break; }
        }
        if (!dup && hc.targetCount < 8) hc.targetVks[hc.targetCount++] = static_cast<uint8_t>(c);
    }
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
            bool dup = false;
            for (uint8_t i = 0; i < hc.paraDragModCount; ++i) {
                if (hc.paraDragModVks[i] == static_cast<uint8_t>(c)) { dup = true; break; }
            }
            if (!dup && hc.paraDragModCount < 4) hc.paraDragModVks[hc.paraDragModCount++] = static_cast<uint8_t>(c);
        }
    }
    // Allow Left-Click Drag ONLY when paired with >= 1 modifier key (e.g. Alt/Option + Left-Click Drag on touchpads).
    // Bare Left-Click is never accepted as a drag trigger so normal clicking & text selection stay untouched.
    if (hc.paraDragBtnVk == 0 && sawLeftDragBtn && hc.paraDragModCount >= 1) {
        hc.paraDragBtnVk = static_cast<uint8_t>(KeyCode::LButton);
    }
    for (int vk : cfg.paragraphShortcutVks) {
        int c = canonicalVk(vk);
        if (c <= 0 || c >= 256) continue;
        bool dup = false;
        for (uint8_t i = 0; i < hc.paraShortcutCount; ++i) {
            if (hc.paraShortcutVks[i] == static_cast<uint8_t>(c)) { dup = true; break; }
        }
        if (!dup && hc.paraShortcutCount < 8) hc.paraShortcutVks[hc.paraShortcutCount++] = static_cast<uint8_t>(c);
    }
    for (int vk : cfg.captionShortcutVks) {
        int c = canonicalVk(vk);
        if (c <= 0 || c >= 256) continue;
        bool dup = false;
        for (uint8_t i = 0; i < hc.captionShortcutCount; ++i) {
            if (hc.captionShortcutVks[i] == static_cast<uint8_t>(c)) { dup = true; break; }
        }
        if (!dup && hc.captionShortcutCount < 8) hc.captionShortcutVks[hc.captionShortcutCount++] = static_cast<uint8_t>(c);
    }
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
    holdPending_ = false;
    prefetchActive_ = false;
    holdStartCursor_ = {};
    regionDragActive_ = false;
    regionDragOverlayShown_ = false;
    regionDragCancelled_ = false;
    regionDragBtnVk_ = 0;
    regionDragMaxDiagSq_ = 0;
    paraShortcutFired_ = false;
    swallowedParaKeyVk_ = 0;
    if (resetDismissGen) {
        lastDismissedGen_ = 0;
        enteredPopupGen_ = 0;
    }
    lastTtsHoldGen_ = 0;
    dismissTimerGen_ = 0;
}

void HotkeyStateMachine::resetKeys() {
    pressedDownAt_.fill(0);
    modSideMask_.fill(0);
    pressedCount_ = 0;
    firedThisHold_ = false;
    contaminated_ = false;
    paraShortcutFired_ = false;
    swallowedParaKeyVk_ = 0;
    captionShortcutFired_ = false;
    swallowedCaptionKeyVk_ = 0;
}

void HotkeyStateMachine::cancelActiveRegionDrag(const HotkeyOps& ops) {
    if (!regionDragActive_) return;
    const bool hadOverlay = regionDragOverlayShown_;
    regionDragActive_ = false;
    regionDragOverlayShown_ = false;
    regionDragCancelled_ = false;
    regionDragBtnVk_ = 0;
    regionDragMaxDiagSq_ = 0;
    if (hadOverlay) {
        emitSimpleEvent(ops, HookEventKind::RegionCancel);
    }
}

bool HotkeyStateMachine::isTargetVk(int vk) const {
    if (vk <= 0 || vk >= 256) return false;
    for (uint8_t i = 0; i < activeCfg_.targetCount; ++i) {
        if (activeCfg_.targetVks[i] == static_cast<uint8_t>(vk)) return true;
    }
    return false;
}

bool HotkeyStateMachine::hasMouseTriggerConfigured() const {
    if (!activeCfg_.enabled) return false;
    if (activeCfg_.paragraphEnabled && activeCfg_.paraDragBtnVk != 0) return true;
    for (uint8_t i = 0; i < activeCfg_.targetCount; ++i) {
        const uint8_t vk = activeCfg_.targetVks[i];
        if (vk == KeyCode::LButton || vk == KeyCode::RButton || vk == KeyCode::MButton ||
            vk == KeyCode::XButton1 || vk == KeyCode::XButton2) {
            return true;
        }
    }
    return false;
}

bool HotkeyStateMachine::needsMouseMoveTracking(const PopupSnapshot& snap) const {
    if (!activeCfg_.enabled) return false;
    return holdPending_ || regionDragActive_ ||
           (snap.visible && !snap.pinned && activeCfg_.autoDismissOnLeave);
}

bool HotkeyStateMachine::needsMouseHook(const PopupSnapshot& snap) const {
    if (!activeCfg_.enabled) return false;
    return hasMouseTriggerConfigured() || snap.visible || holdPending_ || regionDragActive_;
}

bool HotkeyStateMachine::matchesTargetExact() const {
    if (pressedCount_ != static_cast<int>(activeCfg_.targetCount)) return false;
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

bool HotkeyStateMachine::matchesParaShortcutExact() const {
    if (!activeCfg_.enabled || !activeCfg_.paragraphEnabled || activeCfg_.paraShortcutCount == 0) return false;
    if (pressedCount_ != static_cast<int>(activeCfg_.paraShortcutCount)) return false;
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
    if (pressedCount_ != static_cast<int>(activeCfg_.captionShortcutCount)) return false;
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
        firedThisHold_ = false;
        contaminated_ = false;
    }
}

bool HotkeyStateMachine::isCursorInsideAutoLeaveZone(const PopupSnapshot& snap, const PointI& pt) const {
    if (snap.cardRect.empty()) return true;
    constexpr int kGrace = 44;
    if (snap.requireEnterBeforeAutoLeave) {
        if (enteredPopupGen_ != snap.showGeneration) return true;
        return snap.cardRect.contains(pt.x, pt.y, kGrace, kGrace);
    }
    RectI corridor{
        std::min(snap.cardRect.left, snap.anchorWordRect.left) - kGrace,
        std::min(snap.cardRect.top, snap.anchorWordRect.top) - kGrace,
        std::max(snap.cardRect.right, snap.anchorWordRect.right) + kGrace,
        std::max(snap.cardRect.bottom, snap.anchorWordRect.bottom) + kGrace
    };
    return corridor.contains(pt.x, pt.y);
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
    if (lastTtsHoldGen_ != 0 && lastTtsHoldGen_ != snap.showGeneration) {
        lastTtsHoldGen_ = 0;
    }

    if (snap.ttsHoldAutoLeave) {
        if (dismissTimerGen_ != 0) {
            if (ops.killDismissTimer) ops.killDismissTimer(ops.ctx);
            dismissTimerGen_ = 0;
        }
        lastTtsHoldGen_ = snap.showGeneration;
        return;
    }

    // Sentence TTS just finished (or was stopped) for this visible popup:
    // if the cursor is currently outside the popup/corridor, keep it up for 1 second before dismissing;
    // if the cursor is already back inside, act completely normally with zero timer.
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
    if (isCursorInsideAutoLeaveZone(snap, cur)) return;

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
    if (lastTtsHoldGen_ != 0 && lastTtsHoldGen_ != snap.showGeneration) {
        lastTtsHoldGen_ = 0;
    }
    if (pt && !snap.cardRect.empty() && snap.cardRect.contains(pt->x, pt->y)) {
        enteredPopupGen_ = snap.showGeneration;
    }
    if (snap.pinned) {
        cancelDeferredAutoLeave(ops);
        return;
    }
    if (autoLeave) {
        if (snap.cardRect.empty()) return;
        const bool inside = (!pt) || isCursorInsideAutoLeaveZone(snap, *pt);
        if (inside) {
            // Cursor is back inside popup/corridor -> cancel any pending post-TTS dismiss timer and act normally.
            if (dismissTimerGen_ != 0) {
                if (ops.killDismissTimer) ops.killDismissTimer(ops.ctx);
                dismissTimerGen_ = 0;
            }
            return;
        }
        if (snap.ttsHoldAutoLeave) {
            // Sentence TTS is still reading -> hold popup visible until it finishes (+1s grace delay).
            if (dismissTimerGen_ != 0) {
                if (ops.killDismissTimer) ops.killDismissTimer(ops.ctx);
                dismissTimerGen_ = 0;
            }
            lastTtsHoldGen_ = snap.showGeneration;
            return;
        }
        if (dismissTimerGen_ == snap.showGeneration) {
            // 1-second post-TTS grace countdown is already running while cursor moves outside.
            return;
        }
    } else if (pt && snap.cardRect.contains(pt->x, pt->y, 2, 2)) {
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

    if (!contaminated_ && !firedThisHold_ && matchesTargetExact()) {
        if (!holdPending_) {
            holdStartCursor_ = ops.getCursorPos ? ops.getCursorPos(ops.ctx) : PointI{};
            holdPending_ = true;
            if (ops.setHoldTimer) ops.setHoldTimer(ops.ctx, static_cast<uint32_t>(activeCfg_.holdMs));
            if (activeCfg_.prefetchOnPress && !prefetchActive_) {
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
    if (holdPending_) {
        if (ops.killHoldTimer) ops.killHoldTimer(ops.ctx);
        holdPending_ = false;
    }
    if (!activeCfg_.enabled || contaminated_ || firedThisHold_) { cancelPrefetch(ops); return; }

    pruneStaleKeys(safeNow(ops), 0, ops);
    bool exactMatch = (pressedCount_ == static_cast<int>(activeCfg_.targetCount));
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
                if (regionDragOverlayShown_) {
                    regionDragOverlayShown_ = false;
                    emitSimpleEvent(ops, HookEventKind::RegionCancel);
                }
                return true;
            }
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

        if (!isTargetVk(vk)) { contaminated_ = true; cancelPendingHold(ops); }
        if (grp >= 0) modSideMask_[grp] |= sideBit;
        if (pressedDownAt_[vk] == 0) ++pressedCount_;
        pressedDownAt_[vk] = now;

        // Instant keyboard snip shortcut (0ms delay, independent of holdMs)
        if (matchesParaShortcutExact()) {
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
        if (pressedCount_ == 0) { firedThisHold_ = false; contaminated_ = false; paraShortcutFired_ = false; captionShortcutFired_ = false; }
        else if (!stillDownOtherSide && isTargetVk(vk)) firedThisHold_ = false;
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
            activeCfg_.paraDragBtnVk != static_cast<uint8_t>(vk)) {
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
            if (regionDragOverlayShown_) {
                regionDragOverlayShown_ = false;
                emitSimpleEvent(ops, HookEventKind::RegionCancel);
            }
            return true;
        }
        if (handleRegionDragBtn(KeyCode::RButton, down, pt, ops)) return true;
        if (down) {
            cancelPendingHold(ops);
            tryDismissPopup(DismissReason::ClickOutside, ops, &pt, false);
        }
    } else if (ev.button == MouseButton::Left) {
        if (handleRegionDragBtn(KeyCode::LButton, down, pt, ops)) return true;
        if (down) {
            if (regionDragActive_) {
                regionDragCancelled_ = true;
                if (regionDragOverlayShown_) {
                    regionDragOverlayShown_ = false;
                    emitSimpleEvent(ops, HookEventKind::RegionCancel);
                }
                return true;
            }
            cancelPendingHold(ops);
            tryDismissPopup(DismissReason::ClickOutside, ops, &pt, false);
        }
    }
    return false;
}

} // namespace hoverdict
