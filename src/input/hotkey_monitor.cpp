#include "input/hotkey_monitor.h"
#include "common/log.h"

namespace hoverdict {

std::atomic<HotkeyMonitor*> HotkeyMonitor::sInstance_{ nullptr };

namespace {
constexpr wchar_t kHookMsgClass[] = L"HoverDict_HookMsgOnlyWnd";

uint32_t queryDpiAtPointFast(POINT pt) {
    HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    if (!hMon) return 96;
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static GetDpiForMonitorFn sGetDpiForMonitor = []() -> GetDpiForMonitorFn {
        if (HMODULE hMod = LoadLibraryW(L"shcore.dll")) {
            return reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(hMod, "GetDpiForMonitor"));
        }
        return nullptr;
    }();
    UINT dx = 96, dy = 96;
    if (sGetDpiForMonitor && SUCCEEDED(sGetDpiForMonitor(hMon, 0 /*MDT_EFFECTIVE_DPI*/, &dx, &dy)) && dx >= 72) {
        return dx;
    }
    return 96;
}

void replayMouseClickWin32(int mouseVk) {
    INPUT inputs[2]{};
    inputs[0].type = INPUT_MOUSE;
    inputs[1].type = INPUT_MOUSE;
    inputs[0].mi.dwExtraInfo = kReplayMouseExtraInfo;
    inputs[1].mi.dwExtraInfo = kReplayMouseExtraInfo;
    if (mouseVk == VK_XBUTTON2) {
        inputs[0].mi.dwFlags = MOUSEEVENTF_XDOWN; inputs[0].mi.mouseData = XBUTTON2;
        inputs[1].mi.dwFlags = MOUSEEVENTF_XUP;   inputs[1].mi.mouseData = XBUTTON2;
    } else if (mouseVk == VK_XBUTTON1) {
        inputs[0].mi.dwFlags = MOUSEEVENTF_XDOWN; inputs[0].mi.mouseData = XBUTTON1;
        inputs[1].mi.dwFlags = MOUSEEVENTF_XUP;   inputs[1].mi.mouseData = XBUTTON1;
    } else if (mouseVk == VK_MBUTTON) {
        inputs[0].mi.dwFlags = MOUSEEVENTF_MIDDLEDOWN;
        inputs[1].mi.dwFlags = MOUSEEVENTF_MIDDLEUP;
    } else if (mouseVk == VK_RBUTTON) {
        inputs[0].mi.dwFlags = MOUSEEVENTF_RIGHTDOWN;
        inputs[1].mi.dwFlags = MOUSEEVENTF_RIGHTUP;
    } else {
        return;
    }
    SendInput(2, inputs, sizeof(INPUT));
}

} // namespace

HotkeyMonitor::~HotkeyMonitor() { stop(); }

bool HotkeyMonitor::start(HWND targetCtrlHwnd, const AppConfig& cfg) {
    stop();
    targetCtrlHwnd_ = targetCtrlHwnd;
    testHooks_ = nullptr;
    HookConfig initialCfg = HotkeyStateMachine::buildHookConfig(cfg);

    HANDLE readyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!readyEvent) return false;

    bool ok = false;
    hookThread_ = std::thread([this, initialCfg, readyEvent, &ok]() {
        hookThreadMain(initialCfg, readyEvent, &ok);
    });
    WaitForSingleObject(readyEvent, 5000);
    CloseHandle(readyEvent);
    if (!ok) { stop(); return false; }
    return true;
}

void HotkeyMonitor::stop() {
    HWND hw = hookHwnd_.load(std::memory_order_acquire);
    DWORD tid = hookThreadId_.load(std::memory_order_acquire);
    if (hw) PostMessageW(hw, WM_HOOK_SHUTDOWN, 0, 0);
    else if (tid != 0) PostThreadMessageW(tid, WM_QUIT, 0, 0);
    if (hookThread_.joinable()) hookThread_.join();
    hookHwnd_.store(nullptr, std::memory_order_release);
    hookThreadId_.store(0, std::memory_order_release);
    targetCtrlHwnd_ = nullptr;
}

void HotkeyMonitor::updateConfig(const AppConfig& cfg) {
    {
        std::lock_guard<std::mutex> lock(cfgMu_);
        pendingCfg_ = HotkeyStateMachine::buildHookConfig(cfg);
    }
    if (HWND hw = hookHwnd_.load(std::memory_order_acquire)) PostMessageW(hw, WM_HOOK_APPLY_CONFIG, 0, 0);
}

void HotkeyMonitor::resetKeyState() {
    if (HWND hw = hookHwnd_.load(std::memory_order_acquire)) PostMessageW(hw, WM_HOOK_RESET_KEYS, 0, 0);
}

void HotkeyMonitor::resetAndReinstall() {
    if (HWND hw = hookHwnd_.load(std::memory_order_acquire)) PostMessageW(hw, WM_HOOK_RESET_AND_REINSTALL, 0, 0);
}

