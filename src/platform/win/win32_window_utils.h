#pragma once

#include <windows.h>
#include <dwmapi.h>
#include <cstdint>
#include <cwchar>
#include <iterator>

namespace hoverdict {
namespace platform {
namespace win32 {

inline bool isHoverDictOverlayClass(const wchar_t* cls) {
    return cls && (wcscmp(cls, L"HoverDict_PopupCardWnd") == 0 ||
                   wcscmp(cls, L"HoverDict_WordHighlightWnd") == 0 ||
                   wcscmp(cls, L"HoverDict_ControllerWnd") == 0 ||
                   wcscmp(cls, L"HoverDict_LiveCaptionWnd") == 0 ||
                   wcscmp(cls, L"HoverDict_RegionBoxWnd") == 0 ||
                   wcscmp(cls, L"HoverDict_SnipHintWnd") == 0 ||
                   wcscmp(cls, L"HoverDict_SnipVeilWnd") == 0);
}

inline bool isHoverDictOverlayWindow(HWND hwnd) {
    if (!hwnd) return false;
    wchar_t cls[96]{};
    return GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) > 0 &&
           isHoverDictOverlayClass(cls);
}

inline bool isWindowCloaked(HWND hwnd) {
    DWORD cloaked = 0;
    return hwnd &&
           SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
           cloaked != 0;
}

inline bool queryExtendedWindowRect(HWND hwnd, RECT& outRc) {
    if (!hwnd) return false;
    return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &outRc, sizeof(outRc))) ||
           GetWindowRect(hwnd, &outRc) != FALSE;
}

inline bool isDesktopOrTaskbarClass(const wchar_t* cls) {
    return cls && (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
                   wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
                   wcscmp(cls, L"NotifyIconOverflowWindow") == 0 ||
                   wcscmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0);
}

inline bool isKnownGameEngineWindowClass(const wchar_t* cls) {
    if (!cls || !*cls) return false;
    static constexpr const wchar_t* kExactClasses[] = {
        L"UnityWndClass", L"TankWindowClass", L"UnrealWindow", L"SDL_app",
        L"GLFW30", L"CryENGINE", L"Valve001", L"Source2WndClass",
        L"RiotWindowClass", L"grcWindow", L"Creation Kit", L"Skyrim Special Edition"
    };
    for (const wchar_t* c : kExactClasses) {
        if (_wcsicmp(cls, c) == 0) return true;
    }
    return _wcsnicmp(cls, L"Anvil", 5) == 0 || _wcsnicmp(cls, L"REEngine", 8) == 0;
}

inline bool containsInsensitiveW(const wchar_t* hay, const wchar_t* needle) {
    if (!hay || !needle || !*needle) return false;
    const size_t nLen = wcslen(needle);
    for (const wchar_t* p = hay; *p; ++p) {
        if (_wcsnicmp(p, needle, nLen) == 0) return true;
    }
    return false;
}

inline bool isScreenshotOverlayClass(const wchar_t* cls) {
    if (!cls || !*cls || isHoverDictOverlayClass(cls) || isDesktopOrTaskbarClass(cls)) return false;
    return containsInsensitiveW(cls, L"SnapshotWnd") ||
           containsInsensitiveW(cls, L"ScreenCapture") ||
           containsInsensitiveW(cls, L"ScreenClip") ||
           containsInsensitiveW(cls, L"Snipaste") ||
           containsInsensitiveW(cls, L"PixPin");
}

inline bool windowCoversItsMonitor(HWND hwnd, RECT* outWr = nullptr) {
    if (!hwnd) return false;
    RECT wr{};
    if (!GetWindowRect(hwnd, &wr)) return false;
    if (outWr) *outWr = wr;
    HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (!hMon || !GetMonitorInfoW(hMon, &mi)) return false;
    return wr.left <= mi.rcMonitor.left && wr.top <= mi.rcMonitor.top &&
           wr.right >= mi.rcMonitor.right && wr.bottom >= mi.rcMonitor.bottom;
}

