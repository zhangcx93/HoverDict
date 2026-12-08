#include "input/hotkey_state.h"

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

bool isSupportedDragMouseVk(int vk) {
    return vk == VK_XBUTTON2 || vk == VK_XBUTTON1 || vk == VK_MBUTTON || vk == VK_RBUTTON;
}

uint64_t safeNow(const HotkeyOps& ops) {
    uint64_t t = ops.nowTickMs ? ops.nowTickMs(ops.ctx) : GetTickCount64();
    return t == 0 ? 1ULL : t;
}

uint32_t safeDpi(const HotkeyOps& ops, POINT pt) {
    uint32_t d = ops.getDpiAtPoint ? ops.getDpiAtPoint(ops.ctx, pt) : 96u;
    return d >= 72u ? d : 96u;
}

RectI normalizePointsToRect(POINT a, POINT b) {
    return {
        std::min(a.x, b.x),
        std::min(a.y, b.y),
        std::max(a.x, b.x),
        std::max(a.y, b.y)
    };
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

    hc.paragraphEnabled = cfg.paragraphTranslateEnabled;
    for (int vk : cfg.paragraphDragVks) {
        int c = canonicalVk(vk);
        if (c <= 0 || c >= 256) continue;
        if (isSupportedDragMouseVk(c)) {
            if (hc.paraDragBtnVk == 0) hc.paraDragBtnVk = static_cast<uint8_t>(c);
        } else if (modifierGroupIndex(c) >= 0) {
            bool dup = false;
            for (uint8_t i = 0; i < hc.paraDragModCount; ++i) {
                if (hc.paraDragModVks[i] == static_cast<uint8_t>(c)) { dup = true; break; }
            }
            if (!dup && hc.paraDragModCount < 4) hc.paraDragModVks[hc.paraDragModCount++] = static_cast<uint8_t>(c);
        }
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
    return hc;
}

bool HotkeyStateMachine::isIntentionalCropBox(const RectI& rect, uint32_t dpi, uint64_t durationMs) {
    if (rect.empty()) return false;
    const float scale = std::max(1.0f, static_cast<float>(dpi) / 96.0f);
    const float wDip = static_cast<float>(rect.width()) / scale;
    const float hDip = static_cast<float>(rect.height()) / scale;
    const float areaDip = wDip * hDip;

    // Must form a real 2D rectangle (rejects stationary clicks, hand jitter, and 1D horizontal/vertical swipes).
    if (wDip < 36.0f || hDip < 18.0f) return false;
    if (areaDip < 1200.0f) return false;

    // Ultra-short (<75ms) small diagonal drift while clicking Forward during mouse motion -> still a click,
    // unless the user intentionally whipped across a large paragraph area (>=3600 DIP^2).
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
}

void HotkeyStateMachine::resetKeys() {
    pressedDownAt_.fill(0);
    modSideMask_.fill(0);
    pressedCount_ = 0;
    firedThisHold_ = false;
    contaminated_ = false;
    paraShortcutFired_ = false;
    swallowedParaKeyVk_ = 0;
}

void HotkeyStateMachine::cancelActiveRegionDrag(const HotkeyOps& ops) {
    if (!regionDragActive_) return;
    const bool hadOverlay = regionDragOverlayShown_;
    regionDragActive_ = false;
    regionDragOverlayShown_ = false;
    regionDragCancelled_ = false;
    regionDragBtnVk_ = 0;
    regionDragMaxDiagSq_ = 0;
    if (hadOverlay && ops.postEvent) {
        ops.postEvent(ops.ctx, WM_APP_HOOK_REGION_CANCEL, 0, 0);
    }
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
    if (pt && !snap.cardRect.empty() && snap.cardRect.contains(pt->x, pt->y)) {
        enteredPopupGen_ = snap.showGeneration;
    }
    if (snap.pinned) {
        return;
    }
    if (autoLeave) {
        if (snap.cardRect.empty()) return;
        constexpr int kGrace = 44;
        if (snap.requireEnterBeforeAutoLeave) {
            if (enteredPopupGen_ != snap.showGeneration) return;
            if (pt && snap.cardRect.contains(pt->x, pt->y, kGrace, kGrace)) return;
        } else {
            RectI corridor{
                std::min(snap.cardRect.left, snap.anchorWordRect.left) - kGrace,
                std::min(snap.cardRect.top, snap.anchorWordRect.top) - kGrace,
                std::max(snap.cardRect.right, snap.anchorWordRect.right) + kGrace,
                std::max(snap.cardRect.bottom, snap.anchorWordRect.bottom) + kGrace
            };
            if (pt && corridor.contains(pt->x, pt->y)) return;
        }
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

    // If hover shortcut shares the same mouse button as paragraph drag (e.g. both Mouse5)
    // and the user held still for holdMs without dragging a box, word lookup wins and suppresses
    // any replay/crop when the mouse button is later released.
    if (regionDragActive_ && !regionDragOverlayShown_) {
        regionDragCancelled_ = true;
    }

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
    if (vk <= 0 || vk >= 256 || (!isTargetVk(vk) && !isParaShortcutVk(vk) && isIgnorableAuxVk(vk))) return 0;

    const bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
    const bool isUp   = (wParam == WM_KEYUP   || wParam == WM_SYSKEYUP);
    if (isDown) {
        if (vk == VK_ESCAPE) {
            if (regionDragActive_) {
                regionDragCancelled_ = true;
                if (regionDragOverlayShown_) {
                    regionDragOverlayShown_ = false;
                    ops.postEvent(ops.ctx, WM_APP_HOOK_REGION_CANCEL, 0, 0);
                }
                return 1;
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
                ops.postEvent(ops.ctx, WM_APP_HOOK_SNIP_START, 0, 0);
            }
            return swallowKey ? 1 : 0;
        }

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
        bool swallowUp = false;
        if (!stillDownOtherSide && isParaShortcutVk(vk)) {
            paraShortcutFired_ = false;
            if (swallowedParaKeyVk_ == vk) {
                swallowedParaKeyVk_ = 0;
                swallowUp = true;
            }
        }
        if (pressedCount_ == 0) { firedThisHold_ = false; contaminated_ = false; paraShortcutFired_ = false; }
        else if (!stillDownOtherSide && isTargetVk(vk)) firedThisHold_ = false;
        evaluateHoldState(0, ops);
        if (swallowUp) return 1;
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

LRESULT HotkeyStateMachine::handleRegionDragBtn(int vk, bool down, POINT pt, const HotkeyOps& ops) {
    const uint64_t now = safeNow(ops);
    if (down) {
        if (!activeCfg_.enabled || !activeCfg_.paragraphEnabled ||
            activeCfg_.paraDragBtnVk != static_cast<uint8_t>(vk)) {
            return 0;
        }
        pruneStaleKeys(now, 0, ops);
        if (!paraDragModifiersDown(ops)) return 0;

        regionDragActive_ = true;
        regionDragOverlayShown_ = false;
        regionDragCancelled_ = false;
        regionDragBtnVk_ = vk;
        regionDragStart_ = pt;
        regionDragCur_ = pt;
        regionDragStartTick_ = now;
        regionDragDpi_ = safeDpi(ops, pt);
        regionDragMaxDiagSq_ = 0;

        // If hover word shortcut also happens to be this exact button, allow hold-still lookup to race cleanly.
        if (isTargetVk(vk)) {
            handleMouseBtn(vk, true, ops);
        } else {
            cancelPendingHold(ops);
        }
        return 1; // Swallow button-down until mouse-up decides box-crop vs. replay original click
    }

    // Button-up
    if (!regionDragActive_ || regionDragBtnVk_ != vk) return 0;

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
        if (hadOverlay) ops.postEvent(ops.ctx, WM_APP_HOOK_REGION_CANCEL, 0, 0);
        return 1;
    }

    if (isIntentionalCropBox(box, dpi, durMs)) {
        // Real paragraph crop box -> stop original Forward/Back event and commit immediately (0ms delay)!
        ops.postEvent(ops.ctx, WM_APP_HOOK_REGION_COMMIT, packRectLeftTop(box), packRectRightBottom(box));
        return 1;
    }

    // Does NOT look like a box -> hide any preview overlay and restore the original click behavior.
    if (hadOverlay) {
        ops.postEvent(ops.ctx, WM_APP_HOOK_REGION_CANCEL, 0, 0);
    }
    // If the user dragged far across the screen for >450ms and then pulled all the way back to a tiny point,
    // treat it as an intentional drag abort rather than unexpectedly navigating Forward.
    const bool looksLikeAbortedBigDrag = (durMs > 450ULL && maxDiagDip > 120.0f);
    if (!looksLikeAbortedBigDrag && ops.replayMouseClick) {
        ops.replayMouseClick(ops.ctx, vk);
    }
    return 1;
}

LRESULT HotkeyStateMachine::handleMouse(WPARAM wParam, POINT pt, DWORD mouseData, const HotkeyOps& ops) {
    if (wParam == WM_MOUSEMOVE) {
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
                    ops.postEvent(ops.ctx, WM_APP_HOOK_REGION_UPDATE,
                                  packRectLeftTop(box), packRectRightBottom(box));
                }
            }
            return 0;
        }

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
        const int vk = (HIWORD(mouseData) == XBUTTON1) ? VK_XBUTTON1 : VK_XBUTTON2;
        const bool down = (wParam == WM_XBUTTONDOWN);
        if (LRESULT r = handleRegionDragBtn(vk, down, pt, ops)) return r;
        handleMouseBtn(vk, down, ops);
    } else if (wParam == WM_MBUTTONDOWN || wParam == WM_MBUTTONUP) {
        const bool down = (wParam == WM_MBUTTONDOWN);
        if (LRESULT r = handleRegionDragBtn(VK_MBUTTON, down, pt, ops)) return r;
        handleMouseBtn(VK_MBUTTON, down, ops);
    } else if (wParam == WM_RBUTTONDOWN || wParam == WM_RBUTTONUP) {
        const bool down = (wParam == WM_RBUTTONDOWN);
        if (regionDragActive_ && regionDragBtnVk_ != VK_RBUTTON && down) {
            regionDragCancelled_ = true;
            if (regionDragOverlayShown_) {
                regionDragOverlayShown_ = false;
                ops.postEvent(ops.ctx, WM_APP_HOOK_REGION_CANCEL, 0, 0);
            }
            return 1;
        }
        if (LRESULT r = handleRegionDragBtn(VK_RBUTTON, down, pt, ops)) return r;
        if (down) {
            cancelPendingHold(ops);
            tryDismissPopup(DismissReason::ClickOutside, ops, &pt, false);
        }
    } else if (wParam == WM_LBUTTONDOWN) {
        if (regionDragActive_) {
            regionDragCancelled_ = true;
            if (regionDragOverlayShown_) {
                regionDragOverlayShown_ = false;
                ops.postEvent(ops.ctx, WM_APP_HOOK_REGION_CANCEL, 0, 0);
            }
            return 1;
        }
        cancelPendingHold(ops);
        tryDismissPopup(DismissReason::ClickOutside, ops, &pt, false);
    } else if (wParam == WM_MOUSEWHEEL) {
        PopupSnapshot snap;
        if (ops.readPopupSnapshot(ops.ctx, snap) && snap.visible && snap.cardRect.contains(pt.x, pt.y, 0, 0)) {
            enteredPopupGen_ = snap.showGeneration;
            int delta = GET_WHEEL_DELTA_WPARAM(mouseData);
            ops.postEvent(ops.ctx, WM_APP_HOOK_WHEEL, static_cast<WPARAM>(static_cast<intptr_t>(delta)), 0);
            return 1;
        }
    }
    return 0;
}

} // namespace hoverdict
