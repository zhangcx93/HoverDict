#include "input/hotkey_monitor.h"
#include "input/touchpad_gesture.h"
#include "input/win/touchpad_input_win.h"
#include "common/log.h"
#include "platform/display.h"
#include "platform/platform.h"
#include "platform/win/cursor_state_win.h"
#include "platform/win/win32_window_utils.h"

#include <windows.h>
#include <atomic>
#include <iterator>
#include <mutex>
#include <thread>

namespace hoverdict {

namespace {

constexpr wchar_t kHookMsgClass[] = L"HoverDict_HookMsgOnlyWnd";
constexpr ULONG_PTR kReplayMouseExtraInfo = 0x48445250ULL; // "HDRP"

inline bool isModifierVkWin32(DWORD vk) {
    return (vk >= VK_LSHIFT && vk <= VK_RMENU) ||
           (vk >= VK_SHIFT && vk <= VK_MENU) ||
           vk == VK_LWIN || vk == VK_RWIN;
}

inline bool isMouseButtonVkWin32(int vk) {
    return vk == KeyCode::LButton || vk == KeyCode::RButton || vk == KeyCode::MButton ||
           vk == KeyCode::XButton1 || vk == KeyCode::XButton2;
}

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
    AppConfig lastConfig{};
    bool hasLastConfig = false;
    const TestHooks* testHooks = nullptr;
    std::thread hookThread;
    std::atomic<DWORD> hookThreadId{ 0 };
    std::atomic<HWND> hookHwnd{ nullptr };
    std::atomic<bool> syncHooksPending{ false };
    std::atomic<bool> wantAllKeys{ false };
    std::atomic<bool> wantMouseMove{ false };
    std::atomic<bool> hasActiveHookState{ false };
    std::atomic<bool> sawTouchpadActivity{ false };
    std::atomic<bool> snipActive{ false };

    // Out-of-context WinEvent hooks hosted on the caller UI message loop (never on hookThread).
    DWORD winEventThreadId = 0;
    HWINEVENTHOOK fgEventHook = nullptr;
    HWINEVENTHOOK moveSizeEventHook = nullptr;
    HWINEVENTHOOK cursorEventHook = nullptr;

    std::mutex cfgMu;
    HookConfig pendingCfg{};

    PopupSnapshotStore popupStore;

    // hookThread-exclusive state
    HHOOK kbHook = nullptr;
    HHOOK mouseHook = nullptr;
    HotkeyStateMachine state;
    uint8_t configuredNonModVks[16]{};
    uint8_t configuredNonModCount = 0;
    uint8_t lastSkippedNonModVk = 0;
    POINT lastMovePt{};
    bool hasLastMovePt = false;
    bool dismissEmittedInMove = false;

    WinPrecisionTouchpadInput touchpadInput;
    std::atomic<int> touchpadGestureMode{ static_cast<int>(TouchpadLookupMode::ThreeFingerOrForce) };
    std::atomic<bool> hasTouchpadHardware{ false };
    std::atomic<uint64_t> lastTouchpadTriggerMs{ 0 };
    std::atomic<uint64_t> lastHidTapMs{ 0 };
    std::atomic<bool> swallowedF22Down{ false };
    std::atomic<bool> swallowedTouchpadMidDown{ false };

    static void CALLBACK sysWinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd,
                                         LONG idObject, LONG, DWORD, DWORD) {
        if (idObject != OBJID_WINDOW) return;
        if (event != EVENT_SYSTEM_FOREGROUND && event != EVENT_SYSTEM_MOVESIZEEND) return;
        if (event == EVENT_SYSTEM_MOVESIZEEND && hwnd != nullptr && hwnd != GetForegroundWindow()) {
            return;
        }
        if (platform::win32::cursorState().refreshForegroundAndRouting()) {
            if (Impl* self = sInstance.load(std::memory_order_acquire)) {
                self->requestSyncHooks();
            }
        }
    }

    static void CALLBACK cursorWinEventProc(HWINEVENTHOOK, DWORD, HWND,
                                            LONG idObject, LONG, DWORD, DWORD) {
        if (idObject != OBJID_CURSOR) return;
        if (platform::win32::cursorState().refreshCursorLock()) {
            if (Impl* self = sInstance.load(std::memory_order_acquire)) {
                self->requestSyncHooks();
            }
        }
    }

