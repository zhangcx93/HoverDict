#include "input/hotkey_monitor.h"
#include "common/log.h"

#include <algorithm>

namespace hoverdict {

std::atomic<HotkeyMonitor*> HotkeyMonitor::sInstance_{ nullptr };

namespace {

constexpr wchar_t kHookMsgClass[] = L"HoverDict_HookMsgOnlyWnd";

bool isCanonicalVkPhysicallyDownWin32(int vk) {
    switch (vk) {
        case VK_CONTROL:
            return ((GetAsyncKeyState(VK_LCONTROL) | GetAsyncKeyState(VK_RCONTROL) | GetAsyncKeyState(VK_CONTROL)) & 0x8000) != 0;
        case VK_MENU:
            return ((GetAsyncKeyState(VK_LMENU) | GetAsyncKeyState(VK_RMENU) | GetAsyncKeyState(VK_MENU)) & 0x8000) != 0;
        case VK_SHIFT:
            return ((GetAsyncKeyState(VK_LSHIFT) | GetAsyncKeyState(VK_RSHIFT) | GetAsyncKeyState(VK_SHIFT)) & 0x8000) != 0;
        case VK_LWIN:
            return ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) != 0;
        default:
            return (GetAsyncKeyState(vk) & 0x8000) != 0;
    }
}

bool isIgnorableAuxVk(int vk) {
    switch (vk) {
        case 0xFF:           // Vendor / laptop Fn key (frequently lacks matching KEYUP)
        case VK_PACKET:      // Unicode packet injected by IME / SendInput
        case VK_PROCESSKEY:  // IME process key
        case VK_NONAME:      // Reserved / dummy key
        case VK_KANA:
        case VK_IME_ON:
        case VK_JUNJA:
        case VK_FINAL:
        case VK_KANJI:
        case VK_IME_OFF:
        case VK_CONVERT:
        case VK_NONCONVERT:
        case VK_ACCEPT:
        case VK_MODECHANGE:
            return true;
        default:
            return false;
    }
}

int modifierGroupIndex(int canonicalVk) {
    switch (canonicalVk) {
        case VK_CONTROL: return 0;
        case VK_SHIFT:   return 1;
        case VK_MENU:    return 2;
        case VK_LWIN:    return 3;
        default:         return -1;
    }
}

uint8_t modifierSideBit(int rawVk) {
    switch (rawVk) {
        case VK_LCONTROL:
        case VK_LSHIFT:
        case VK_LMENU:
        case VK_LWIN:     return 0x01;
        case VK_RCONTROL:
        case VK_RSHIFT:
        case VK_RMENU:
        case VK_RWIN:     return 0x02;
        case VK_CONTROL:
        case VK_SHIFT:
        case VK_MENU:     return 0x04;
        default:          return 0;
    }
}

} // namespace

HotkeyMonitor::~HotkeyMonitor() {
    stop();
}

int HotkeyMonitor::canonicalVk(int vk) {
    switch (vk) {
        case VK_LCONTROL:
        case VK_RCONTROL: return VK_CONTROL;
        case VK_LMENU:
        case VK_RMENU:    return VK_MENU;
        case VK_LSHIFT:
        case VK_RSHIFT:   return VK_SHIFT;
        case VK_RWIN:     return VK_LWIN;
        default:          return vk;
    }
}

