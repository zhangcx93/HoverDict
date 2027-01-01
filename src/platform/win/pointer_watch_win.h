#pragma once

#include <windows.h>

#include <functional>

namespace hoverdict {
namespace platform {
namespace win32 {

// Event-driven background mouse/cursor observer (RIDEV_INPUTSINK + cursor WinEventHook):
// replaces polling timers for click-through windows with 0 Hz idle and native-Hz motion wakeups.
class Win32BackgroundPointerWatch {
public:
    Win32BackgroundPointerWatch() = default;
    ~Win32BackgroundPointerWatch() { setActive(nullptr, false, {}); }
    Win32BackgroundPointerWatch(const Win32BackgroundPointerWatch&) = delete;
    Win32BackgroundPointerWatch& operator=(const Win32BackgroundPointerWatch&) = delete;

    bool setActive(HWND hwnd, bool active, std::function<void()> onCursorVisChanged = {}) {
        if (!active || !hwnd) {
            if (cursorHook_) { UnhookWinEvent(cursorHook_); cursorHook_ = nullptr; }
            if (activeCursorOwner() == this) activeCursorOwner() = nullptr;
            onCursorVis_ = nullptr;
            if (rawRegistered_) {
                RAWINPUTDEVICE rid{ 0x01, 0x02, RIDEV_REMOVE, nullptr };
                RegisterRawInputDevices(&rid, 1, sizeof(rid));
                rawRegistered_ = false;
            }
            hwnd_ = nullptr;
            return false;
        }
        if (rawRegistered_ && hwnd_ == hwnd) return true;
        setActive(nullptr, false, {});
        RAWINPUTDEVICE rid{ 0x01, 0x02, RIDEV_INPUTSINK, hwnd };
        if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) return false;
        hwnd_ = hwnd;
        rawRegistered_ = true;
        onCursorVis_ = std::move(onCursorVisChanged);
        if (onCursorVis_) {
            activeCursorOwner() = this;
            cursorHook_ = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_HIDE, nullptr,
                                          &Win32BackgroundPointerWatch::winEventProc, 0, 0, WINEVENT_OUTOFCONTEXT);
        }
        return true;
    }

    bool isActive() const { return rawRegistered_; }

private:
    static Win32BackgroundPointerWatch*& activeCursorOwner() {
        static Win32BackgroundPointerWatch* owner = nullptr;
        return owner;
    }
    static void CALLBACK winEventProc(HWINEVENTHOOK, DWORD, HWND, LONG idObject, LONG, DWORD, DWORD) {
        if (idObject != OBJID_CURSOR) return;
        if (auto* self = activeCursorOwner(); self && self->onCursorVis_) self->onCursorVis_();
    }

    HWND hwnd_ = nullptr;
    bool rawRegistered_ = false;
    HWINEVENTHOOK cursorHook_ = nullptr;
    std::function<void()> onCursorVis_;
};

} // namespace win32
} // namespace platform
} // namespace hoverdict
