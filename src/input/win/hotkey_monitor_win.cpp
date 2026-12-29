#include "input/hotkey_monitor.h"
#include "input/touchpad_gesture.h"
#include "input/win/touchpad_input_win.h"
#include "common/log.h"
#include "platform/display.h"
#include "platform/platform.h"
#include "platform/win/win32_window_utils.h"

#include <windows.h>
#include <atomic>
#include <mutex>
#include <thread>

namespace hoverdict {

namespace {

constexpr wchar_t kHookMsgClass[] = L"HoverDict_HookMsgOnlyWnd";
constexpr ULONG_PTR kReplayMouseExtraInfo = 0x48445250ULL; // "HDRP"

bool isCanonicalVkPhysicallyDownWin32(int vk) {
    struct ModFam { int canonical; int left; int right; bool hasGen; };
    static constexpr ModFam kMods[4] = {
        { KeyCode::Control, KeyCode::LControl, KeyCode::RControl, true  },
        { KeyCode::Shift,   KeyCode::LShift,   KeyCode::RShift,   true  },
        { KeyCode::Alt,     KeyCode::LAlt,     KeyCode::RAlt,     true  },
        { KeyCode::Super,   KeyCode::Super,    KeyCode::RSuper,   false },
    };
    for (const auto& f : kMods) {
        if (vk == f.canonical) {
            SHORT mask = GetAsyncKeyState(f.left) | GetAsyncKeyState(f.right);
            if (f.hasGen) mask |= GetAsyncKeyState(f.canonical);
            return (mask & 0x8000) != 0;
        }
    }
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

void replayMouseClickWin32(int mouseVk) {
    INPUT inputs[2]{};
    inputs[0].type = INPUT_MOUSE;
    inputs[1].type = INPUT_MOUSE;
    inputs[0].mi.dwExtraInfo = kReplayMouseExtraInfo;
    inputs[1].mi.dwExtraInfo = kReplayMouseExtraInfo;
    if (mouseVk == KeyCode::XButton2) {
        inputs[0].mi.dwFlags = MOUSEEVENTF_XDOWN; inputs[0].mi.mouseData = XBUTTON2;
        inputs[1].mi.dwFlags = MOUSEEVENTF_XUP;   inputs[1].mi.mouseData = XBUTTON2;
    } else if (mouseVk == KeyCode::XButton1) {
        inputs[0].mi.dwFlags = MOUSEEVENTF_XDOWN; inputs[0].mi.mouseData = XBUTTON1;
        inputs[1].mi.dwFlags = MOUSEEVENTF_XUP;   inputs[1].mi.mouseData = XBUTTON1;
    } else if (mouseVk == KeyCode::MButton) {
        inputs[0].mi.dwFlags = MOUSEEVENTF_MIDDLEDOWN;
        inputs[1].mi.dwFlags = MOUSEEVENTF_MIDDLEUP;
    } else if (mouseVk == KeyCode::RButton) {
        inputs[0].mi.dwFlags = MOUSEEVENTF_RIGHTDOWN;
        inputs[1].mi.dwFlags = MOUSEEVENTF_RIGHTUP;
    } else if (mouseVk == KeyCode::LButton) {
        inputs[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
        inputs[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
    } else {
        return;
    }
    SendInput(2, inputs, sizeof(INPUT));
}

bool translateWinMouseMsg(WPARAM wParam, POINT pt, DWORD mouseData, MouseEvent& out) {
    out = MouseEvent{};
    out.point = { pt.x, pt.y };
    switch (wParam) {
        case WM_MOUSEMOVE:
            out.kind = MouseEventKind::Move;
            return true;
        case WM_MOUSEWHEEL:
            out.kind = MouseEventKind::Wheel;
            out.wheelDelta = GET_WHEEL_DELTA_WPARAM(mouseData);
            return true;
        case WM_LBUTTONDOWN:
            out.kind = MouseEventKind::ButtonDown; out.button = MouseButton::Left; return true;
        case WM_LBUTTONUP:
            out.kind = MouseEventKind::ButtonUp;   out.button = MouseButton::Left; return true;
        case WM_RBUTTONDOWN:
            out.kind = MouseEventKind::ButtonDown; out.button = MouseButton::Right; return true;
        case WM_RBUTTONUP:
            out.kind = MouseEventKind::ButtonUp;   out.button = MouseButton::Right; return true;
        case WM_MBUTTONDOWN:
            out.kind = MouseEventKind::ButtonDown; out.button = MouseButton::Middle; return true;
        case WM_MBUTTONUP:
            out.kind = MouseEventKind::ButtonUp;   out.button = MouseButton::Middle; return true;
        case WM_XBUTTONDOWN:
            out.kind = MouseEventKind::ButtonDown;
            out.button = (HIWORD(mouseData) == XBUTTON1) ? MouseButton::X1 : MouseButton::X2;
            return true;
        case WM_XBUTTONUP:
            out.kind = MouseEventKind::ButtonUp;
            out.button = (HIWORD(mouseData) == XBUTTON1) ? MouseButton::X1 : MouseButton::X2;
            return true;
        default:
            return false;
    }
}

} // namespace

struct HotkeyMonitor::Impl {
    static constexpr UINT_PTR kHoldTimerId = 2001;
    static constexpr UINT_PTR kDismissTimerId = 2002;
    static constexpr UINT WM_HOOK_APPLY_CONFIG        = WM_APP + 1;
    static constexpr UINT WM_HOOK_SHUTDOWN            = WM_APP + 2;
    static constexpr UINT WM_HOOK_RESET_KEYS          = WM_APP + 3;
    static constexpr UINT WM_HOOK_RESET_AND_REINSTALL = WM_APP + 4;
    static constexpr UINT WM_HOOK_REPLAY_MOUSE        = WM_APP + 5;
    static constexpr UINT WM_HOOK_SYNC_HOOKS          = WM_APP + 6;
    static constexpr UINT WM_HOOK_LOG_TOUCHPAD        = WM_APP + 7;

    static std::atomic<Impl*> sInstance;

    EventCallback onEvent;
    const TestHooks* testHooks = nullptr;
    std::thread hookThread;
    std::atomic<DWORD> hookThreadId{ 0 };
    std::atomic<HWND> hookHwnd{ nullptr };
    std::atomic<bool> syncHooksPending{ false };
    std::atomic<bool> wantMouseMove{ false };
    std::atomic<bool> fullscreenGameActive{ false };
    std::atomic<HWND> cachedFgHwnd{ nullptr };
    std::atomic<bool> snipActive{ false };

    std::mutex cfgMu;
    HookConfig pendingCfg{};

    PopupSnapshotStore popupStore;

    HHOOK kbHook = nullptr;
    HHOOK mouseHook = nullptr;
    HWINEVENTHOOK fgEventHook = nullptr;
    HotkeyStateMachine state;
    WinPrecisionTouchpadInput touchpadInput;
    std::atomic<int> touchpadGestureMode{ static_cast<int>(TouchpadLookupMode::ThreeFingerOrForce) };
    std::atomic<bool> hasTouchpadHardware{ false };
    std::atomic<uint64_t> lastTouchpadTriggerMs{ 0 };
    std::atomic<uint64_t> lastHidTapMs{ 0 };
    std::atomic<bool> swallowedF22Down{ false };
    std::atomic<bool> swallowedTouchpadMidDown{ false };

    void refreshForegroundGameCache() {
        HWND fg = GetForegroundWindow();
        cachedFgHwnd.store(fg, std::memory_order_relaxed);
        fullscreenGameActive.store(platform::win32::isGameOrFullscreenForeground(fg),
                                   std::memory_order_relaxed);
    }

    static void CALLBACK fgWinEventProc(HWINEVENTHOOK, DWORD event, HWND,
                                        LONG idObject, LONG, DWORD, DWORD) {
        if (event != EVENT_SYSTEM_FOREGROUND || idObject != OBJID_WINDOW) return;
        if (Impl* self = sInstance.load(std::memory_order_acquire)) {
            self->refreshForegroundGameCache();
            self->syncHooksOnHookThread(false);
        }
    }

    bool isTouchpadLookupSuppressedInGame() const {
        if (testHooks) {
            const bool inGame = testHooks->isFullscreenGameActive && testHooks->isFullscreenGameActive(testHooks->ctx);
            const bool curVis = !testHooks->isCursorVisible || testHooks->isCursorVisible(testHooks->ctx);
            return inGame && !curVis;
        }
        return fullscreenGameActive.load(std::memory_order_relaxed) &&
               !platform::win32::isHardwareCursorVisible();
    }

    void tryEmitTouchpadLookup(int sourceId, PointI pt, uint64_t cooldownMs) {
        if (isTouchpadLookupSuppressedInGame()) return;
        const uint64_t now = GetTickCount64();
        uint64_t prev = lastTouchpadTriggerMs.load(std::memory_order_acquire);
        while (true) {
            if (prev != 0 && now >= prev && (now - prev) < cooldownMs) return;
            if (lastTouchpadTriggerMs.compare_exchange_weak(prev, now, std::memory_order_acq_rel)) break;
        }
        if (HWND hw = hookHwnd.load(std::memory_order_relaxed)) {
            PostMessageW(hw, WM_HOOK_LOG_TOUCHPAD, static_cast<WPARAM>(sourceId),
                         MAKELPARAM(static_cast<SHORT>(pt.x), static_cast<SHORT>(pt.y)));
        }
        HookEvent ev{};
        ev.kind = HookEventKind::Trigger;
        ev.point = pt;
        if (onEvent) onEvent(ev);
    }

    void requestSyncHooks() {
        if (!syncHooksPending.exchange(true, std::memory_order_acq_rel)) {
            if (HWND hw = hookHwnd.load(std::memory_order_acquire)) {
                PostMessageW(hw, WM_HOOK_SYNC_HOOKS, 0, 0);
            } else {
                syncHooksPending.store(false, std::memory_order_release);
            }
        }
    }

    HotkeyOps makeOps() {
        return HotkeyOps{
            [](void* ctx) -> uint64_t {
                auto* s = static_cast<Impl*>(ctx);
                return (s->testHooks && s->testHooks->nowTickMs) ? s->testHooks->nowTickMs(s->testHooks->ctx) : GetTickCount64();
            },
            [](void* ctx, int vk) -> bool {
                auto* s = static_cast<Impl*>(ctx);
                return (s->testHooks && s->testHooks->isVkPhysicallyDown)
                    ? s->testHooks->isVkPhysicallyDown(s->testHooks->ctx, vk)
                    : isCanonicalVkPhysicallyDownWin32(vk);
            },
            [](void* ctx) -> PointI {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->getCursorPos) return s->testHooks->getCursorPos(s->testHooks->ctx);
                POINT pt{}; GetCursorPos(&pt); return { pt.x, pt.y };
            },
            [](void* ctx, const HookEvent& ev) {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->postEvent) { s->testHooks->postEvent(s->testHooks->ctx, ev); return; }
                if (s->onEvent) s->onEvent(ev);
            },
            [](void* ctx, uint32_t delayMs) {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->setHoldTimer) { s->testHooks->setHoldTimer(s->testHooks->ctx, delayMs); return; }
                if (HWND hw = s->hookHwnd.load(std::memory_order_relaxed)) SetTimer(hw, kHoldTimerId, static_cast<UINT>(delayMs), nullptr);
            },
            [](void* ctx) {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->killHoldTimer) { s->testHooks->killHoldTimer(s->testHooks->ctx); return; }
                if (HWND hw = s->hookHwnd.load(std::memory_order_relaxed)) KillTimer(hw, kHoldTimerId);
            },
            [](void* ctx, uint32_t delayMs) {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->setDismissTimer) { s->testHooks->setDismissTimer(s->testHooks->ctx, delayMs); return; }
                if (HWND hw = s->hookHwnd.load(std::memory_order_relaxed)) SetTimer(hw, kDismissTimerId, static_cast<UINT>(delayMs), nullptr);
            },
            [](void* ctx) {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->killDismissTimer) { s->testHooks->killDismissTimer(s->testHooks->ctx); return; }
                if (HWND hw = s->hookHwnd.load(std::memory_order_relaxed)) KillTimer(hw, kDismissTimerId);
            },
            [](void* ctx, PopupSnapshot& out) -> bool {
                return static_cast<Impl*>(ctx)->popupStore.readLockFree(out);
            },
            [](void* ctx, PointI pt) -> uint32_t {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->getDpiAtPoint) return s->testHooks->getDpiAtPoint(s->testHooks->ctx, pt);
                return platform::getDpiAtPoint(pt);
            },
            [](void* ctx, int mouseVk) {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->replayMouseClick) {
                    s->testHooks->replayMouseClick(s->testHooks->ctx, mouseVk);
                    return;
                }
                if (HWND hw = s->hookHwnd.load(std::memory_order_relaxed)) {
                    PostMessageW(hw, WM_HOOK_REPLAY_MOUSE, static_cast<WPARAM>(mouseVk), 0);
                }
            },
            this,
            [](void* ctx) -> bool {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->isCursorVisible) return s->testHooks->isCursorVisible(s->testHooks->ctx);
                return platform::win32::isHardwareCursorVisible();
            },
            [](void* ctx) -> bool {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->isFullscreenGameActive) return s->testHooks->isFullscreenGameActive(s->testHooks->ctx);
                return s->fullscreenGameActive.load(std::memory_order_relaxed);
            },
            [](void* ctx, PointI pt) -> bool {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->isCursorCenterWarp) return s->testHooks->isCursorCenterWarp(s->testHooks->ctx, pt);
                if (!s->fullscreenGameActive.load(std::memory_order_relaxed)) return false;
                HWND fg = s->cachedFgHwnd.load(std::memory_order_relaxed);
                return platform::win32::isCursorPinnedNearWindowCenter(fg, POINT{ pt.x, pt.y }, 24);
            },
            [](void* ctx) -> bool {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->isSnipActive) return s->testHooks->isSnipActive(s->testHooks->ctx);
                if (s->snipActive.load(std::memory_order_acquire)) {
                    HWND veil = FindWindowW(L"HoverDict_SnipVeilWnd", nullptr);
                    if (veil && IsWindowVisible(veil)) return true;
                    s->snipActive.store(false, std::memory_order_release);
                }
                return false;
            }
        };
    }

    bool syncHooksOnHookThread(bool forceReinstall = false) {
        if (forceReinstall) uninstallHooks();
        const bool wantKb = state.isEnabled();
        PopupSnapshot snap{};
        popupStore.readLockFree(snap);
        wantMouseMove.store(state.needsMouseMoveTracking(snap), std::memory_order_release);
        const HotkeyOps ops = makeOps();
        const bool wantMouse = state.needsMouseHook(snap, &ops);

        bool ok = true;
        HINSTANCE hInst = GetModuleHandleW(nullptr);
        if (wantKb) {
            if (!kbHook) {
                kbHook = SetWindowsHookExW(WH_KEYBOARD_LL, kbProc, hInst, 0);
                if (!kbHook) ok = false;
            }
        } else if (kbHook) {
            UnhookWindowsHookEx(kbHook);
            kbHook = nullptr;
        }

        if (wantMouse) {
            if (!mouseHook) {
                mouseHook = SetWindowsHookExW(WH_MOUSE_LL, mouseProc, hInst, 0);
                if (!mouseHook) ok = false;
            }
        } else if (mouseHook) {
            UnhookWindowsHookEx(mouseHook);
            mouseHook = nullptr;
        }

        const bool wantTouchpad = wantKb &&
            (touchpadGestureMode.load(std::memory_order_acquire) == static_cast<int>(TouchpadLookupMode::ThreeFingerOrForce));
        if (HWND hw = hookHwnd.load(std::memory_order_acquire)) {
            touchpadInput.setEnabled(hw, wantTouchpad);
        }
        return ok;
    }

    void uninstallHooks() {
        wantMouseMove.store(false, std::memory_order_release);
        touchpadInput.setEnabled(hookHwnd.load(std::memory_order_acquire), false);
        if (kbHook) { UnhookWindowsHookEx(kbHook); kbHook = nullptr; }
        if (mouseHook) { UnhookWindowsHookEx(mouseHook); mouseHook = nullptr; }
    }

    void hookThreadMain(HookConfig initialCfg, HANDLE readyEvent, bool* outOk) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        hookThreadId.store(GetCurrentThreadId(), std::memory_order_release);

        HINSTANCE hInst = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = hookWndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = kHookMsgClass;
        RegisterClassExW(&wc);

        HWND hw = CreateWindowExW(0, kHookMsgClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, hInst, this);
        if (!hw) { *outOk = false; SetEvent(readyEvent); return; }

        hookHwnd.store(hw, std::memory_order_release);
        refreshForegroundGameCache();
        state.reset(initialCfg, true);
        sInstance.store(this, std::memory_order_release);
        fgEventHook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                                      fgWinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

        if (!syncHooksOnHookThread(true)) {
            logErr("Failed to install global keyboard/mouse hooks on hook thread");
            if (fgEventHook) { UnhookWinEvent(fgEventHook); fgEventHook = nullptr; }
            uninstallHooks();
            sInstance.store(nullptr, std::memory_order_release);
            DestroyWindow(hw);
            hookHwnd.store(nullptr, std::memory_order_release);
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

        state.cancelActiveRegionDrag(makeOps());
        state.cancelPendingHold(makeOps());
        state.cancelDeferredAutoLeave(makeOps());
        if (fgEventHook) { UnhookWinEvent(fgEventHook); fgEventHook = nullptr; }
        uninstallHooks();
        Impl* expected = this;
        sInstance.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
        if (IsWindow(hw)) DestroyWindow(hw);
        hookHwnd.store(nullptr, std::memory_order_release);
    }

    static LRESULT CALLBACK hookWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        Impl* self = nullptr;
        if (msg == WM_NCCREATE) {
            self = static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else {
            self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (self) {
            if (msg == WM_INPUT) {
                if (self->state.isEnabled() &&
                    self->touchpadGestureMode.load(std::memory_order_acquire) == static_cast<int>(TouchpadLookupMode::ThreeFingerOrForce)) {
                    const uint64_t now = GetTickCount64();
                    if (self->touchpadInput.handleRawInput(reinterpret_cast<HRAWINPUT>(lParam), now) ==
                        TouchpadGestureEvent::ThreeFingerTap) {
                        self->lastHidTapMs.store(now, std::memory_order_release);
                        POINT pt{};
                        GetCursorPos(&pt);
                        self->state.cancelPendingHold(self->makeOps());
                        self->tryEmitTouchpadLookup(0, { pt.x, pt.y }, 260ULL);
                    }
                }
                return DefWindowProcW(hwnd, msg, wParam, lParam);
            }
            if (msg == WM_INPUT_DEVICE_CHANGE) {
                self->touchpadInput.onDeviceChange();
                // Fast kernel-table Raw Input scan (<0.05ms, zero SetupAPI/registry I/O on LL hook thread).
                if (wParam == GIDC_ARRIVAL) {
                    RID_DEVICE_INFO info{};
                    info.cbSize = sizeof(info);
                    UINT cb = sizeof(info);
                    if (GetRawInputDeviceInfoW(reinterpret_cast<HANDLE>(lParam), RIDI_DEVICEINFO, &info, &cb) != static_cast<UINT>(-1) &&
                        info.dwType == RIM_TYPEHID && info.hid.usUsagePage == 0x0D && info.hid.usUsage == 0x05) {
                        self->hasTouchpadHardware.store(true, std::memory_order_release);
                    }
                }
                return 0;
            }
            if (msg == WM_TIMER && wParam == kHoldTimerId) {
                self->state.onHoldTimer(self->makeOps());
                self->syncHooksOnHookThread(false);
                return 0;
            }
            if (msg == WM_TIMER && wParam == kDismissTimerId) {
                self->state.onDismissTimer(self->makeOps());
                self->syncHooksOnHookThread(false);
                return 0;
            }
            if (msg == WM_HOOK_APPLY_CONFIG) {
                HookConfig next{};
                { std::lock_guard<std::mutex> lock(self->cfgMu); next = self->pendingCfg; }
                self->state.cancelActiveRegionDrag(self->makeOps());
                self->state.cancelPendingHold(self->makeOps());
                self->state.cancelDeferredAutoLeave(self->makeOps());
                self->state.reset(next, false);
                self->syncHooksOnHookThread(false);
                return 0;
            }
            if (msg == WM_HOOK_RESET_KEYS) {
                self->state.cancelActiveRegionDrag(self->makeOps());
                self->state.cancelPendingHold(self->makeOps());
                self->state.resetKeys();
                self->touchpadInput.reset();
                self->swallowedF22Down.store(false, std::memory_order_release);
                self->swallowedTouchpadMidDown.store(false, std::memory_order_release);
                self->syncHooksOnHookThread(false);
                return 0;
            }
            if (msg == WM_HOOK_RESET_AND_REINSTALL) {
                self->state.cancelActiveRegionDrag(self->makeOps());
                self->state.cancelPendingHold(self->makeOps());
                self->state.resetKeys();
                self->touchpadInput.reset();
                self->swallowedF22Down.store(false, std::memory_order_release);
                self->swallowedTouchpadMidDown.store(false, std::memory_order_release);
                if (!self->syncHooksOnHookThread(true)) logWarn("Hook reinstall partially failed after resume/unlock");
                return 0;
            }
            if (msg == WM_HOOK_SYNC_HOOKS) {
                self->syncHooksPending.store(false, std::memory_order_release);
                self->refreshForegroundGameCache();
                self->state.onPopupStateChanged(self->makeOps());
                self->syncHooksOnHookThread(false);
                return 0;
            }
            if (msg == WM_HOOK_LOG_TOUCHPAD) {
                const char* tag = (wParam == 0) ? "Three-Finger Tap (HID)" : "Three-Finger Tap (System)";
                const int px = static_cast<SHORT>(LOWORD(lParam));
                const int py = static_cast<SHORT>(HIWORD(lParam));
                logInfo(std::string("Touchpad ") + tag + " triggered lookup at (" +
                        std::to_string(px) + ", " + std::to_string(py) + ")");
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

    static LRESULT CALLBACK kbProc(int code, WPARAM wParam, LPARAM lParam) {
        if (code == HC_ACTION) {
            if (Impl* self = sInstance.load(std::memory_order_relaxed)) {
                if (auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam)) {
                    const bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
                    const bool isUp   = (wParam == WM_KEYUP   || wParam == WM_SYSKEYUP);
                    if (isDown || isUp) {
                        // Intercept Windows Precision / legacy touchpad synthetic 3-finger tap (Ctrl+Shift+Win+F22)
                        // so HoverDict triggers cleanly and suppresses the default Windows Search popover.
                        if (kb->vkCode == VK_F22 && self->state.isEnabled() &&
                            !self->isTouchpadLookupSuppressedInGame() &&
                            self->touchpadGestureMode.load(std::memory_order_acquire) == static_cast<int>(TouchpadLookupMode::ThreeFingerOrForce)) {
                            const uint64_t now = GetTickCount64();
                            const uint64_t hidTap = self->lastHidTapMs.load(std::memory_order_acquire);
                            const bool recentHidTap = (hidTap != 0 && now >= hidTap && (now - hidTap) <= 160ULL);
                            const bool winTapChord =
                                isCanonicalVkPhysicallyDownWin32(KeyCode::Super) &&
                                isCanonicalVkPhysicallyDownWin32(KeyCode::Control) &&
                                isCanonicalVkPhysicallyDownWin32(KeyCode::Shift);
                            if (isDown && (recentHidTap || (winTapChord && self->hasTouchpadHardware.load(std::memory_order_acquire)))) {
                                self->swallowedF22Down.store(true, std::memory_order_release);
                                POINT pt{};
                                GetCursorPos(&pt);
                                self->state.cancelPendingHold(self->makeOps());
                                self->tryEmitTouchpadLookup(1, { pt.x, pt.y }, 260ULL);
                                return 1;
                            }
                            if (isUp && self->swallowedF22Down.exchange(false, std::memory_order_acq_rel)) {
                                return 1;
                            }
                        }

                        KeyEvent kev{ static_cast<int>(kb->vkCode), isDown };
                        const HotkeyOps ops = self->makeOps();
                        const bool swallow = self->state.handleKey(kev, ops);
                        PopupSnapshot snap{};
                        self->popupStore.readLockFree(snap);
                        self->wantMouseMove.store(self->state.needsMouseMoveTracking(snap), std::memory_order_release);
                        const bool wantMouse = self->state.needsMouseHook(snap, &ops);
                        if (wantMouse && !self->mouseHook) {
                            // Install synchronously on hookThread so modifier+mouse triggers
                            // (e.g. Alt+LeftDrag) catch the very next click without queue race.
                            self->mouseHook = SetWindowsHookExW(WH_MOUSE_LL, mouseProc, GetModuleHandleW(nullptr), 0);
                        } else if (!wantMouse && self->mouseHook) {
                            self->requestSyncHooks();
                        }
                        if (swallow) return 1;
                    }
                }
            }
        }
        return CallNextHookEx(nullptr, code, wParam, lParam);
    }

    static LRESULT CALLBACK mouseProc(int code, WPARAM wParam, LPARAM lParam) {
        if (code == HC_ACTION) {
            if (Impl* self = sInstance.load(std::memory_order_relaxed)) {
                // Single-instruction standby exit for high-frequency WM_MOUSEMOVE events when no
                // hold/drag/auto-dismiss tracking is active: zero seqlock or struct overhead.
                if (wParam == WM_MOUSEMOVE && !self->wantMouseMove.load(std::memory_order_relaxed)) {
                    return CallNextHookEx(nullptr, code, wParam, lParam);
                }
                if (auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam)) {
                    if (ms->dwExtraInfo == kReplayMouseExtraInfo) {
                        return CallNextHookEx(nullptr, code, wParam, lParam);
                    }
                    if (wParam == WM_MBUTTONDOWN) {
                        // Suppress synthetic Windows middle-click injected right after a HID 3-finger tap
                        // when user mapped Windows' 3-finger tap to Middle Click.
                        const uint64_t now = GetTickCount64();
                        const uint64_t hidTap = self->lastHidTapMs.load(std::memory_order_acquire);
                        if (hidTap != 0 && now >= hidTap && (now - hidTap) <= 120ULL &&
                            self->touchpadGestureMode.load(std::memory_order_acquire) == static_cast<int>(TouchpadLookupMode::ThreeFingerOrForce)) {
                            self->swallowedTouchpadMidDown.store(true, std::memory_order_release);
                            return 1;
                        }
                    } else if (wParam == WM_MBUTTONUP && self->swallowedTouchpadMidDown.exchange(false, std::memory_order_acq_rel)) {
                        return 1;
                    }
                    MouseEvent mev{};
                    if (translateWinMouseMsg(wParam, ms->pt, ms->mouseData, mev)) {
                        const HotkeyOps ops = self->makeOps();
                        const bool swallow = self->state.handleMouse(mev, ops);
                        PopupSnapshot snap{};
                        self->popupStore.readLockFree(snap);
                        self->wantMouseMove.store(self->state.needsMouseMoveTracking(snap), std::memory_order_release);
                        if (wParam != WM_MOUSEMOVE &&
                            self->state.needsMouseHook(snap, &ops) != (self->mouseHook != nullptr)) {
                            self->requestSyncHooks();
                        }
                        if (swallow) return 1;
                    }
                }
            }
        }
        return CallNextHookEx(nullptr, code, wParam, lParam);
    }
};

std::atomic<HotkeyMonitor::Impl*> HotkeyMonitor::Impl::sInstance{ nullptr };

HotkeyMonitor::HotkeyMonitor() : impl_(std::make_unique<Impl>()) {}
HotkeyMonitor::~HotkeyMonitor() { stop(); }

bool HotkeyMonitor::start(EventCallback onEvent, const AppConfig& cfg) {
    stop();
    impl_->onEvent = std::move(onEvent);
    impl_->testHooks = nullptr;
    impl_->hasTouchpadHardware.store(platform::detectTouchpadCapabilities().hasTouchpad, std::memory_order_release);
    impl_->touchpadGestureMode.store(static_cast<int>(parseTouchpadLookupMode(cfg.trackpadLookupGesture)),
                                     std::memory_order_release);
    HookConfig initialCfg = HotkeyStateMachine::buildHookConfig(cfg);

    HANDLE readyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!readyEvent) return false;

    bool ok = false;
    impl_->hookThread = std::thread([this, initialCfg, readyEvent, &ok]() {
        impl_->hookThreadMain(initialCfg, readyEvent, &ok);
    });
    WaitForSingleObject(readyEvent, 5000);
    CloseHandle(readyEvent);
    if (!ok) { stop(); return false; }
    return true;
}

