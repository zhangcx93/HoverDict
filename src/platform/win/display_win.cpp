#include "platform/display.h"

#include <windows.h>
#include <dwmapi.h>
#include <cwchar>
#include <iterator>

namespace hoverdict {
namespace platform {

namespace {

bool isHoverDictWindow(HWND hwnd) {
    if (!hwnd) return false;
    wchar_t cls[96]{};
    if (GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) <= 0) return false;
    return wcscmp(cls, L"HoverDict_PopupCardWnd") == 0 ||
           wcscmp(cls, L"HoverDict_WordHighlightWnd") == 0 ||
           wcscmp(cls, L"HoverDict_ControllerWnd") == 0;
}

bool isWindowCloakedWin32(HWND hwnd) {
    DWORD cloaked = 0;
    return hwnd && SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
}

bool queryRawWindowRect(HWND hwnd, RECT& outRc) {
    if (!hwnd) return false;
    return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &outRc, sizeof(outRc))) ||
           GetWindowRect(hwnd, &outRc) != FALSE;
}

bool isDesktopOrTaskbarClass(const wchar_t* cls) {
    return wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
           wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
           wcscmp(cls, L"NotifyIconOverflowWindow") == 0 ||
           wcscmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0;
}

HWND findTargetRootWindowAtPoint(POINT pt) {
    HWND hHit = WindowFromPoint(pt);
    HWND hRoot = hHit ? GetAncestor(hHit, GA_ROOT) : nullptr;
    if (!hRoot) hRoot = hHit;

    if (hRoot && isHoverDictWindow(hRoot)) {
        HWND walk = GetWindow(hRoot, GW_HWNDNEXT), found = nullptr;
        while (walk) {
            if (IsWindowVisible(walk) && !IsIconic(walk) && !isWindowCloakedWin32(walk) && !isHoverDictWindow(walk)) {
                LONG_PTR ex = GetWindowLongPtrW(walk, GWL_EXSTYLE);
                RECT wr{};
                if (!((ex & WS_EX_TRANSPARENT) && (ex & WS_EX_LAYERED)) &&
                    queryRawWindowRect(walk, wr) && PtInRect(&wr, pt)) {
                    found = walk;
                    break;
                }
            }
            walk = GetWindow(walk, GW_HWNDNEXT);
        }
        hRoot = found;
    }
    if (!hRoot) return nullptr;
    wchar_t cls[96]{};
    GetClassNameW(hRoot, cls, static_cast<int>(std::size(cls)));
    return isDesktopOrTaskbarClass(cls) ? nullptr : hRoot;
}

uint32_t queryMonitorDpiWin(HMONITOR hMon) {
    if (!hMon) return 96;
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static GetDpiForMonitorFn fn = []() -> GetDpiForMonitorFn {
        if (HMODULE hMod = LoadLibraryW(L"shcore.dll")) {
            return reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(hMod, "GetDpiForMonitor"));
        }
        return nullptr;
    }();
    UINT dx = 96, dy = 96;
    if (fn && SUCCEEDED(fn(hMon, 0 /*MDT_EFFECTIVE_DPI*/, &dx, &dy)) && dx >= 72) {
        return dx;
    }
    return 96;
}

} // namespace

uint32_t getDpiAtPoint(PointI pt) {
    HMONITOR hMon = MonitorFromPoint({ pt.x, pt.y }, MONITOR_DEFAULTTONEAREST);
    return queryMonitorDpiWin(hMon);
}

void refreshDisplayCache() {}

CursorDisplayInfo getDisplayInfoAtPoint(PointI pt) {
    CursorDisplayInfo info{};
    info.cursor = pt;
    HMONITOR hMon = MonitorFromPoint({ pt.x, pt.y }, MONITOR_DEFAULTTONEAREST);
    info.dpi = queryMonitorDpiWin(hMon);
    info.backingScale = 1.0f;

    MONITORINFO mi{ sizeof(mi) };
    if (hMon && GetMonitorInfoW(hMon, &mi)) {
        info.monitorRect = { mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom };
        info.workRect = { mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom };
    }
    return info;
}

CursorDisplayInfo getCursorDisplayInfo() {
    POINT pt{};
    GetCursorPos(&pt);
    return getDisplayInfoAtPoint({ pt.x, pt.y });
}

WordHighlightAnchor captureWordHighlightAnchor(const CapturedImage& capInfo, const RectI& wordRect) {
    WordHighlightAnchor a;
    a.isFullscreenApp = capInfo.isFullscreenApp;
    a.initialForegroundHandle = capInfo.foregroundHwnd;
    if (a.initialForegroundHandle == 0) {
        a.initialForegroundHandle = reinterpret_cast<uintptr_t>(GetForegroundWindow());
    }
    a.preferDxgiWatch = (capInfo.capturedHdr || (capInfo.isFullscreenApp && capInfo.capturedViaDxgi));
    a.enableContentWatch = true;

    HWND root = reinterpret_cast<HWND>(capInfo.targetRootHwnd);
    if (!wordRect.empty()) {
        if (HWND atWord = findTargetRootWindowAtPoint({ (wordRect.left + wordRect.right) / 2,
                                                        (wordRect.top + wordRect.bottom) / 2 })) {
            root = atWord;
        }
    }
    if (root && IsWindow(root)) {
        a.targetRootHandle = reinterpret_cast<uintptr_t>(root);
        RECT rc{};
        if (queryRawWindowRect(root, rc)) {
            a.initialWindowRect = { rc.left, rc.top, rc.right, rc.bottom };
            a.hasInitialWindowRect = true;
        }
    }
    return a;
}

} // namespace platform
} // namespace hoverdict