inline bool isHardwareCursorVisible() {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    return !GetCursorInfo(&ci) || ((ci.flags & CURSOR_SHOWING) != 0 && ci.hCursor != nullptr);
}

inline bool isCursorPinnedNearWindowCenter(HWND hwnd, POINT pt, int tolPx = 14) {
    if (!hwnd || isHardwareCursorVisible()) return false;
    RECT wr{};
    if (!GetWindowRect(hwnd, &wr)) return false;
    const int w = wr.right - wr.left, h = wr.bottom - wr.top;
    if (w < 320 || h < 240) return false;
    const int midX = wr.left + w / 2;
    const int midY = wr.top + h / 2;
    return (pt.x >= midX - tolPx && pt.x <= midX + tolPx &&
            pt.y >= midY - tolPx && pt.y <= midY + tolPx);
}

inline bool isScreenshotProcessWindow(HWND hwnd, bool& outIsDedicatedSnipProc, bool& outIsImWithSnip) {
    outIsDedicatedSnipProc = false;
    outIsImWithSnip = false;
    if (!hwnd) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) return false;

    struct CachedProcProbe {
        DWORD pid = 0;
        bool dedicated = false;
        bool imSnip = false;
    };
    thread_local CachedProcProbe sCache{};
    if (sCache.pid == pid) {
        outIsDedicatedSnipProc = sCache.dedicated;
        outIsImWithSnip = sCache.imSnip;
        return outIsDedicatedSnipProc || outIsImWithSnip;
    }

    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) {
        sCache = { pid, false, false };
        return false;
    }
    wchar_t pathBuf[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(pathBuf));
    bool dedicated = false, imSnip = false;
    if (QueryFullProcessImageNameW(hProc, 0, pathBuf, &len) && len > 0) {
        const wchar_t* base = pathBuf;
        for (DWORD i = 0; i < len; ++i) {
            if (pathBuf[i] == L'\\' || pathBuf[i] == L'/') base = pathBuf + i + 1;
        }
        static constexpr const wchar_t* kDedicatedSnipTools[] = {
            L"ScreenClippingHost.exe", L"SnippingTool.exe", L"Snipaste.exe",
            L"PixPin.exe", L"ShareX.exe", L"Flameshot.exe", L"Greenshot.exe",
            L"Lightshot.exe", L"PicPick.exe", L"FSCapture.exe"
        };
        for (const wchar_t* name : kDedicatedSnipTools) {
            if (_wcsicmp(base, name) == 0) { dedicated = true; break; }
        }
        if (!dedicated) {
            static constexpr const wchar_t* kImWithSnipTools[] = {
                L"WeChat.exe", L"Weixin.exe", L"WeChatAppEx.exe", L"WXWork.exe",
                L"QQ.exe", L"TIM.exe", L"Feishu.exe", L"Lark.exe", L"DingTalk.exe", L"Telegram.exe"
            };
            for (const wchar_t* name : kImWithSnipTools) {
                if (_wcsicmp(base, name) == 0) { imSnip = true; break; }
            }
        }
    }
    CloseHandle(hProc);
    sCache = { pid, dedicated, imSnip };
    outIsDedicatedSnipProc = dedicated;
    outIsImWithSnip = imSnip;
    return dedicated || imSnip;
}