void HotkeyMonitor::stop() {
    if (!impl_) return;
    HWND hw = impl_->hookHwnd.load(std::memory_order_acquire);
    DWORD tid = impl_->hookThreadId.load(std::memory_order_acquire);
    if (hw) PostMessageW(hw, Impl::WM_HOOK_SHUTDOWN, 0, 0);
    else if (tid != 0) PostThreadMessageW(tid, WM_QUIT, 0, 0);
    if (impl_->hookThread.joinable()) impl_->hookThread.join();
    impl_->hookHwnd.store(nullptr, std::memory_order_release);
    impl_->hookThreadId.store(0, std::memory_order_release);
    impl_->syncHooksPending.store(false, std::memory_order_release);
    impl_->onEvent = nullptr;
}

void HotkeyMonitor::updateConfig(const AppConfig& cfg) {
    impl_->touchpadGestureMode.store(static_cast<int>(parseTouchpadLookupMode(cfg.trackpadLookupGesture)),
                                     std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(impl_->cfgMu);
        impl_->pendingCfg = HotkeyStateMachine::buildHookConfig(cfg);
    }
    if (HWND hw = impl_->hookHwnd.load(std::memory_order_acquire)) {
        PostMessageW(hw, Impl::WM_HOOK_APPLY_CONFIG, 0, 0);
    }
}

