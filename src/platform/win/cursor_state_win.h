#pragma once

#include "platform/win/win32_window_utils.h"

#include <windows.h>
#include <atomic>
#include <cstdint>

namespace hoverdict {
namespace platform {
namespace win32 {

#ifndef CURSOR_SUPPRESSED
#define CURSOR_SUPPRESSED 0x00000002
#endif

#ifndef SPI_GETMOUSEWHEELROUTING
#define SPI_GETMOUSEWHEELROUTING 0x201C
#endif

#ifndef MOUSEWHEEL_ROUTING_FOCUS
#define MOUSEWHEEL_ROUTING_FOCUS 0
#endif

inline bool isRectClippedSmallerThanVirtualScreen(const RECT& clipRc,
                                                  int vx, int vy, int vw, int vh) {
    if (clipRc.right <= clipRc.left || clipRc.bottom <= clipRc.top) return false;
    if (vw <= 0 || vh <= 0) return false;
    return (clipRc.left > vx + 2) ||
           (clipRc.top > vy + 2) ||
           (clipRc.right < vx + vw - 2) ||
           (clipRc.bottom < vy + vh - 2);
}

inline bool isClippedSmallerThanDesktop(const RECT& clipRc) {
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0) {
        vx = 0;
        vy = 0;
        vw = GetSystemMetrics(SM_CXSCREEN);
        vh = GetSystemMetrics(SM_CYSCREEN);
    }
    return isRectClippedSmallerThanVirtualScreen(clipRc, vx, vy, vw, vh);
}

inline bool queryInactiveWheelRoutingEnabled() {
    DWORD routing = 1;
    if (!SystemParametersInfoW(SPI_GETMOUSEWHEELROUTING, 0, &routing, 0)) {
        return false;
    }
    return routing != MOUSEWHEEL_ROUTING_FOCUS;
}

// Process-wide lock-free Win32 foreground-game, mouselook cursor-lock, and highlight-activity cache.
// Updated strictly via discrete WinEvents outside WH_KEYBOARD_LL / WH_MOUSE_LL so the high-priority
// input hook thread reads cached state in ~1ns with zero cross-process syscalls.
struct WinCursorState {
    std::atomic<bool> fullscreenGameActive{ false };
    std::atomic<HWND> fgHwnd{ nullptr };
    std::atomic<bool> fgCenterValid{ false };
    std::atomic<int>  fgCenterX{ 0 };
    std::atomic<int>  fgCenterY{ 0 };
    std::atomic<bool> mouselookCursorLocked{ false };
    std::atomic<bool> inactiveWheelRoutingEnabled{ true };

    std::atomic<HWND> highlightNotifyHwnd{ nullptr };
    std::atomic<UINT> highlightNotifyMsg{ 0 };
    std::atomic<bool> highlightActivityQueued{ false };