inline bool isActiveScreenshotOverlayWindow(HWND hwnd) {
    if (!hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd) || isWindowCloaked(hwnd)) return false;
    wchar_t cls[96]{};
    GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls)));
    if (isHoverDictOverlayClass(cls) || isDesktopOrTaskbarClass(cls) || isKnownGameEngineWindowClass(cls)) {
        return false;
    }
    if (isScreenshotOverlayClass(cls)) return true;

    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    const bool borderless = ((style & WS_CAPTION) == 0);
    const bool topmost = ((ex & WS_EX_TOPMOST) != 0);
    const bool coversMon = windowCoversItsMonitor(hwnd);

    bool dedicatedSnip = false, imSnip = false;
    isScreenshotProcessWindow(hwnd, dedicatedSnip, imSnip);
    if (dedicatedSnip && (topmost || coversMon || borderless)) return true;
    if (imSnip && borderless && (topmost || coversMon)) return true;

    // Universal structural detector for fullscreen topmost snipping veils (e.g. WS_EX_TOOLWINDOW / WS_EX_LAYERED)
    if (topmost && borderless && coversMon && ((ex & (WS_EX_TOOLWINDOW | WS_EX_LAYERED)) != 0)) {
        // Ignore pure click-through passive HUDs (like screen color filters) so they don't pause capture forever.
        const bool passiveClickThrough = ((ex & WS_EX_TRANSPARENT) != 0) && ((ex & WS_EX_LAYERED) != 0);
        if (!passiveClickThrough) return true;
    }
    return false;
}

// Returns true when a system or third-party screenshot/snip overlay (including WeChat/Weixin, QQ,
// Snipaste, Win+Shift+S, or non-activating snip canvases) is currently active above the desktop.
inline bool isSystemScreenshotForeground() {
    if (HWND fg = GetForegroundWindow()) {
        if (isActiveScreenshotOverlayWindow(fg)) return true;
    }
    // Check top few visible topmost windows in ZBID_DESKTOP for non-activating screenshot overlays.
    int checked = 0;
    for (HWND h = GetTopWindow(nullptr); h && checked < 8; h = GetWindow(h, GW_HWNDNEXT)) {
        if (!IsWindowVisible(h)) continue;
        if ((GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) break;
        ++checked;
        if (isHoverDictOverlayWindow(h)) continue;
        if (isActiveScreenshotOverlayWindow(h)) return true;
    }
    return false;
}

// Returns true when `hwnd` is an unowned, opaque, single-monitor fullscreen application/game window
// (never a layered/tool/non-activating utility or screenshot overlay).
inline bool isOpaqueFullscreenForegroundApp(HWND hwnd) {
    if (!hwnd || hwnd == GetDesktopWindow() || hwnd == GetShellWindow()) return false;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd) || isWindowCloaked(hwnd)) return false;
    if (GetWindow(hwnd, GW_OWNER) != nullptr) return false;
    wchar_t cls[96]{};
    GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls)));
    if (isHoverDictOverlayClass(cls) || isDesktopOrTaskbarClass(cls) || isScreenshotOverlayClass(cls)) {
        return false;
    }
    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex & (WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE)) != 0) {
        return false;
    }
    bool dedicatedSnip = false, imSnip = false;
    if (isScreenshotProcessWindow(hwnd, dedicatedSnip, imSnip) &&
        (dedicatedSnip || (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CAPTION) == 0)) {
        return false;
    }
    return windowCoversItsMonitor(hwnd);
}

// Returns true only when `fgHwnd` is an unowned opaque single-monitor fullscreen application/game
// that explicitly claimed `WS_EX_TOPMOST` and sits above `selfHwnd`. Never matches screenshot tools
// (WeChat/Weixin, Snipaste, QQ, Win+Shift+S), context menus, tooltips, or layered utility overlays.
inline bool isFullscreenTopmostAppAbove(HWND selfHwnd, HWND fgHwnd) {
    if (!selfHwnd || !fgHwnd || fgHwnd == selfHwnd) return false;
    if (!isOpaqueFullscreenForegroundApp(fgHwnd)) return false;
    if ((GetWindowLongPtrW(fgHwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) return false;
    for (HWND above = GetWindow(selfHwnd, GW_HWNDPREV); above != nullptr; above = GetWindow(above, GW_HWNDPREV)) {
        if (above == fgHwnd) return true;
    }
    return false;
}

// Returns true when `fg` is either a known game-engine window (even windowed) or an opaque fullscreen app.
inline bool isGameOrFullscreenForeground(HWND fg = GetForegroundWindow()) {
    if (!fg || fg == GetDesktopWindow() || fg == GetShellWindow()) return false;
    if (!IsWindowVisible(fg) || IsIconic(fg)) return false;
    wchar_t cls[96]{};
    GetClassNameW(fg, cls, static_cast<int>(std::size(cls)));
    if (isKnownGameEngineWindowClass(cls)) return true;
    return isOpaqueFullscreenForegroundApp(fg);
}

inline bool isCurrentProcessElevated() {
    static const bool sElevated = []() {
        HANDLE tok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok) || !tok) return false;
        TOKEN_ELEVATION elev{};
        DWORD cb = 0;
        const bool ok = GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &cb) && elev.TokenIsElevated != 0;
        CloseHandle(tok);
        return ok;
    }();
    return sElevated;
}