void HotkeyMonitor::updatePopupState(bool visible, const RectI& cardRect, const RectI& anchorWordRect,
                                     bool isNewShow, bool pinned, bool requireEnterBeforeAutoLeave) {
    uint64_t nextGen = popupGenCounter_;
    if (visible && (!popupSnap_.visible || isNewShow)) nextGen = ++popupGenCounter_;

    uint32_t seq = popupSeq_.load(std::memory_order_relaxed);
    popupSeq_.store(seq + 1, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);
    popupSnap_ = { visible, nextGen, cardRect, anchorWordRect,
                   visible && pinned,
                   visible && requireEnterBeforeAutoLeave };
    std::atomic_thread_fence(std::memory_order_release);
    popupSeq_.store(seq + 2, std::memory_order_release);
}

void HotkeyMonitor::attachTestHooks(const TestHooks* hooks, const AppConfig& cfg) {
    testHooks_ = hooks;
    state_.reset(HotkeyStateMachine::buildHookConfig(cfg), true);
}

LRESULT HotkeyMonitor::feedKeyForTest(WPARAM wParam, DWORD vkCode) {
    return state_.handleKey(wParam, vkCode, makeOps());
}

LRESULT HotkeyMonitor::feedMouseForTest(WPARAM wParam, POINT pt, DWORD mouseData) {
    return state_.handleMouse(wParam, pt, mouseData, makeOps());
}

void HotkeyMonitor::fireHoldTimerForTest() { state_.onHoldTimer(makeOps()); }

void HotkeyMonitor::resetKeyStateForTest() {
    state_.cancelActiveRegionDrag(makeOps());
    state_.cancelPendingHold(makeOps());
    state_.resetKeys();
}

bool HotkeyMonitor::readPopupSnapshotLockFree(PopupSnapshot& out) const {
    for (int attempt = 0; attempt < 4; ++attempt) {
        uint32_t s1 = popupSeq_.load(std::memory_order_acquire);
        if ((s1 & 1u) != 0) continue;
        PopupSnapshot tmp = popupSnap_;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (s1 == popupSeq_.load(std::memory_order_acquire)) { out = tmp; return true; }
    }
    out = PopupSnapshot{};
    return false;
}

HotkeyOps HotkeyMonitor::makeOps() {
    return HotkeyOps{
        [](void* ctx) -> uint64_t {
            auto* s = static_cast<HotkeyMonitor*>(ctx);
            return (s->testHooks_ && s->testHooks_->nowTickMs) ? s->testHooks_->nowTickMs(s->testHooks_->ctx) : GetTickCount64();
        },
        [](void* ctx, int vk) -> bool {
            auto* s = static_cast<HotkeyMonitor*>(ctx);
            return (s->testHooks_ && s->testHooks_->isVkPhysicallyDown)
                ? s->testHooks_->isVkPhysicallyDown(s->testHooks_->ctx, vk)
                : HotkeyStateMachine::isCanonicalVkPhysicallyDownWin32(vk);
        },
        [](void* ctx) -> POINT {
            auto* s = static_cast<HotkeyMonitor*>(ctx);
            if (s->testHooks_ && s->testHooks_->getCursorPos) return s->testHooks_->getCursorPos(s->testHooks_->ctx);
            POINT pt{}; GetCursorPos(&pt); return pt;
        },
        [](void* ctx, UINT msg, WPARAM wp, LPARAM lp) {
            auto* s = static_cast<HotkeyMonitor*>(ctx);
            if (s->testHooks_ && s->testHooks_->postEvent) { s->testHooks_->postEvent(s->testHooks_->ctx, msg, wp, lp); return; }
            if (s->targetCtrlHwnd_) PostMessageW(s->targetCtrlHwnd_, msg, wp, lp);
        },
        [](void* ctx, UINT delayMs) {
            auto* s = static_cast<HotkeyMonitor*>(ctx);
            if (s->testHooks_ && s->testHooks_->setHoldTimer) { s->testHooks_->setHoldTimer(s->testHooks_->ctx, delayMs); return; }
            if (HWND hw = s->hookHwnd_.load(std::memory_order_relaxed)) SetTimer(hw, kHoldTimerId, delayMs, nullptr);
        },
        [](void* ctx) {
            auto* s = static_cast<HotkeyMonitor*>(ctx);
            if (s->testHooks_ && s->testHooks_->killHoldTimer) { s->testHooks_->killHoldTimer(s->testHooks_->ctx); return; }
            if (HWND hw = s->hookHwnd_.load(std::memory_order_relaxed)) KillTimer(hw, kHoldTimerId);
        },
        [](void* ctx, PopupSnapshot& out) -> bool {
            return static_cast<HotkeyMonitor*>(ctx)->readPopupSnapshotLockFree(out);
        },
        [](void* ctx, POINT pt) -> uint32_t {
            auto* s = static_cast<HotkeyMonitor*>(ctx);
            if (s->testHooks_ && s->testHooks_->getDpiAtPoint) return s->testHooks_->getDpiAtPoint(s->testHooks_->ctx, pt);
            return queryDpiAtPointFast(pt);
        },
        [](void* ctx, int mouseVk) {
            auto* s = static_cast<HotkeyMonitor*>(ctx);
            if (s->testHooks_ && s->testHooks_->replayMouseClick) {
                s->testHooks_->replayMouseClick(s->testHooks_->ctx, mouseVk);
                return;
            }
            if (HWND hw = s->hookHwnd_.load(std::memory_order_relaxed)) {
                PostMessageW(hw, WM_HOOK_REPLAY_MOUSE, static_cast<WPARAM>(mouseVk), 0);
            }
        },
        this
    };
}