    void installWinEventHooksOnCallerThread() {
        uninstallWinEventHooksOnCallerThread();
        winEventThreadId = GetCurrentThreadId();
        constexpr DWORD kFlags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
        fgEventHook = SetWinEventHook(
            EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, sysWinEventProc, 0, 0, kFlags);
        moveSizeEventHook = SetWinEventHook(
            EVENT_SYSTEM_MOVESIZEEND, EVENT_SYSTEM_MOVESIZEEND, nullptr, sysWinEventProc, 0, 0, kFlags);
        cursorEventHook = SetWinEventHook(
            EVENT_OBJECT_SHOW, EVENT_OBJECT_HIDE, nullptr, cursorWinEventProc, 0, 0, kFlags);
    }

    void uninstallWinEventHooksOnCallerThread() {
        if (winEventThreadId != 0 && GetCurrentThreadId() == winEventThreadId) {
            if (cursorEventHook)   { UnhookWinEvent(cursorEventHook);   cursorEventHook = nullptr; }
            if (moveSizeEventHook) { UnhookWinEvent(moveSizeEventHook); moveSizeEventHook = nullptr; }
            if (fgEventHook)       { UnhookWinEvent(fgEventHook);       fgEventHook = nullptr; }
            winEventThreadId = 0;
        }
    }

    void rebuildConfiguredNonModVksOnHookThread(const HookConfig& hc) {
        configuredNonModCount = 0;
        lastSkippedNonModVk = 0;
        auto addSlice = [&](const uint8_t* arr, uint8_t cnt) {
            for (uint8_t i = 0; i < cnt; ++i) {
                const uint8_t vk = arr[i];
                if (vk == 0 || isModifierVkWin32(vk) || isMouseButtonVkWin32(vk)) continue;
                bool dup = false;
                for (uint8_t k = 0; k < configuredNonModCount; ++k) {
                    if (configuredNonModVks[k] == vk) { dup = true; break; }
                }
                if (!dup && configuredNonModCount < static_cast<uint8_t>(std::size(configuredNonModVks))) {
                    configuredNonModVks[configuredNonModCount++] = vk;
                }
            }
        };
        addSlice(hc.targetVks, hc.targetCount);
        if (hc.paragraphEnabled) addSlice(hc.paraShortcutVks, hc.paraShortcutCount);
        addSlice(hc.captionShortcutVks, hc.captionShortcutCount);
    }

    bool isLiveCursorVisible() const {
        return !platform::win32::cursorState().mouselookCursorLocked.load(std::memory_order_acquire);
    }

    bool isSnipCurrentlyActive() {
        if (snipActive.load(std::memory_order_acquire)) {
            HWND veil = FindWindowW(L"HoverDict_SnipVeilWnd", nullptr);
            if (veil && IsWindowVisible(veil)) return true;
            snipActive.store(false, std::memory_order_release);
        }
        return false;
    }

    bool computeWantMouse(const PopupSnapshot& snap, const HotkeyOps& ops) const {
        return platform::win32::cursorState().inactiveWheelRoutingEnabled.load(std::memory_order_relaxed)
            ? state.needsMouseButtonTapMac(snap, &ops)
            : state.needsMouseHook(snap, &ops);
    }

    void updateMoveTrackingOnHookThread(bool nextWantMove) {
        const bool prev = wantMouseMove.exchange(nextWantMove, std::memory_order_acq_rel);
        if (!nextWantMove || !prev) {
            hasLastMovePt = false;
        }
    }

    void syncPredicatesOnHookThread(const PopupSnapshot& snap) {
        const bool snip = isSnipCurrentlyActive();
        wantAllKeys.store(state.needsKeyDownUpTap(snap, snip), std::memory_order_release);
        updateMoveTrackingOnHookThread(state.needsMouseMoveTracking(snap));
        hasActiveHookState.store(state.hasActiveState(), std::memory_order_release);
    }