HotkeyMonitor::HookConfig HotkeyMonitor::buildHookConfig(const AppConfig& cfg) {
    HookConfig hc{};
    hc.enabled = cfg.enabled;
    hc.holdMs = std::max(50, std::min(2000, cfg.holdMs));
    hc.prefetchOnPress = cfg.shouldPrefetchOnPress();
    hc.autoDismissOnLeave = cfg.autoDismissOnLeave;
    hc.targetCount = 0;

    for (int vk : cfg.shortcutVks) {
        int c = canonicalVk(vk);
        if (c <= 0 || c >= 256) continue;
        bool dup = false;
        for (uint8_t i = 0; i < hc.targetCount; ++i) {
            if (hc.targetVks[i] == static_cast<uint8_t>(c)) { dup = true; break; }
        }
        if (!dup && hc.targetCount < 8) {
            hc.targetVks[hc.targetCount++] = static_cast<uint8_t>(c);
        }
    }
    if (hc.targetCount == 0) {
        hc.targetVks[0] = VK_CONTROL;
        hc.targetVks[1] = VK_SHIFT;
        hc.targetVks[2] = VK_MENU;
        hc.targetCount = 3;
    }
    return hc;
}

bool HotkeyMonitor::start(HWND targetCtrlHwnd, const AppConfig& cfg) {
    stop();
    targetCtrlHwnd_ = targetCtrlHwnd;
    testHooks_ = nullptr;
    HookConfig initialCfg = buildHookConfig(cfg);

    HANDLE readyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!readyEvent) return false;

    bool ok = false;
    hookThread_ = std::thread([this, targetCtrlHwnd, initialCfg, readyEvent, &ok]() {
        hookThreadMain(targetCtrlHwnd, initialCfg, readyEvent, &ok);
    });

    WaitForSingleObject(readyEvent, 5000);
    CloseHandle(readyEvent);

    if (!ok) {
        stop();
        return false;
    }
    return true;
}

void HotkeyMonitor::stop() {
    HWND hw = hookHwnd_.load(std::memory_order_acquire);
    DWORD tid = hookThreadId_.load(std::memory_order_acquire);
    if (hw) {
        PostMessageW(hw, WM_HOOK_SHUTDOWN, 0, 0);
    } else if (tid != 0) {
        PostThreadMessageW(tid, WM_QUIT, 0, 0);
    }
    if (hookThread_.joinable()) {
        hookThread_.join();
    }
    hookHwnd_.store(nullptr, std::memory_order_release);
    hookThreadId_.store(0, std::memory_order_release);
    targetCtrlHwnd_ = nullptr;
}

void HotkeyMonitor::updateConfig(const AppConfig& cfg) {
    HookConfig next = buildHookConfig(cfg);
    {
        std::lock_guard<std::mutex> lock(cfgMu_);
        pendingCfg_ = next;
    }
    HWND hw = hookHwnd_.load(std::memory_order_acquire);
    if (hw) {
        PostMessageW(hw, WM_HOOK_APPLY_CONFIG, 0, 0);
    }
}

void HotkeyMonitor::resetKeyState() {
    HWND hw = hookHwnd_.load(std::memory_order_acquire);
    if (hw) {
        PostMessageW(hw, WM_HOOK_RESET_KEYS, 0, 0);
    }
}

void HotkeyMonitor::resetAndReinstall() {
    HWND hw = hookHwnd_.load(std::memory_order_acquire);
    if (hw) {
        PostMessageW(hw, WM_HOOK_RESET_AND_REINSTALL, 0, 0);
    }
}

void HotkeyMonitor::updatePopupState(bool visible, const RectI& cardRect, const RectI& anchorWordRect, bool isNewShow) {
    // Bump showGeneration on transition to visible OR whenever a new lookup replaces an already-visible card
    // so the dismiss latch resets cleanly for every shown popup.
    bool wasVisible = popupSnap_.visible;
    uint64_t nextGen = popupGenCounter_;
    if (visible && (!wasVisible || isNewShow)) {
        nextGen = ++popupGenCounter_;
    }

    uint32_t seq = popupSeq_.load(std::memory_order_relaxed);
    popupSeq_.store(seq + 1, std::memory_order_release); // Odd = write in progress
    std::atomic_thread_fence(std::memory_order_release);

    popupSnap_.visible = visible;
    popupSnap_.showGeneration = nextGen;
    popupSnap_.cardRect = cardRect;
    popupSnap_.anchorWordRect = anchorWordRect;

    std::atomic_thread_fence(std::memory_order_release);
    popupSeq_.store(seq + 2, std::memory_order_release); // Even = consistent
}