bool HotkeyMonitor::installHooks() {
    uninstallHooks();
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    kbHook_ = SetWindowsHookExW(WH_KEYBOARD_LL, kbProc, hInst, 0);
    mouseHook_ = SetWindowsHookExW(WH_MOUSE_LL, mouseProc, hInst, 0);
    return kbHook_ != nullptr && mouseHook_ != nullptr;
}

void HotkeyMonitor::uninstallHooks() {
    if (kbHook_) { UnhookWindowsHookEx(kbHook_); kbHook_ = nullptr; }
    if (mouseHook_) { UnhookWindowsHookEx(mouseHook_); mouseHook_ = nullptr; }
}

void HotkeyMonitor::hookThreadMain(HookConfig initialCfg, HANDLE readyEvent, bool* outOk) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    hookThreadId_.store(GetCurrentThreadId(), std::memory_order_release);

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = hookWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kHookMsgClass;
    RegisterClassExW(&wc);

    HWND hw = CreateWindowExW(0, kHookMsgClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, hInst, this);
    if (!hw) { *outOk = false; SetEvent(readyEvent); return; }

    hookHwnd_.store(hw, std::memory_order_release);
    state_.reset(initialCfg, true);
    sInstance_.store(this, std::memory_order_release);

    if (!installHooks()) {
        logErr("Failed to install global keyboard/mouse hooks on hook thread");
        uninstallHooks();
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

    state_.cancelActiveRegionDrag(makeOps());
    state_.cancelPendingHold(makeOps());
    uninstallHooks();
    HotkeyMonitor* expected = this;
    sInstance_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    if (IsWindow(hw)) DestroyWindow(hw);
    hookHwnd_.store(nullptr, std::memory_order_release);
}

LRESULT CALLBACK HotkeyMonitor::hookWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    HotkeyMonitor* self = nullptr;
    if (msg == WM_NCCREATE) {
        self = static_cast<HotkeyMonitor*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<HotkeyMonitor*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        if (msg == WM_TIMER && wParam == kHoldTimerId) { self->state_.onHoldTimer(self->makeOps()); return 0; }
        if (msg == WM_HOOK_APPLY_CONFIG) {
            HookConfig next{};
            { std::lock_guard<std::mutex> lock(self->cfgMu_); next = self->pendingCfg_; }
            self->state_.cancelActiveRegionDrag(self->makeOps());
            self->state_.cancelPendingHold(self->makeOps());
            self->state_.reset(next, false);
            return 0;
        }
        if (msg == WM_HOOK_RESET_KEYS) {
            self->state_.cancelActiveRegionDrag(self->makeOps());
            self->state_.cancelPendingHold(self->makeOps());
            self->state_.resetKeys();
            return 0;
        }
        if (msg == WM_HOOK_RESET_AND_REINSTALL) {
            self->state_.cancelActiveRegionDrag(self->makeOps());
            self->state_.cancelPendingHold(self->makeOps());
            self->state_.resetKeys();
            if (!self->installHooks()) logWarn("Hook reinstall partially failed after resume/unlock");
            return 0;
        }
        if (msg == WM_HOOK_REPLAY_MOUSE) {
            replayMouseClickWin32(static_cast<int>(wParam));
            return 0;
        }
        if (msg == WM_HOOK_SHUTDOWN) { PostQuitMessage(0); return 0; }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK HotkeyMonitor::kbProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION) {
        if (HotkeyMonitor* self = sInstance_.load(std::memory_order_relaxed)) {
            if (auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam)) {
                if (LRESULT res = self->state_.handleKey(wParam, kb->vkCode, self->makeOps())) return res;
            }
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

LRESULT CALLBACK HotkeyMonitor::mouseProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION) {
        if (auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam)) {
            // Never re-intercept synthetic mouse clicks replayed by HoverDict itself.
            if (ms->dwExtraInfo == kReplayMouseExtraInfo) {
                return CallNextHookEx(nullptr, code, wParam, lParam);
            }
            if (HotkeyMonitor* self = sInstance_.load(std::memory_order_relaxed)) {
                if (LRESULT res = self->state_.handleMouse(wParam, ms->pt, ms->mouseData, self->makeOps())) return res;
            }
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

} // namespace hoverdict