    bool isTouchpadLookupSuppressedInGame() const {
        if (testHooks) {
            const bool inGame = testHooks->isFullscreenGameActive && testHooks->isFullscreenGameActive(testHooks->ctx);
            const bool curVis = !testHooks->isCursorVisible || testHooks->isCursorVisible(testHooks->ctx);
            return inGame && !curVis;
        }
        const auto& cs = platform::win32::cursorState();
        return cs.fullscreenGameActive.load(std::memory_order_relaxed) &&
               cs.mouselookCursorLocked.load(std::memory_order_relaxed);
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
                if (ev.kind == HookEventKind::Dismiss) s->dismissEmittedInMove = true;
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
                return s->isLiveCursorVisible();
            },
            [](void* ctx) -> bool {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->isFullscreenGameActive) return s->testHooks->isFullscreenGameActive(s->testHooks->ctx);
                return platform::win32::cursorState().fullscreenGameActive.load(std::memory_order_relaxed);
            },
            [](void* ctx, PointI pt) -> bool {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->isCursorCenterWarp) return s->testHooks->isCursorCenterWarp(s->testHooks->ctx, pt);
                return platform::win32::cursorState().isPointNearForegroundGameCenter(pt.x, pt.y, 24);
            },
            [](void* ctx) -> bool {
                auto* s = static_cast<Impl*>(ctx);
                if (s->testHooks && s->testHooks->isSnipActive) return s->testHooks->isSnipActive(s->testHooks->ctx);
                return s->isSnipCurrentlyActive();
            }
        };
    }

    bool syncHooksOnHookThread(bool forceReinstall = false) {
        if (forceReinstall) uninstallHooks();
        const bool wantKb = state.isEnabled();
        PopupSnapshot snap{};
        popupStore.readLockFree(snap);
        syncPredicatesOnHookThread(snap);
        const HotkeyOps ops = makeOps();
        const bool wantMouse = computeWantMouse(snap, ops);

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
            if (!wantTouchpad) sawTouchpadActivity.store(false, std::memory_order_release);
        }
        return ok;
    }

    void uninstallHooks() {
        wantAllKeys.store(false, std::memory_order_release);
        updateMoveTrackingOnHookThread(false);
        touchpadInput.setEnabled(hookHwnd.load(std::memory_order_acquire), false);
        sawTouchpadActivity.store(false, std::memory_order_release);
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
        rebuildConfiguredNonModVksOnHookThread(initialCfg);
        hasLastMovePt = false;
        state.reset(initialCfg, true);
        sInstance.store(this, std::memory_order_release);

        if (!syncHooksOnHookThread(true)) {
            logErr("Failed to install global keyboard/mouse hooks on hook thread");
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
                    self->sawTouchpadActivity.store(true, std::memory_order_relaxed);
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
                KillTimer(hwnd, wParam);
                self->state.onHoldTimer(self->makeOps());
                self->syncHooksOnHookThread(false);
                return 0;
            }
            if (msg == WM_TIMER && wParam == kDismissTimerId) {
                KillTimer(hwnd, wParam);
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
                self->rebuildConfiguredNonModVksOnHookThread(next);
                self->state.reset(next, false);
                self->syncHooksOnHookThread(false);
                return 0;
            }
            if (msg == WM_HOOK_RESET_KEYS) {
                self->state.cancelActiveRegionDrag(self->makeOps());
                self->state.cancelPendingHold(self->makeOps());
                self->state.resetKeys();
                self->lastSkippedNonModVk = 0;
                self->touchpadInput.reset();
                self->sawTouchpadActivity.store(false, std::memory_order_release);
                self->swallowedF22Down.store(false, std::memory_order_release);
                self->swallowedTouchpadMidDown.store(false, std::memory_order_release);
                self->syncHooksOnHookThread(false);
                return 0;
            }
            if (msg == WM_HOOK_RESET_AND_REINSTALL) {
                self->state.cancelActiveRegionDrag(self->makeOps());
                self->state.cancelPendingHold(self->makeOps());
                self->state.resetKeys();
                self->lastSkippedNonModVk = 0;
                self->touchpadInput.reset();
                self->sawTouchpadActivity.store(false, std::memory_order_release);
                self->swallowedF22Down.store(false, std::memory_order_release);
                self->swallowedTouchpadMidDown.store(false, std::memory_order_release);
                if (!self->syncHooksOnHookThread(true)) logWarn("Hook reinstall partially failed after resume/unlock");
                return 0;
            }
            if (msg == WM_HOOK_SYNC_HOOKS) {
                self->syncHooksPending.store(false, std::memory_order_release);
                self->hasLastMovePt = false;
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
                        if (isDown) {
                            platform::win32::cursorState().notifyHighlightInputActivity();
                        }
                        const DWORD vk = kb->vkCode;

                        // Intercept Windows Precision / legacy touchpad synthetic 3-finger tap (Ctrl+Shift+Win+F22)
                        // so HoverDict triggers cleanly and suppresses the default Windows Search popover.
                        if (vk == VK_F22) {
                            if (isUp && self->swallowedF22Down.exchange(false, std::memory_order_acq_rel)) {
                                return 1;
                            }
                            if (isDown && self->state.isEnabled() &&
                                !self->isTouchpadLookupSuppressedInGame() &&
                                self->touchpadGestureMode.load(std::memory_order_acquire) ==
                                    static_cast<int>(TouchpadLookupMode::ThreeFingerOrForce)) {
                                const uint64_t now = GetTickCount64();
                                const uint64_t hidTap = self->lastHidTapMs.load(std::memory_order_acquire);
                                const bool recentHidTap = (hidTap != 0 && now >= hidTap && (now - hidTap) <= 160ULL);
                                const bool winTapChord =
                                    isCanonicalVkPhysicallyDownWin32(KeyCode::Super) &&
                                    isCanonicalVkPhysicallyDownWin32(KeyCode::Control) &&
                                    isCanonicalVkPhysicallyDownWin32(KeyCode::Shift);
                                if (recentHidTap || (winTapChord && self->hasTouchpadHardware.load(std::memory_order_acquire))) {
                                    self->swallowedF22Down.store(true, std::memory_order_release);
                                    POINT pt{};
                                    GetCursorPos(&pt);
                                    self->state.cancelPendingHold(self->makeOps());
                                    self->tryEmitTouchpadLookup(1, { pt.x, pt.y }, 260ULL);
                                    return 1;
                                }
                            }
                        }

                        const bool wantAll = self->wantAllKeys.load(std::memory_order_relaxed);
                        if (!wantAll && !isModifierVkWin32(vk)) {
                            if (isDown) {
                                if (vk > 0 && vk < 256 && vk != KeyCode::Escape) {
                                    self->lastSkippedNonModVk = static_cast<uint8_t>(vk);
                                }
                            } else if (vk == self->lastSkippedNonModVk) {
                                self->lastSkippedNonModVk = 0;
                            }
                            return CallNextHookEx(nullptr, code, wParam, lParam);
                        }

                        const HotkeyOps ops = self->makeOps();
                        if (isDown && !wantAll) {
                            for (uint8_t i = 0; i < self->configuredNonModCount; ++i) {
                                const uint8_t pvk = self->configuredNonModVks[i];
                                if ((GetAsyncKeyState(pvk) & 0x8000) != 0) {
                                    self->state.handleKey({ static_cast<int>(pvk), true }, ops);
                                }
                            }
                            const uint8_t extraVk = self->lastSkippedNonModVk;
                            if (extraVk != 0) {
                                bool dup = false;
                                for (uint8_t i = 0; i < self->configuredNonModCount; ++i) {
                                    if (self->configuredNonModVks[i] == extraVk) { dup = true; break; }
                                }
                                if (!dup && (GetAsyncKeyState(extraVk) & 0x8000) != 0) {
                                    self->state.handleKey({ static_cast<int>(extraVk), true }, ops);
                                }
                            }
                        }

                        KeyEvent kev{ static_cast<int>(vk), isDown };
                        const bool swallow = self->state.handleKey(kev, ops);
                        PopupSnapshot snap{};
                        self->popupStore.readLockFree(snap);
                        self->syncPredicatesOnHookThread(snap);
                        const bool wantMouse = self->computeWantMouse(snap, ops);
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
                if (wParam == WM_MOUSEMOVE) {
                    // Single-instruction standby exit when no hold/drag/auto-dismiss tracking is active.
                    if (!self->wantMouseMove.load(std::memory_order_relaxed)) {
                        return CallNextHookEx(nullptr, code, wParam, lParam);
                    }
                    if (auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam)) {
                        if (ms->dwExtraInfo == kReplayMouseExtraInfo) {
                            return CallNextHookEx(nullptr, code, wParam, lParam);
                        }
                        // Sub-pixel high-Hz (4-8 kHz) deduplication on identical integer screen pixels.
                        if (self->hasLastMovePt &&
                            ms->pt.x == self->lastMovePt.x &&
                            ms->pt.y == self->lastMovePt.y) {
                            return CallNextHookEx(nullptr, code, wParam, lParam);
                        }
                        self->lastMovePt = ms->pt;
                        self->hasLastMovePt = true;

                        MouseEvent mev{};
                        mev.kind = MouseEventKind::Move;
                        mev.point = { ms->pt.x, ms->pt.y };
                        self->dismissEmittedInMove = false;
                        self->state.handleMouse(mev, self->makeOps());
                        if (self->dismissEmittedInMove &&
                            !self->state.isHoldPending() &&
                            !self->state.isRegionDragActive()) {
                            self->updateMoveTrackingOnHookThread(false);
                        }
                    }
                    return CallNextHookEx(nullptr, code, wParam, lParam);
                }

                if (auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam)) {
                    if (ms->dwExtraInfo == kReplayMouseExtraInfo) {
                        return CallNextHookEx(nullptr, code, wParam, lParam);
                    }
                    if (wParam == WM_MOUSEWHEEL || wParam == WM_MOUSEHWHEEL ||
                        wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN ||
                        wParam == WM_MBUTTONDOWN || wParam == WM_XBUTTONDOWN) {
                        platform::win32::cursorState().notifyHighlightInputActivity();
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
                        self->syncPredicatesOnHookThread(snap);
                        if (self->computeWantMouse(snap, ops) != (self->mouseHook != nullptr)) {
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
    impl_->lastConfig = cfg;
    impl_->hasLastConfig = true;
    impl_->testHooks = nullptr;
    impl_->hasTouchpadHardware.store(platform::detectTouchpadCapabilities().hasTouchpad, std::memory_order_release);
    impl_->touchpadGestureMode.store(static_cast<int>(parseTouchpadLookupMode(cfg.trackpadLookupGesture)),
                                     std::memory_order_release);
    platform::win32::cursorState().refreshForegroundAndRouting();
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

    impl_->installWinEventHooksOnCallerThread();
    return true;
}

void HotkeyMonitor::stop() {
    if (!impl_) return;
    impl_->hasLastConfig = false;
    impl_->uninstallWinEventHooksOnCallerThread();
    HWND hw = impl_->hookHwnd.load(std::memory_order_acquire);
    DWORD tid = impl_->hookThreadId.load(std::memory_order_acquire);
    if (hw) PostMessageW(hw, Impl::WM_HOOK_SHUTDOWN, 0, 0);
    else if (tid != 0) PostThreadMessageW(tid, WM_QUIT, 0, 0);
    if (impl_->hookThread.joinable()) impl_->hookThread.join();
    impl_->hookHwnd.store(nullptr, std::memory_order_release);
    impl_->hookThreadId.store(0, std::memory_order_release);
    impl_->syncHooksPending.store(false, std::memory_order_release);
    impl_->wantAllKeys.store(false, std::memory_order_release);
    impl_->wantMouseMove.store(false, std::memory_order_release);
    impl_->hasActiveHookState.store(false, std::memory_order_release);
    impl_->sawTouchpadActivity.store(false, std::memory_order_release);
    impl_->swallowedF22Down.store(false, std::memory_order_release);
    impl_->swallowedTouchpadMidDown.store(false, std::memory_order_release);
    impl_->onEvent = nullptr;
}

void HotkeyMonitor::updateConfig(const AppConfig& cfg) {
    if (impl_->hasLastConfig) {
        const auto& prev = impl_->lastConfig;
        const bool same =
            (prev.enabled == cfg.enabled) &&
            (prev.shortcutVks == cfg.shortcutVks) &&
            (prev.holdMs == cfg.holdMs) &&
            (prev.autoDismissOnLeave == cfg.autoDismissOnLeave) &&
            (prev.paragraphTranslateEnabled == cfg.paragraphTranslateEnabled) &&
            (prev.paragraphDragVks == cfg.paragraphDragVks) &&
            (prev.paragraphShortcutVks == cfg.paragraphShortcutVks) &&
            (prev.captionShortcutVks == cfg.captionShortcutVks) &&
            (prev.trackpadLookupGesture == cfg.trackpadLookupGesture) &&
            (prev.prefetchMode == cfg.prefetchMode);
        if (same) return;
    }
    impl_->lastConfig = cfg;
    impl_->hasLastConfig = true;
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
    if (!impl_) return;
    if (!impl_->hasActiveHookState.load(std::memory_order_acquire) &&
        !impl_->sawTouchpadActivity.load(std::memory_order_acquire) &&
        !impl_->swallowedF22Down.load(std::memory_order_acquire) &&
        !impl_->swallowedTouchpadMidDown.load(std::memory_order_acquire)) {
        return;
    }
    if (HWND hw = impl_->hookHwnd.load(std::memory_order_acquire)) {
        PostMessageW(hw, Impl::WM_HOOK_RESET_KEYS, 0, 0);
    }
}

void HotkeyMonitor::resetAndReinstall() {
    if (!impl_) return;
    platform::win32::cursorState().refreshForegroundAndRouting();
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
    if (!impl_) return;
    impl_->snipActive.store(active, std::memory_order_release);
    if (active) {
        impl_->wantAllKeys.store(true, std::memory_order_release);
    } else if (!impl_->testHooks) {
        impl_->requestSyncHooks();
    }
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