void HotkeyMonitor::resetKeyState() {
    if (HWND hw = impl_->hookHwnd.load(std::memory_order_acquire)) {
        PostMessageW(hw, Impl::WM_HOOK_RESET_KEYS, 0, 0);
    }
}

void HotkeyMonitor::resetAndReinstall() {
    if (HWND hw = impl_->hookHwnd.load(std::memory_order_acquire)) {
        PostMessageW(hw, Impl::WM_HOOK_RESET_AND_REINSTALL, 0, 0);
    }
}

bool HotkeyMonitor::isHealthy() const {
    return impl_ && impl_->hookHwnd.load(std::memory_order_acquire) != nullptr;
}

void HotkeyMonitor::updatePopupState(bool visible, const RectI& cardRect, const RectI& anchorWordRect,
                                     bool isNewShow, bool pinned, bool requireEnterBeforeAutoLeave,
                                     bool ttsHoldAutoLeave) {
    // Only wake hook thread when visibility/pin/TTS-hold/generation changes (not on height animation frames).
    if (impl_->popupStore.update(visible, cardRect, anchorWordRect, isNewShow, pinned,
                                 requireEnterBeforeAutoLeave, ttsHoldAutoLeave)) {
        if (impl_->testHooks) {
            impl_->state.onPopupStateChanged(impl_->makeOps());
        } else {
            impl_->requestSyncHooks();
        }
    }
}

