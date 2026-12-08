#include "input/hotkey_state.h"

#include <algorithm>

namespace hoverdict {

namespace {

struct ModifierFamily {
    int canonical;
    int left;
    int right;
    bool hasGeneric;
};

constexpr ModifierFamily kModFamilies[4] = {
    { VK_CONTROL, VK_LCONTROL, VK_RCONTROL, true  },
    { VK_SHIFT,   VK_LSHIFT,   VK_RSHIFT,   true  },
    { VK_MENU,    VK_LMENU,    VK_RMENU,    true  },
    { VK_LWIN,    VK_LWIN,     VK_RWIN,     false },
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
        case 0xFF: case VK_PACKET: case VK_PROCESSKEY: case VK_NONAME:
        case VK_KANA: case VK_IME_ON: case VK_JUNJA: case VK_FINAL:
        case VK_KANJI: case VK_IME_OFF: case VK_CONVERT: case VK_NONCONVERT:
        case VK_ACCEPT: case VK_MODECHANGE:
            return true;
        default: return false;
    }
}

uint64_t safeNow(const HotkeyOps& ops) {
    uint64_t t = ops.nowTickMs ? ops.nowTickMs(ops.ctx) : GetTickCount64();
    return t == 0 ? 1ULL : t;
}

} // namespace

int HotkeyStateMachine::canonicalVk(int vk) {
    for (const auto& f : kModFamilies) {
        if (vk == f.left || vk == f.right) return f.canonical;
    }
    return vk;
}

bool HotkeyStateMachine::isCanonicalVkPhysicallyDownWin32(int vk) {
    for (const auto& f : kModFamilies) {
        if (vk == f.canonical) {
            SHORT mask = GetAsyncKeyState(f.left) | GetAsyncKeyState(f.right);
            if (f.hasGeneric) mask |= GetAsyncKeyState(f.canonical);
            return (mask & 0x8000) != 0;
        }
    }
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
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
        hc.targetVks[0] = VK_CONTROL; hc.targetVks[1] = VK_SHIFT; hc.targetVks[2] = VK_MENU;
        hc.targetCount = 3;
    }
    return hc;
}

void HotkeyStateMachine::reset(const HookConfig& cfg, bool resetDismissGen) {
    activeCfg_ = cfg;
    resetKeys();
    holdPending_ = false;
    prefetchActive_ = false;
    holdStartCursor_ = {};
    if (resetDismissGen) lastDismissedGen_ = 0;
}

void HotkeyStateMachine::resetKeys() {
    pressedDownAt_.fill(0);
    modSideMask_.fill(0);
    pressedCount_ = 0;
    firedThisHold_ = false;
    contaminated_ = false;
}

bool HotkeyStateMachine::isTargetVk(int vk) const {
    if (vk <= 0 || vk >= 256) return false;
    for (uint8_t i = 0; i < activeCfg_.targetCount; ++i) {
        if (activeCfg_.targetVks[i] == static_cast<uint8_t>(vk)) return true;
    }
    return false;
}

bool HotkeyStateMachine::matchesTargetExact() const {
    if (pressedCount_ != static_cast<int>(activeCfg_.targetCount)) return false;
    for (uint8_t i = 0; i < activeCfg_.targetCount; ++i) {
        if (pressedDownAt_[activeCfg_.targetVks[i]] == 0) return false;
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
        ops.postEvent(ops.ctx, WM_APP_HOOK_CANCEL_PREFETCH, 0, 0);
    }
}

void HotkeyStateMachine::cancelPendingHold(const HotkeyOps& ops) {
    if (holdPending_) {
        ops.killHoldTimer(ops.ctx);
        holdPending_ = false;
    }
    cancelPrefetch(ops);
}

void HotkeyStateMachine::clearIfNonePressed(const HotkeyOps& ops) {
    if (pressedCount_ <= 0) {
        pressedCount_ = 0;
        cancelPendingHold(ops);
        firedThisHold_ = false;
        contaminated_ = false;
    }
}

void HotkeyStateMachine::tryDismissPopup(DismissReason reason, const HotkeyOps& ops,
                                         const POINT* pt, bool autoLeave) {
    PopupSnapshot snap;
    if (!ops.readPopupSnapshot(ops.ctx, snap) || !snap.visible || snap.showGeneration == lastDismissedGen_) {
        return;
    }
    if (autoLeave) {
        if (snap.cardRect.empty()) return;
        constexpr int kGrace = 44;
        RectI corridor{
            std::min(snap.cardRect.left, snap.anchorWordRect.left) - kGrace,
            std::min(snap.cardRect.top, snap.anchorWordRect.top) - kGrace,
            std::max(snap.cardRect.right, snap.anchorWordRect.right) + kGrace,
            std::max(snap.cardRect.bottom, snap.anchorWordRect.bottom) + kGrace
        };
        if (pt && corridor.contains(pt->x, pt->y)) return;
    } else if (pt && snap.cardRect.contains(pt->x, pt->y, 2, 2)) {
        return;
    }
    lastDismissedGen_ = snap.showGeneration;
    ops.postEvent(ops.ctx, WM_APP_HOOK_DISMISS, static_cast<WPARAM>(reason), 0);
}