void HotkeyMonitor::attachTestHooks(const TestHooks* hooks, const AppConfig& cfg) {
    testHooks_ = hooks;
    activeCfg_ = buildHookConfig(cfg);
    pressedDownAt_.fill(0);
    modSideMask_.fill(0);
    pressedCount_ = 0;
    holdPending_ = false;
    prefetchActive_ = false;
    firedThisHold_ = false;
    contaminated_ = false;
    holdStartCursor_ = {};
    lastDismissedGen_ = 0;
}

LRESULT HotkeyMonitor::feedKeyForTest(WPARAM wParam, DWORD vkCode) {
    KBDLLHOOKSTRUCT kb{};
    kb.vkCode = vkCode;
    return handleKey(wParam, &kb);
}

LRESULT HotkeyMonitor::feedMouseForTest(WPARAM wParam, POINT pt, DWORD mouseData) {
    MSLLHOOKSTRUCT ms{};
    ms.pt = pt;
    ms.mouseData = mouseData;
    return handleMouse(wParam, &ms);
}

void HotkeyMonitor::fireHoldTimerForTest() {
    onHoldTimer();
}

void HotkeyMonitor::resetKeyStateForTest() {
    resetKeyStateOnHookThread();
}

bool HotkeyMonitor::readPopupSnapshotLockFree(PopupSnapshot& out) const {
    for (int attempt = 0; attempt < 4; ++attempt) {
        uint32_t s1 = popupSeq_.load(std::memory_order_acquire);
        if ((s1 & 1u) != 0) continue; // Writer active; spin briefly
        PopupSnapshot tmp = popupSnap_;
        std::atomic_thread_fence(std::memory_order_acquire);
        uint32_t s2 = popupSeq_.load(std::memory_order_acquire);
        if (s1 == s2) {
            out = tmp;
            return true;
        }
    }
    out = PopupSnapshot{};
    return false;
}

uint64_t HotkeyMonitor::nowTickMs() const {
    uint64_t t = (testHooks_ && testHooks_->nowTickMs)
        ? testHooks_->nowTickMs(testHooks_->ctx)
        : GetTickCount64();
    return t == 0 ? 1ULL : t;
}

bool HotkeyMonitor::isVkPhysicallyDown(int canonicalVk) const {
    if (testHooks_ && testHooks_->isVkPhysicallyDown) {
        return testHooks_->isVkPhysicallyDown(testHooks_->ctx, canonicalVk);
    }
    return isCanonicalVkPhysicallyDownWin32(canonicalVk);
}

POINT HotkeyMonitor::getCursorPos() const {
    if (testHooks_ && testHooks_->getCursorPos) {
        return testHooks_->getCursorPos(testHooks_->ctx);
    }
    POINT pt{};
    GetCursorPos(&pt);
    return pt;
}

void HotkeyMonitor::postEvent(UINT msg, WPARAM wParam, LPARAM lParam) {
    if (testHooks_ && testHooks_->postEvent) {
        testHooks_->postEvent(testHooks_->ctx, msg, wParam, lParam);
        return;
    }
    if (targetCtrlHwnd_) {
        PostMessageW(targetCtrlHwnd_, msg, wParam, lParam);
    }
}

void HotkeyMonitor::startOrRestartHoldTimer() {
    if (testHooks_ && testHooks_->setHoldTimer) {
        testHooks_->setHoldTimer(testHooks_->ctx, static_cast<UINT>(activeCfg_.holdMs));
        return;
    }
    HWND hw = hookHwnd_.load(std::memory_order_relaxed);
    if (hw) {
        SetTimer(hw, kHoldTimerId, static_cast<UINT>(activeCfg_.holdMs), nullptr);
    }
}