void HotkeyMonitor::setSnipActive(bool active) {
    if (impl_) impl_->snipActive.store(active, std::memory_order_release);
}

void HotkeyMonitor::notifyWorkspaceChanged(int64_t /*frontPid*/, const std::string& /*bundleIdUtf8*/) {}

uint64_t HotkeyMonitor::hookThreadId() const {
    return impl_ ? static_cast<uint64_t>(impl_->hookThreadId.load(std::memory_order_acquire)) : 0ULL;
}

void HotkeyMonitor::attachTestHooks(const TestHooks* hooks, const AppConfig& cfg) {
    impl_->testHooks = hooks;
    impl_->state.reset(HotkeyStateMachine::buildHookConfig(cfg), true);
}

bool HotkeyMonitor::feedKeyForTest(const KeyEvent& ev) {
    return impl_->state.handleKey(ev, impl_->makeOps());
}

bool HotkeyMonitor::feedMouseForTest(const MouseEvent& ev) {
    return impl_->state.handleMouse(ev, impl_->makeOps());
}

void HotkeyMonitor::fireHoldTimerForTest() {
    impl_->state.onHoldTimer(impl_->makeOps());
}

void HotkeyMonitor::fireDismissTimerForTest() {
    impl_->state.onDismissTimer(impl_->makeOps());
}

void HotkeyMonitor::resetKeyStateForTest() {
    auto ops = impl_->makeOps();
    impl_->state.cancelActiveRegionDrag(ops);
    impl_->state.cancelPendingHold(ops);
    impl_->state.cancelDeferredAutoLeave(ops);
    impl_->state.resetKeys();
}

} // namespace hoverdict
