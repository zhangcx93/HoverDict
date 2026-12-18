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

// Returns true when a system or third-party screenshot/snip overlay currently owns the foreground
// so HoverDict never fights it for topmost Z-order or captures its dimmed freeze-frame veil.
inline bool isSystemScreenshotForeground() {
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) return false;

    struct CachedFgProbe {
        HWND hwnd = nullptr;
        DWORD pid = 0;
        bool matched = false;
    };
    thread_local CachedFgProbe sCache{};
    if (sCache.hwnd == fg && sCache.pid == pid) return sCache.matched;

    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) {
        sCache = { fg, pid, false };
        return false;
    }
    wchar_t pathBuf[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(pathBuf));
    bool matched = false;
    if (QueryFullProcessImageNameW(hProc, 0, pathBuf, &len) && len > 0) {
        const wchar_t* base = pathBuf;
        for (DWORD i = 0; i < len; ++i) {
            if (pathBuf[i] == L'\\' || pathBuf[i] == L'/') base = pathBuf + i + 1;
        }
        static constexpr const wchar_t* kSnipTools[] = {
            L"ScreenClippingHost.exe", L"SnippingTool.exe", L"Snipaste.exe",
            L"PixPin.exe", L"ShareX.exe", L"Flameshot.exe", L"Greenshot.exe"
        };
        for (const wchar_t* name : kSnipTools) {
            if (_wcsicmp(base, name) == 0) { matched = true; break; }
        }
    }
    CloseHandle(hProc);
    sCache = { fg, pid, matched };
    return matched;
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