void HotkeyStateMachine::pruneStaleKeys(uint64_t now, int skipVk, const HotkeyOps& ops) {
    if (pressedCount_ <= 0) { pressedCount_ = 0; return; }
    for (int vk = 1; vk < 256; ++vk) {
        uint64_t t = pressedDownAt_[vk];
        if (t != 0 && vk != skipVk && now >= t && (now - t) > 250ULL &&
            !ops.isVkPhysicallyDown(ops.ctx, vk)) {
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
            holdStartCursor_ = ops.getCursorPos(ops.ctx);
            holdPending_ = true;
            ops.setHoldTimer(ops.ctx, static_cast<UINT>(activeCfg_.holdMs));
            if (activeCfg_.prefetchOnPress && !prefetchActive_) {
                prefetchActive_ = true;
                ops.postEvent(ops.ctx, WM_APP_HOOK_PREFETCH,
                              static_cast<WPARAM>(static_cast<intptr_t>(holdStartCursor_.x)),
                              static_cast<LPARAM>(static_cast<intptr_t>(holdStartCursor_.y)));
            }
        }
    } else {
        cancelPendingHold(ops);
    }
}

void HotkeyStateMachine::onHoldTimer(const HotkeyOps& ops) {
    if (holdPending_) { ops.killHoldTimer(ops.ctx); holdPending_ = false; }
    if (!activeCfg_.enabled || contaminated_ || firedThisHold_) { cancelPrefetch(ops); return; }

    pruneStaleKeys(safeNow(ops), 0, ops);
    bool exactMatch = (pressedCount_ == static_cast<int>(activeCfg_.targetCount));
    for (uint8_t i = 0; i < activeCfg_.targetCount; ++i) {
        int vk = activeCfg_.targetVks[i];
        if (pressedDownAt_[vk] == 0 || !ops.isVkPhysicallyDown(ops.ctx, vk)) {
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

    prefetchActive_ = false;
    POINT cur = ops.getCursorPos(ops.ctx);
    firedThisHold_ = true;
    ops.postEvent(ops.ctx, WM_APP_HOOK_TRIGGER,
                  static_cast<WPARAM>(static_cast<intptr_t>(cur.x)),
                  static_cast<LPARAM>(static_cast<intptr_t>(cur.y)));
}

LRESULT HotkeyStateMachine::handleKey(WPARAM wParam, DWORD vkCode, const HotkeyOps& ops) {
    const int rawVk = static_cast<int>(vkCode);
    const int vk = canonicalVk(rawVk);
    if (vk <= 0 || vk >= 256 || (!isTargetVk(vk) && isIgnorableAuxVk(vk))) return 0;

    const bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
    const bool isUp   = (wParam == WM_KEYUP   || wParam == WM_SYSKEYUP);
    if (isDown) {
        if (vk == VK_ESCAPE) tryDismissPopup(DismissReason::Escape, ops);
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
        evaluateHoldState(vk, ops);
    } else if (isUp) {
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
        if (pressedCount_ == 0) { firedThisHold_ = false; contaminated_ = false; }
        else if (!stillDownOtherSide && isTargetVk(vk)) firedThisHold_ = false;
        evaluateHoldState(0, ops);
    }
    return 0;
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

LRESULT HotkeyStateMachine::handleMouse(WPARAM wParam, POINT pt, DWORD mouseData, const HotkeyOps& ops) {
    if (wParam == WM_MOUSEMOVE) {
        if (holdPending_) {
            int dx = pt.x - holdStartCursor_.x, dy = pt.y - holdStartCursor_.y;
            if (dx * dx + dy * dy > 64 * 64) {
                cancelPrefetch(ops);
                holdStartCursor_ = pt;
                ops.setHoldTimer(ops.ctx, static_cast<UINT>(activeCfg_.holdMs));
            }
        }
        if (activeCfg_.autoDismissOnLeave) tryDismissPopup(DismissReason::AutoLeave, ops, &pt, true);
        return 0;
    }

    if (wParam == WM_XBUTTONDOWN || wParam == WM_XBUTTONUP) {
        handleMouseBtn((HIWORD(mouseData) == XBUTTON1) ? VK_XBUTTON1 : VK_XBUTTON2, wParam == WM_XBUTTONDOWN, ops);
    } else if (wParam == WM_MBUTTONDOWN || wParam == WM_MBUTTONUP) {
        handleMouseBtn(VK_MBUTTON, wParam == WM_MBUTTONDOWN, ops);
    } else if (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN) {
        cancelPendingHold(ops);
        tryDismissPopup(DismissReason::ClickOutside, ops, &pt, false);
    } else if (wParam == WM_MOUSEWHEEL) {
        PopupSnapshot snap;
        if (ops.readPopupSnapshot(ops.ctx, snap) && snap.visible && snap.cardRect.contains(pt.x, pt.y, 0, 0)) {
            int delta = GET_WHEEL_DELTA_WPARAM(mouseData);
            ops.postEvent(ops.ctx, WM_APP_HOOK_WHEEL, static_cast<WPARAM>(static_cast<intptr_t>(delta)), 0);
            return 1;
        }
    }
    return 0;
}

} // namespace hoverdict