inline bool hasCurrentProcessUiAccess() {
    static const bool sUiAccess = []() {
        HANDLE tok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok) || !tok) return false;
        DWORD uiAccess = 0, cb = 0;
        const bool ok = GetTokenInformation(tok, TokenUIAccess, &uiAccess, sizeof(uiAccess), &cb) && uiAccess != 0;
        CloseHandle(tok);
        return ok;
    }();
    return sUiAccess;
}

inline bool isWindowProcessElevated(HWND hwnd) {
    if (!hwnd) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) return false;
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    HANDLE tok = nullptr;
    bool elevated = false;
    if (OpenProcessToken(hProc, TOKEN_QUERY, &tok) && tok) {
        TOKEN_ELEVATION elev{};
        DWORD cb = 0;
        if (GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &cb)) {
            elevated = (elev.TokenIsElevated != 0);
        }
        CloseHandle(tok);
    } else if (GetLastError() == ERROR_ACCESS_DENIED) {
        elevated = true;
    }
    CloseHandle(hProc);
    return elevated;
}

inline bool hasRunningElevatedGameWindow() {
    if (isCurrentProcessElevated() || hasCurrentProcessUiAccess()) return false;
    int checked = 0;
    for (HWND h = GetTopWindow(nullptr); h && checked < 64; h = GetWindow(h, GW_HWNDNEXT)) {
        if (!IsWindowVisible(h) || IsIconic(h) || isWindowCloaked(h)) continue;
        ++checked;
        wchar_t cls[96]{};
        GetClassNameW(h, cls, static_cast<int>(std::size(cls)));
        if (isHoverDictOverlayClass(cls) || isDesktopOrTaskbarClass(cls) || isScreenshotOverlayClass(cls)) continue;
        if ((isKnownGameEngineWindowClass(cls) || isOpaqueFullscreenForegroundApp(h)) &&
            isWindowProcessElevated(h)) {
            return true;
        }
    }
    return false;
}

inline HWND findWindowBelowHoverDict(HWND startRoot, POINT pt,
                                     bool skipIconic, bool skipCloaked,
                                     bool skipClickThrough, bool useExtendedRect) {
    for (HWND walk = GetWindow(startRoot, GW_HWNDNEXT); walk; walk = GetWindow(walk, GW_HWNDNEXT)) {
        if (!IsWindowVisible(walk)) continue;
        if (skipIconic && IsIconic(walk)) continue;
        if (skipCloaked && isWindowCloaked(walk)) continue;
        if (isHoverDictOverlayWindow(walk)) continue;
        if (skipClickThrough) {
            LONG_PTR ex = GetWindowLongPtrW(walk, GWL_EXSTYLE);
            if ((ex & WS_EX_TRANSPARENT) && (ex & WS_EX_LAYERED)) continue;
        }
        RECT wr{};
        bool hasRect = useExtendedRect ? queryExtendedWindowRect(walk, wr)
                                       : (GetWindowRect(walk, &wr) != FALSE);
        if (hasRect && PtInRect(&wr, pt)) return walk;
    }
    return nullptr;
}

