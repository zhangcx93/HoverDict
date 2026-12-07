#pragma once

#include "common/types.h"
#include "ui/design_system.h"

#include <windows.h>
#include <d2d1.h>

#include <functional>

namespace hoverdict {
namespace ui {

// Standard Windows 10/11 Win32 custom title bar controller ("extend client area into title bar").
// Keeps WS_OVERLAPPEDWINDOW intact so native DWM drop shadows, Windows 11 rounded corners,
// Aero Snap, Snap Layouts (via HTMAXBUTTON), Alt+Space system menu, and resize borders work natively.
class CustomWindowChrome {
public:
    static constexpr float kCaptionBtnW = 46.0f;

    explicit CustomWindowChrome(float titleBarHeightDip = 40.0f)
        : titleBarH_(titleBarHeightDip) {}

    float titleBarHeight() const { return titleBarH_; }
    float captionButtonsTotalWidth() const { return kCaptionBtnW * 3.0f; }
    bool isActive() const { return active_; }

    RectF minBtnRect() const { return minRect_; }
    RectF maxBtnRect() const { return maxRect_; }
    RectF closeBtnRect() const { return closeRect_; }

    // Computes outer window size for a desired client size when the top caption is reclaimed.
    static SIZE outerSizeForClient(int clientWPx, int clientHPx, UINT dpi);

    // Call once after CreateWindowExW (or in WM_CREATE) to apply WM_NCCALCSIZE and DWM attributes.
    void attach(HWND hwnd);

    // Recomputes caption button rects in DIP coordinates whenever client size changes.
    void updateLayout(float clientWDip);

    // Clears non-client button hover/press state when pointer moves into client area or leaves.
    // Returns true if visual state changed and caller should repaint.
    bool clearCaptionHover(bool alsoClearPress = false);

    // Handles standard custom-frame messages (WM_NCCALCSIZE, WM_NCHITTEST, WM_ACTIVATE,
    // WM_NCMOUSEMOVE, WM_NCMOUSELEAVE, WM_NCLBUTTONDOWN, WM_NCLBUTTONUP, WM_NCLBUTTONDBLCLK,
    // WM_NCRBUTTONUP). Returns true if message was handled and `outResult` must be returned.
    // `isClientInteractive(xDip, yDip)` returns true for clickable app controls inside the title bar.
    bool handleMessage(HWND hwnd,
                       UINT msg,
                       WPARAM wParam,
                       LPARAM lParam,
                       float dpiScale,
                       const std::function<bool(float xDip, float yDip)>& isClientInteractive,
                       LRESULT& outResult);

    // Paints standard Windows 11 Fluent Minimize / Maximize-or-Restore / Close caption buttons.
    void renderCaptionButtons(HWND hwnd,
                              ID2D1RenderTarget* rt,
                              const UiPalette& pal,
                              bool dark,
                              float dpiScale) const;

private:
    void showSystemMenu(HWND hwnd, POINT screenPt) const;

    float titleBarH_ = 40.0f;
    float clientW_ = 0.0f;
    bool active_ = true;
    int hoveredBtn_ = 0;   // 0, HTMINBUTTON, HTMAXBUTTON, HTCLOSE
    int pressedBtn_ = 0;   // 0, HTMINBUTTON, HTMAXBUTTON, HTCLOSE
    bool trackingNcLeave_ = false;

    RectF minRect_{};
    RectF maxRect_{};
    RectF closeRect_{};
};

// Draws a crisp DPI-independent vector gear (Settings) icon centered in `btnRect`.
void drawGearGlyph(ID2D1Factory* factory,
                   ID2D1RenderTarget* rt,
                   const RectF& btnRect,
                   bool hovered,
                   bool windowActive,
                   const UiPalette& pal);

} // namespace ui
} // namespace hoverdict
