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
    IDM_TRAY_TEST_POPUP,
    IDM_TRAY_IMPORT_DICT,
    IDM_TRAY_SETUP_GUIDE,
    IDM_TRAY_SETTINGS,
    IDM_TRAY_OPEN_CONFIG,
    IDM_TRAY_QUIT
};

// Creates the crisp programmatic indigo "H" icon shared by tray, taskbar, and windows.
HICON createAppIcon();

class TrayIcon {
public:
    TrayIcon() = default;
    ~TrayIcon();

    bool create(HWND ownerHwnd);
    void readdAfterExplorerRestart();
    void destroy();
    void updateTooltip(const AppConfig& cfg);
    void showContextMenu(const AppConfig& cfg);
    static HICON createProgrammaticIcon();

private:
    HWND owner_ = nullptr;
    HICON icon_ = nullptr;
    bool added_ = false;
};

} // namespace hoverdict