void HotkeyMonitor::killHoldTimer() {
    if (testHooks_ && testHooks_->killHoldTimer) {
        testHooks_->killHoldTimer(testHooks_->ctx);
        return;
    }
    HWND hw = hookHwnd_.load(std::memory_order_relaxed);
    if (hw) {
        KillTimer(hw, kHoldTimerId);
    }
}

void HotkeyMonitor::clearModSideMask(int canonicalVk) {
    int grp = modifierGroupIndex(canonicalVk);
    if (grp >= 0) {
        modSideMask_[grp] = 0;
    }
}

void HotkeyMonitor::hookThreadMain(HWND /*targetCtrlHwnd*/, HookConfig initialCfg, HANDLE readyEvent, bool* outOk) {
    // Elevate hook thread so Windows global mouse/keyboard events ALWAYS pass through in microseconds
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    hookThreadId_.store(GetCurrentThreadId(), std::memory_order_release);

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = hookWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kHookMsgClass;
    RegisterClassExW(&wc);

    HWND hw = CreateWindowExW(0, kHookMsgClass, L"", 0, 0, 0, 0, 0,
                              HWND_MESSAGE, nullptr, hInst, this);
    if (!hw) {
        *outOk = false;
        SetEvent(readyEvent);
        return;
    }

    hookHwnd_.store(hw, std::memory_order_release);
    pressedDownAt_.fill(0);
    modSideMask_.fill(0);
    pressedCount_ = 0;
    holdPending_ = false;
    prefetchActive_ = false;
    firedThisHold_ = false;
    contaminated_ = false;
    lastDismissedGen_ = 0;
    activeCfg_ = initialCfg;

    sInstance_.store(this, std::memory_order_release);
    kbHook_ = SetWindowsHookExW(WH_KEYBOARD_LL, kbProc, hInst, 0);
    mouseHook_ = SetWindowsHookExW(WH_MOUSE_LL, mouseProc, hInst, 0);

    if (!kbHook_ || !mouseHook_) {
        logErr("Failed to install global keyboard/mouse hooks on hook thread");
        if (kbHook_) { UnhookWindowsHookEx(kbHook_); kbHook_ = nullptr; }
        if (mouseHook_) { UnhookWindowsHookEx(mouseHook_); mouseHook_ = nullptr; }
        sInstance_.store(nullptr, std::memory_order_release);
        DestroyWindow(hw);
        hookHwnd_.store(nullptr, std::memory_order_release);
        *outOk = false;
        SetEvent(readyEvent);
        return;
    }

    *outOk = true;
    SetEvent(readyEvent);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    cancelPendingHold();
    if (kbHook_) { UnhookWindowsHookEx(kbHook_); kbHook_ = nullptr; }
    if (mouseHook_) { UnhookWindowsHookEx(mouseHook_); mouseHook_ = nullptr; }
    HotkeyMonitor* expected = this;
    sInstance_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);

    if (IsWindow(hw)) {
        DestroyWindow(hw);
    }
    hookHwnd_.store(nullptr, std::memory_order_release);
}

