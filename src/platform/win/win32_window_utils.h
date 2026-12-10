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
                   wcscmp(cls, L"HoverDict_ControllerWnd") == 0);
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

} // namespace win32
} // namespace platform
} // namespace hoverdict