    // Updates mouselookCursorLocked from OS CURSORINFO + GetClipCursor.
    // Desktop typing pointer-vanish (SPI_GETMOUSEVANISH) and touch CURSOR_SUPPRESSED neither
    // clip the cursor nor run as fullscreen games, so mouselookCursorLocked stays false.
    // Returns true if mouselookCursorLocked or fullscreenGameActive changed.
    bool refreshCursorLock() {
        CURSORINFO ci{};
        ci.cbSize = sizeof(ci);
        const bool gotCi = (GetCursorInfo(&ci) != FALSE);
        const bool touchSuppressed = gotCi && ((ci.flags & CURSOR_SUPPRESSED) != 0);
        const bool cursorShowing = !gotCi || touchSuppressed ||
            (((ci.flags & CURSOR_SHOWING) != 0) && ci.hCursor != nullptr);

        bool gamePromoted = false;
        bool nextLocked = false;
        if (!cursorShowing) {
            bool inGame = fullscreenGameActive.load(std::memory_order_acquire);
            RECT clipRc{};
            const bool clipped = GetClipCursor(&clipRc) && isClippedSmallerThanDesktop(clipRc);
            if (!inGame && !clipped) {
                // Re-probe foreground window on discrete cursor hide in case an app toggled
                // borderless fullscreen in-place (e.g. Alt+Enter) without EVENT_SYSTEM_FOREGROUND.
                HWND fg = GetForegroundWindow();
                if (isGameOrFullscreenForeground(fg)) {
                    inGame = true;
                    fgHwnd.store(fg, std::memory_order_relaxed);
                    RECT wr{};
                    if (fg && GetWindowRect(fg, &wr)) {
                        const int w = wr.right - wr.left;
                        const int h = wr.bottom - wr.top;
                        if (w >= 320 && h >= 240) {
                            fgCenterX.store(wr.left + w / 2, std::memory_order_relaxed);
                            fgCenterY.store(wr.top + h / 2, std::memory_order_relaxed);
                            fgCenterValid.store(true, std::memory_order_release);
                        }
                    }
                    gamePromoted = !fullscreenGameActive.exchange(true, std::memory_order_acq_rel);
                }
            }
            nextLocked = inGame || clipped;
        }
        const bool lockChanged =
            (mouselookCursorLocked.exchange(nextLocked, std::memory_order_acq_rel) != nextLocked);
        return lockChanged || gamePromoted;
    }

    // Refreshes foreground game state, window center, SPI_GETMOUSEWHEELROUTING, and cursor lock.
    // Returns true if any hook-gating predicate changed.
    bool refreshForegroundAndRouting() {
        HWND fg = GetForegroundWindow();
        fgHwnd.store(fg, std::memory_order_relaxed);

        RECT wr{};
        if (fg && GetWindowRect(fg, &wr)) {
            const int w = wr.right - wr.left;
            const int h = wr.bottom - wr.top;
            if (w >= 320 && h >= 240) {
                fgCenterX.store(wr.left + w / 2, std::memory_order_relaxed);
                fgCenterY.store(wr.top + h / 2, std::memory_order_relaxed);
                fgCenterValid.store(true, std::memory_order_release);
            } else {
                fgCenterValid.store(false, std::memory_order_release);
            }
        } else {
            fgCenterValid.store(false, std::memory_order_release);
        }

        const bool nextGame = isGameOrFullscreenForeground(fg);
        const bool gameChanged =
            (fullscreenGameActive.exchange(nextGame, std::memory_order_acq_rel) != nextGame);

        const bool nextRouting = queryInactiveWheelRoutingEnabled();
        const bool routingChanged =
            (inactiveWheelRoutingEnabled.exchange(nextRouting, std::memory_order_acq_rel) != nextRouting);

        const bool lockChanged = refreshCursorLock();
        return gameChanged || routingChanged || lockChanged;
    }

    bool isPointNearForegroundGameCenter(int x, int y, int tolPx = 24) const {
        if (!fullscreenGameActive.load(std::memory_order_relaxed) ||
            !fgCenterValid.load(std::memory_order_acquire)) {
            return false;
        }
        const int cx = fgCenterX.load(std::memory_order_relaxed);
        const int cy = fgCenterY.load(std::memory_order_relaxed);
        return (x >= cx - tolPx && x <= cx + tolPx &&
                y >= cy - tolPx && y <= cy + tolPx);
    }

    void notifyHighlightInputActivity() {
        HWND hw = highlightNotifyHwnd.load(std::memory_order_relaxed);
        if (!hw) return;
        if (!highlightActivityQueued.exchange(true, std::memory_order_acq_rel)) {
            const UINT msg = highlightNotifyMsg.load(std::memory_order_relaxed);
            if (!msg || !PostMessageW(hw, msg, 0, 0)) {
                highlightActivityQueued.store(false, std::memory_order_release);
            }
        }
    }
};

inline WinCursorState& cursorState() {
    static WinCursorState sState{};
    return sState;
}

} // namespace win32
} // namespace platform
} // namespace hoverdict