LRESULT CALLBACK HotkeyMonitor::hookWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    HotkeyMonitor* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<HotkeyMonitor*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<HotkeyMonitor*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self) {
        if (msg == WM_TIMER && wParam == kHoldTimerId) {
            self->onHoldTimer();
            return 0;
        }
        if (msg == WM_HOOK_APPLY_CONFIG) {
            HookConfig next{};
            {
                std::lock_guard<std::mutex> lock(self->cfgMu_);
                next = self->pendingCfg_;
            }
            self->applyConfigOnHookThread(next);
            return 0;
        }
        if (msg == WM_HOOK_RESET_KEYS) {
            self->resetKeyStateOnHookThread();
            return 0;
        }
        if (msg == WM_HOOK_RESET_AND_REINSTALL) {
            self->resetAndReinstallOnHookThread();
            return 0;
        }
        if (msg == WM_HOOK_SHUTDOWN) {
            PostQuitMessage(0);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void HotkeyMonitor::applyConfigOnHookThread(const HookConfig& cfg) {
    activeCfg_ = cfg;
    resetKeyStateOnHookThread();
}

void HotkeyMonitor::resetKeyStateOnHookThread() {
    cancelPendingHold();
    pressedDownAt_.fill(0);
    modSideMask_.fill(0);
    pressedCount_ = 0;
    firedThisHold_ = false;
    contaminated_ = false;
}

void HotkeyMonitor::resetAndReinstallOnHookThread() {
    resetKeyStateOnHookThread();
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    if (kbHook_) {
        UnhookWindowsHookEx(kbHook_);
        kbHook_ = nullptr;
    }
    if (mouseHook_) {
        UnhookWindowsHookEx(mouseHook_);
        mouseHook_ = nullptr;
    }
    kbHook_ = SetWindowsHookExW(WH_KEYBOARD_LL, kbProc, hInst, 0);
    mouseHook_ = SetWindowsHookExW(WH_MOUSE_LL, mouseProc, hInst, 0);
    if (!kbHook_ || !mouseHook_) {
        logWarn("Hook reinstall partially failed after resume/unlock");
    }
}

bool HotkeyMonitor::isTargetVk(int vk) const {
    if (vk <= 0 || vk >= 256) return false;
    for (uint8_t i = 0; i < activeCfg_.targetCount; ++i) {
        if (activeCfg_.targetVks[i] == static_cast<uint8_t>(vk)) return true;
    }
    return false;
}

bool HotkeyMonitor::matchesTargetExact() const {
    if (pressedCount_ != static_cast<int>(activeCfg_.targetCount)) return false;
    for (uint8_t i = 0; i < activeCfg_.targetCount; ++i) {
        if (pressedDownAt_[activeCfg_.targetVks[i]] == 0) return false;
    }
    return true;
}

void HotkeyMonitor::cancelPendingHold() {
    if (holdPending_) {
        killHoldTimer();
        holdPending_ = false;
    }
    if (prefetchActive_) {
        prefetchActive_ = false;
        postEvent(WM_APP_HOOK_CANCEL_PREFETCH, 0, 0);
    }
}

void HotkeyMonitor::pruneStaleKeys(uint64_t now, int skipVk) {
    if (pressedCount_ <= 0) {
        pressedCount_ = 0;
        return;
    }
    for (int vk = 1; vk < 256; ++vk) {
        uint64_t t = pressedDownAt_[vk];
        if (t != 0 && vk != skipVk && now >= t && (now - t) > 250ULL && !isVkPhysicallyDown(vk)) {
            pressedDownAt_[vk] = 0;
            clearModSideMask(vk);
            --pressedCount_;
        }
    }
    if (pressedCount_ <= 0) {
        pressedCount_ = 0;
        cancelPendingHold();
        firedThisHold_ = false;
        contaminated_ = false;
    }
}

void HotkeyMonitor::evaluateHoldState(int justPressedVk) {
    if (!activeCfg_.enabled) {
        cancelPendingHold();
        return;
    }

    // Prune ONLY genuinely stale keys (>250ms old & physically up, e.g. missed keyup after UAC/Win+L).
    // NEVER prune `justPressedVk` or keys <=250ms old because GetAsyncKeyState lags inside WH_KEYBOARD_LL.
    pruneStaleKeys(nowTickMs(), justPressedVk);

    if (pressedCount_ <= 0) {
        pressedCount_ = 0;
        cancelPendingHold();
        firedThisHold_ = false;
        contaminated_ = false;
        return;
    }

    if (!contaminated_ && !firedThisHold_ && matchesTargetExact()) {
        if (!holdPending_) {
            holdStartCursor_ = getCursorPos();
            holdPending_ = true;
            startOrRestartHoldTimer();
            if (activeCfg_.prefetchOnPress && !prefetchActive_) {
                prefetchActive_ = true;
                postEvent(WM_APP_HOOK_PREFETCH,
                          static_cast<WPARAM>(static_cast<intptr_t>(holdStartCursor_.x)),
                          static_cast<LPARAM>(static_cast<intptr_t>(holdStartCursor_.y)));
            }
        }
    } else {
        cancelPendingHold();
    }
}

void HotkeyMonitor::onHoldTimer() {
    if (holdPending_) {
        killHoldTimer();
        holdPending_ = false;
    }

    if (!activeCfg_.enabled || contaminated_ || firedThisHold_) {
        if (prefetchActive_) {
            prefetchActive_ = false;
            postEvent(WM_APP_HOOK_CANCEL_PREFETCH, 0, 0);
        }
        return;
    }

    pruneStaleKeys(nowTickMs(), 0);

    bool exactMatch = (pressedCount_ == static_cast<int>(activeCfg_.targetCount));
    for (uint8_t i = 0; i < activeCfg_.targetCount; ++i) {
        int vk = activeCfg_.targetVks[i];
        if (pressedDownAt_[vk] == 0 || !isVkPhysicallyDown(vk)) {
            if (pressedDownAt_[vk] != 0) {
                pressedDownAt_[vk] = 0;
                clearModSideMask(vk);
                --pressedCount_;
            }
            exactMatch = false;
        }
    }
    if (pressedCount_ <= 0) {
        pressedCount_ = 0;
        firedThisHold_ = false;
        contaminated_ = false;
    }
    if (!exactMatch) {
        if (prefetchActive_) {
            prefetchActive_ = false;
            postEvent(WM_APP_HOOK_CANCEL_PREFETCH, 0, 0);
        }
        return;
    }

    prefetchActive_ = false;
    POINT cur = getCursorPos();
    firedThisHold_ = true;
    postEvent(WM_APP_HOOK_TRIGGER,
              static_cast<WPARAM>(static_cast<intptr_t>(cur.x)),
              static_cast<LPARAM>(static_cast<intptr_t>(cur.y)));
}

LRESULT CALLBACK HotkeyMonitor::kbProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION) {
        HotkeyMonitor* self = sInstance_.load(std::memory_order_relaxed);
        if (self) {
            auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
            LRESULT res = self->handleKey(wParam, kb);
            if (res != 0) return res;
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

LRESULT CALLBACK HotkeyMonitor::mouseProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION) {
        HotkeyMonitor* self = sInstance_.load(std::memory_order_relaxed);
        if (self) {
            auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
            LRESULT res = self->handleMouse(wParam, ms);
            if (res != 0) return res;
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

LRESULT HotkeyMonitor::handleKey(WPARAM wParam, const KBDLLHOOKSTRUCT* kb) {
    if (!kb) return 0;
    const int rawVk = static_cast<int>(kb->vkCode);
    const int vk = canonicalVk(rawVk);
    if (vk <= 0 || vk >= 256) return 0;
    if (!isTargetVk(vk) && isIgnorableAuxVk(vk)) return 0;

    bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
    bool isUp   = (wParam == WM_KEYUP   || wParam == WM_SYSKEYUP);

    if (isDown) {
        if (vk == VK_ESCAPE) {
            PopupSnapshot snap;
            if (readPopupSnapshotLockFree(snap) && snap.visible && snap.showGeneration != lastDismissedGen_) {
                lastDismissedGen_ = snap.showGeneration;
                postEvent(WM_APP_HOOK_DISMISS, static_cast<WPARAM>(DismissReason::Escape), 0);
            }
        }

        // CRITICAL: prune any stale keys (missed KEYUP from Win+L / UAC / elevated window) BEFORE
        // recording the new key! If all previously tracked keys were stale, pressedCount_ hits 0
        // and resets contaminated_ and firedThisHold_ cleanly BEFORE this brand-new chord starts.
        const uint64_t now = nowTickMs();
        pruneStaleKeys(now, 0);

        // Even if GetAsyncKeyState already flipped to down for `vk` before kbProc ran, a WM_KEYDOWN
        // arriving for the exact same physical key after >1500ms of silence (longer than Windows' max
        // keyboard auto-repeat delay of 1000ms) proves the prior KEYUP was missed. Clear the stale
        // record first so pressedCount_ can hit 0 and reset contaminated_/firedThisHold_.
        int grp = modifierGroupIndex(vk);
        uint8_t sideBit = (grp >= 0) ? modifierSideBit(rawVk) : 0;
        bool sameSideAlreadyDown = (grp < 0) || ((modSideMask_[grp] & sideBit) != 0);
        if (pressedDownAt_[vk] != 0 && sameSideAlreadyDown &&
            now >= pressedDownAt_[vk] && (now - pressedDownAt_[vk]) > 1500ULL) {
            pressedDownAt_[vk] = 0;
            clearModSideMask(vk);
            --pressedCount_;
            if (pressedCount_ <= 0) {
                pressedCount_ = 0;
                cancelPendingHold();
                firedThisHold_ = false;
                contaminated_ = false;
            }
        }

        if (!isTargetVk(vk)) {
            contaminated_ = true;
            cancelPendingHold();
        }

        if (grp >= 0) {
            modSideMask_[grp] |= sideBit;
        }

        if (pressedDownAt_[vk] == 0) {
            pressedDownAt_[vk] = now;
            ++pressedCount_;
        } else {
            // Keep timestamp fresh across genuine key auto-repeats
            pressedDownAt_[vk] = now;
        }
        evaluateHoldState(vk);
    } else if (isUp) {
        bool stillDownOtherSide = false;
        int grp = modifierGroupIndex(vk);
        if (grp >= 0) {
            uint8_t bit = modifierSideBit(rawVk);
            if (bit == 0x04) {
                modSideMask_[grp] = 0;
            } else if (bit != 0) {
                if ((modSideMask_[grp] & bit) != 0) {
                    modSideMask_[grp] &= static_cast<uint8_t>(~bit);
                } else if ((modSideMask_[grp] & 0x04) != 0) {
                    modSideMask_[grp] &= static_cast<uint8_t>(~0x04);
                }
            }
            stillDownOtherSide = (modSideMask_[grp] != 0);
        }

        if (!stillDownOtherSide && pressedDownAt_[vk] != 0) {
            pressedDownAt_[vk] = 0;
            --pressedCount_;
            if (pressedCount_ < 0) pressedCount_ = 0;
        }
        if (pressedCount_ == 0) {
            firedThisHold_ = false;
            contaminated_ = false;
        } else if (!stillDownOtherSide && isTargetVk(vk)) {
            firedThisHold_ = false;
        }
        evaluateHoldState(0);
    }
    return 0;
}

LRESULT HotkeyMonitor::handleMouse(WPARAM wParam, const MSLLHOOKSTRUCT* ms) {
    if (!ms) return 0;

    // Fast path for WM_MOUSEMOVE (fires 125-1000Hz!) -> zero locks, zero allocations, < 50ns when idle!
    if (wParam == WM_MOUSEMOVE) {
        if (holdPending_) {
            int dx = ms->pt.x - holdStartCursor_.x;
            int dy = ms->pt.y - holdStartCursor_.y;
            if (dx * dx + dy * dy > 64 * 64) {
                // User is still gliding cursor onto the target word while holding the combo:
                // drop the old-position prefetch, re-anchor at current cursor, and restart hold timer
                // so settling on the word still triggers reliably without needing to re-press!
                if (prefetchActive_) {
                    prefetchActive_ = false;
                    postEvent(WM_APP_HOOK_CANCEL_PREFETCH, 0, 0);
                }
                holdStartCursor_ = ms->pt;
                startOrRestartHoldTimer();
            }
        }
        if (activeCfg_.autoDismissOnLeave) {
            PopupSnapshot snap;
            if (readPopupSnapshotLockFree(snap) && snap.visible &&
                snap.showGeneration != lastDismissedGen_ && !snap.cardRect.empty()) {
                constexpr int kGrace = 44;
                RectI corridor{
                    std::min(snap.cardRect.left, snap.anchorWordRect.left) - kGrace,
                    std::min(snap.cardRect.top, snap.anchorWordRect.top) - kGrace,
                    std::max(snap.cardRect.right, snap.anchorWordRect.right) + kGrace,
                    std::max(snap.cardRect.bottom, snap.anchorWordRect.bottom) + kGrace
                };
                if (!corridor.contains(ms->pt.x, ms->pt.y)) {
                    lastDismissedGen_ = snap.showGeneration;
                    postEvent(WM_APP_HOOK_DISMISS, static_cast<WPARAM>(DismissReason::AutoLeave), 0);
                }
            }
        }
        return 0;
    }

    auto handleMouseBtn = [&](int vk, bool down) {
        if (isTargetVk(vk)) {
            const uint64_t now = nowTickMs();
            if (down) {
                pruneStaleKeys(now, 0);
                if (pressedDownAt_[vk] == 0) {
                    pressedDownAt_[vk] = now;
                    ++pressedCount_;
                } else {
                    pressedDownAt_[vk] = now;
                }
                evaluateHoldState(vk);
            } else {
                if (pressedDownAt_[vk] != 0) {
                    pressedDownAt_[vk] = 0;
                    --pressedCount_;
                    if (pressedCount_ < 0) pressedCount_ = 0;
                }
                if (pressedCount_ == 0) {
                    firedThisHold_ = false;
                    contaminated_ = false;
                } else {
                    firedThisHold_ = false;
                }
                evaluateHoldState(0);
            }
        } else if (down) {
            // ONLY contaminate if the user is actively holding keyboard keys right now
            // (e.g. Ctrl+MiddleClick). NEVER poison contaminated_ when idle (pressedCount_ == 0),
            // otherwise middle-click / mouse Back-Forward silently eats the next hotkey hold!
            pruneStaleKeys(nowTickMs(), 0);
            if (pressedCount_ > 0) {
                contaminated_ = true;
            }
            cancelPendingHold();
        }
    };

    if (wParam == WM_XBUTTONDOWN || wParam == WM_XBUTTONUP) {
        int xb = (HIWORD(ms->mouseData) == XBUTTON1) ? VK_XBUTTON1 : VK_XBUTTON2;
        handleMouseBtn(xb, wParam == WM_XBUTTONDOWN);
    } else if (wParam == WM_MBUTTONDOWN || wParam == WM_MBUTTONUP) {
        handleMouseBtn(VK_MBUTTON, wParam == WM_MBUTTONDOWN);
    } else if (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN) {
        cancelPendingHold();
        PopupSnapshot snap;
        if (readPopupSnapshotLockFree(snap) && snap.visible && snap.showGeneration != lastDismissedGen_) {
            if (!snap.cardRect.contains(ms->pt.x, ms->pt.y, 2, 2)) {
                lastDismissedGen_ = snap.showGeneration;
                postEvent(WM_APP_HOOK_DISMISS, static_cast<WPARAM>(DismissReason::ClickOutside), 0);
            }
        }
    } else if (wParam == WM_MOUSEWHEEL) {
        PopupSnapshot snap;
        if (readPopupSnapshotLockFree(snap) && snap.visible && snap.cardRect.contains(ms->pt.x, ms->pt.y, 0, 0)) {
            int delta = GET_WHEEL_DELTA_WPARAM(ms->mouseData);
            postEvent(WM_APP_HOOK_WHEEL, static_cast<WPARAM>(static_cast<intptr_t>(delta)), 0);
            return 1; // Consume so underlying game/browser doesn't scroll while scrolling popup
        }
    }
    return 0;
}

} // namespace hoverdict