inline HWND findTargetRootWindowAtPoint(POINT pt) {
    HWND hHit = WindowFromPoint(pt);
    HWND hRoot = hHit ? GetAncestor(hHit, GA_ROOT) : nullptr;
    if (!hRoot) hRoot = hHit;
    if (hRoot && isHoverDictOverlayWindow(hRoot)) {
        hRoot = findWindowBelowHoverDict(hRoot, pt, true, true, true, true);
    }
    if (!hRoot) return nullptr;
    wchar_t cls[96]{};
    GetClassNameW(hRoot, cls, static_cast<int>(std::size(cls)));
    return isDesktopOrTaskbarClass(cls) ? nullptr : hRoot;
}

inline uint32_t queryMonitorDpi(HMONITOR hMon) {
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static GetDpiForMonitorFn fn = []() -> GetDpiForMonitorFn {
        HMODULE mod = LoadLibraryW(L"shcore.dll");
        return mod ? reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(mod, "GetDpiForMonitor")) : nullptr;
    }();
    if (fn && hMon) {
        UINT dx = 96, dy = 96;
        if (SUCCEEDED(fn(hMon, 0 /*MDT_EFFECTIVE_DPI*/, &dx, &dy)) && dx >= 72) return dx;
    }
    HDC dc = GetDC(nullptr);
    int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(nullptr, dc);
    return dpi > 0 ? static_cast<uint32_t>(dpi) : 96u;
}

// Pure wheel-scroll distance formula (exposed for deterministic unit testing).
float computeWheelScrollStepDip(int wheelDelta,
                                float lineHeightDip,
                                float pageHeightDip,
                                UINT systemScrollLines);

// Queries Windows SPI_GETWHEELSCROLLLINES (including WHEEL_PAGESCROLL and 0) and scales fractional wheelDelta.
float querySystemWheelScrollDip(int wheelDelta, float lineHeightDip, float pageHeightDip);

// Queries Windows SPI_GETWHEELSCROLLCHARS for horizontal wheel scrolling.
float querySystemHWheelScrollDip(int wheelDelta, float charWidthDip = 16.0f);

// Queries the physical refresh rate (Hz) of the monitor containing `ptScreen` (clamped to [30, 500]).
uint32_t queryMonitorRefreshHzAtPoint(POINT ptScreen);

// Zero-idle-cost compositor VBlank frame pacer for smooth tear-free layered-window animations & scrolling.
// Syncs directly to the Windows Compositor Clock (DCompositionWaitForCompositorClock + DRR boost on Win11,
// falling back cleanly to DwmFlush on Win10) with zero artificial framerate cap and coalesced UI posting.
class VsyncFramePacer {
public:
    class ScopedTickAck {
    public:
        explicit ScopedTickAck(VsyncFramePacer& pacer) : pacer_(pacer) {}
        ~ScopedTickAck() { pacer_.acknowledgeTick(); }
        ScopedTickAck(const ScopedTickAck&) = delete;
        ScopedTickAck& operator=(const ScopedTickAck&) = delete;
    private:
        VsyncFramePacer& pacer_;
    };

    VsyncFramePacer() = default;
    ~VsyncFramePacer() { shutdown(); }
    VsyncFramePacer(const VsyncFramePacer&) = delete;
    VsyncFramePacer& operator=(const VsyncFramePacer&) = delete;

    bool start(HWND targetHwnd, UINT tickMessage);
    void shutdown();

    void setActive(bool active);
    bool isActive() const;
    void requestSingleFrame();
    void acknowledgeTick();
    void updateTargetMonitor(HWND hwnd);
    void updateTargetMonitorAt(POINT ptScreen);
    int refreshHz() const { return cachedHz_; }

private:
    void applyTargetMonitor(HMONITOR hMon);

    struct State;
    State* state_ = nullptr;
    int cachedHz_ = 60;
};

} // namespace win32
} // namespace platform
} // namespace hoverdict
