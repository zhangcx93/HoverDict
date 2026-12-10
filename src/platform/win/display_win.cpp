#include "platform/display.h"
#include "platform/win/win32_window_utils.h"

namespace hoverdict {
namespace platform {

uint32_t getDpiAtPoint(PointI pt) {
    HMONITOR hMon = MonitorFromPoint({ pt.x, pt.y }, MONITOR_DEFAULTTONEAREST);
    return win32::queryMonitorDpi(hMon);
}

void refreshDisplayCache() {}

CursorDisplayInfo getDisplayInfoAtPoint(PointI pt) {
    CursorDisplayInfo info{};
    info.cursor = pt;
    HMONITOR hMon = MonitorFromPoint({ pt.x, pt.y }, MONITOR_DEFAULTTONEAREST);
    info.dpi = win32::queryMonitorDpi(hMon);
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
        if (HWND atWord = win32::findTargetRootWindowAtPoint({ (wordRect.left + wordRect.right) / 2,
                                                               (wordRect.top + wordRect.bottom) / 2 })) {
            root = atWord;
        }
    }
    if (root && IsWindow(root)) {
        a.targetRootHandle = reinterpret_cast<uintptr_t>(root);
        RECT rc{};
        if (win32::queryExtendedWindowRect(root, rc)) {
            a.initialWindowRect = { rc.left, rc.top, rc.right, rc.bottom };
            a.hasInitialWindowRect = true;
        }
    }
    return a;
}

} // namespace platform
} // namespace hoverdict
