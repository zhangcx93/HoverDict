#include "capture/win/screen_context_win.h"
#include "common/utf8.h"

#include <dwmapi.h>
#include <shellscalingapi.h>
#include <algorithm>
#include <cstring>

namespace hoverdict {

namespace {

bool isHoverDictInternalClass(const wchar_t* cls) {
    return wcscmp(cls, L"HoverDict_PopupCardWnd") == 0 ||
           wcscmp(cls, L"HoverDict_WordHighlightWnd") == 0 ||
           wcscmp(cls, L"HoverDict_ControllerWnd") == 0;
}

bool isWindowCloaked(HWND hwnd) {
    DWORD cloaked = 0;
    return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
}

std::string queryProcessBasenameUtf8(HWND hwnd) {
    if (!hwnd) return {};
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) return {};
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return {};
    wchar_t pathBuf[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(pathBuf));
    std::string out;
    if (QueryFullProcessImageNameW(hProc, 0, pathBuf, &len) && len > 0) {
        std::wstring full(pathBuf, len);
        size_t slash = full.find_last_of(L"\\/");
        out = wideToUtf8((slash != std::wstring::npos) ? full.substr(slash + 1) : full);
    }
    CloseHandle(hProc);
    return out;
}

std::string sanitizeContextTitleUtf8(std::string s, size_t maxBytes = 120) {
    for (char& c : s) if (c == '\r' || c == '\n' || c == '\t') c = ' ';
    return trimAscii(truncateUtf8Bytes(trimAscii(s), maxBytes));
}

RectI queryWindowScreenRect(HWND hwnd, const RectI& monitorRect) {
    RECT wr{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &wr, sizeof(wr)))) {
        if (!GetWindowRect(hwnd, &wr)) return {};
    }
    RectI r{
        std::max(monitorRect.left, static_cast<int>(wr.left)),
        std::max(monitorRect.top, static_cast<int>(wr.top)),
        std::min(monitorRect.right, static_cast<int>(wr.right)),
        std::min(monitorRect.bottom, static_cast<int>(wr.bottom))
    };
    return r.empty() ? RectI{} : r;
}

} // namespace

uint32_t queryMonitorDpi(HMONITOR hMon) {
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, MONITOR_DPI_TYPE, UINT*, UINT*);
    static GetDpiForMonitorFn fn = []() -> GetDpiForMonitorFn {
        HMODULE mod = LoadLibraryW(L"Shcore.dll");
        return mod ? reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(mod, "GetDpiForMonitor")) : nullptr;
    }();
    if (fn && hMon) {
        UINT dx = 96, dy = 96;
        if (SUCCEEDED(fn(hMon, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx >= 96) return dx;
    }
    HDC dc = GetDC(nullptr);
    int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(nullptr, dc);
    return dpi > 0 ? static_cast<uint32_t>(dpi) : 96u;
}

uint32_t queryMonitorDpiAtPoint(int x, int y) {
    return queryMonitorDpi(MonitorFromPoint(POINT{ x, y }, MONITOR_DEFAULTTONEAREST));
}

bool detectFullscreenOnMonitor(HMONITOR targetMon, const RECT& monRect) {
    HWND fg = GetForegroundWindow();
    if (!fg || fg == GetDesktopWindow() || fg == GetShellWindow()) return false;
    wchar_t cls[64]{};
    GetClassNameW(fg, cls, static_cast<int>(std::size(cls)));
    if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0) return false;
    if (MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST) != targetMon) return false;
    RECT wr{};
    return GetWindowRect(fg, &wr) &&
           wr.left <= monRect.left && wr.top <= monRect.top &&
           wr.right >= monRect.right && wr.bottom >= monRect.bottom;
}

void captureScreenContextAtCursor(int cursorX, int cursorY, const RectI& monitorRect,
                                  bool isFullscreenApp, ScreenContext& outCtx,
                                  uintptr_t* outRootHwnd) {
    outCtx = ScreenContext{};
    if (outRootHwnd) *outRootHwnd = 0;
    POINT pt{ cursorX, cursorY };
    HWND hHit = WindowFromPoint(pt);
    HWND hRoot = hHit ? GetAncestor(hHit, GA_ROOT) : nullptr;
    if (!hRoot) hRoot = hHit;

    auto readClass = [](HWND h) -> std::wstring {
        wchar_t cls[96]{};
        if (h) GetClassNameW(h, cls, static_cast<int>(std::size(cls)));
        return cls;
    };

    std::wstring rootCls = readClass(hRoot);
    if (hRoot && isHoverDictInternalClass(rootCls.c_str())) {
        HWND found = nullptr;
        for (HWND walk = GetWindow(hRoot, GW_HWNDNEXT); walk; walk = GetWindow(walk, GW_HWNDNEXT)) {
            if (!IsWindowVisible(walk) || isWindowCloaked(walk)) continue;
            if (isHoverDictInternalClass(readClass(walk).c_str())) continue;
            RECT wr{};
            if (GetWindowRect(walk, &wr) && PtInRect(&wr, pt)) { found = walk; break; }
        }
        hRoot = hHit = found;
        rootCls = readClass(hRoot);
    }

    if (!hRoot) {
        outCtx.surfaceKind = isFullscreenApp ? "fullscreen" : "desktop";
        return;
    }

    std::wstring hitCls = readClass(hHit);
    if (rootCls == L"Progman" || rootCls == L"WorkerW" || hitCls == L"SHELLDLL_DefView" ||
        (hitCls == L"SysListView32" && (rootCls == L"Progman" || rootCls == L"WorkerW"))) {
        outCtx = { "desktop", "Windows Desktop", "explorer.exe", {} };
        return;
    }
    if (rootCls == L"Shell_TrayWnd" || rootCls == L"Shell_SecondaryTrayWnd" ||
        rootCls == L"NotifyIconOverflowWindow" || rootCls == L"TopLevelWindowForOverflowXamlIsland") {
        outCtx = { "taskbar", "Windows Taskbar", "explorer.exe", {} };
        return;
    }

    outCtx.surfaceKind = isFullscreenApp ? "fullscreen" : "window";
    if (outRootHwnd) *outRootHwnd = reinterpret_cast<uintptr_t>(hRoot);

    wchar_t titleBuf[256]{};
    int tlen = GetWindowTextW(hRoot, titleBuf, static_cast<int>(std::size(titleBuf)));
    if (tlen > 0) outCtx.windowTitle = sanitizeContextTitleUtf8(wideToUtf8(std::wstring(titleBuf, tlen)));

    outCtx.processName = queryProcessBasenameUtf8(hRoot);
    if (toLowerAscii(outCtx.processName) == "applicationframehost.exe") {
        auto tryChild = [&](HWND h) {
            std::string p = h ? queryProcessBasenameUtf8(h) : "";
            if (!p.empty() && toLowerAscii(p) != "applicationframehost.exe") {
                outCtx.processName = std::move(p);
                return true;
            }
            return false;
        };
        if (!(hHit && hHit != hRoot && tryChild(hHit))) {
            tryChild(FindWindowExW(hRoot, nullptr, L"Windows.UI.Core.CoreWindow", nullptr));
        }
    }
    if (!isFullscreenApp) outCtx.targetWindowRect = queryWindowScreenRect(hRoot, monitorRect);
}

} // namespace hoverdict
