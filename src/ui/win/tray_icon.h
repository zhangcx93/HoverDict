#pragma once

#include "common/types.h"
#include <windows.h>
#include <shellapi.h>

namespace hoverdict {

constexpr UINT WM_APP_TRAY = WM_APP + 10;

enum TrayCmd : UINT {
    IDM_TRAY_OPEN_MAIN = 3000,
    IDM_TRAY_TOGGLE_ENABLED = 3001,
    IDM_TRAY_TOGGLE_AUTOREAD,
    IDM_TRAY_TOGGLE_ADMIN,
    IDM_TRAY_TRANSLATE_REGION,
    IDM_TRAY_LIVE_CAPTION,
    IDM_TRAY_IMPORT_DICT,
    IDM_TRAY_SETUP_GUIDE,
    IDM_TRAY_SETTINGS,
    IDM_TRAY_CHECK_UPDATES,
    IDM_TRAY_QUIT
};

// Queries Windows taskbar light/dark preference (SystemUsesLightTheme).
bool isSystemTaskbarLight();

// Loads the multi-resolution application icon at the exact OS metric size
// (LIM_SMALL picks the smooth <=40px optical frame; LIM_LARGE picks the crisp >=48px frame).
HICON loadAppIconMetric(HINSTANCE hInst, bool large);

// Loads the monochrome system tray icon matched to Light or Dark Windows taskbar.
HICON loadTrayIconForTheme(HINSTANCE hInst, bool lightTaskbar);

// Populates WNDCLASSEXW::hIcon and hIconSm with LR_SHARED app icon handles (zero USER handle leaks),
// ensuring Task Manager, Alt-Tab, and Explorer always resolve a non-null class icon.
void applyAppIconToWndClass(WNDCLASSEXW& wc, HINSTANCE hInst = nullptr);

// RAII owner for a window's ICON_BIG + ICON_SMALL handles (zero USER handle leaks).
struct AppIconHandles {
    HICON bigIcon = nullptr;
    HICON smallIcon = nullptr;

    AppIconHandles() = default;
    ~AppIconHandles() { reset(); }
    AppIconHandles(const AppIconHandles&) = delete;
    AppIconHandles& operator=(const AppIconHandles&) = delete;

    void load(HINSTANCE hInst = nullptr);
    void applyTo(HWND hwnd) const;
    void reset();
};

class TrayIcon {
public:
    TrayIcon() = default;
    ~TrayIcon();

    bool create(HWND ownerHwnd);
    void readdAfterExplorerRestart();
    void updateThemeIcon();
    void destroy();
    void updateTooltip(const AppConfig& cfg, bool captionActive = false);
    void showContextMenu(const AppConfig& cfg, bool captionActive = false);

private:
    HWND owner_ = nullptr;
    HICON icon_ = nullptr;
    bool added_ = false;
    bool lightTaskbar_ = false;
};

} // namespace hoverdict
