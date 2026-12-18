#pragma once

#include "common/types.h"
#include "ui/win/design_system.h"

#include <windows.h>
#include <d2d1.h>
#include <functional>

namespace hoverdict {
namespace ui {

// Windows 10/11 Win32 custom title bar controller ("extend client area into title bar").
class CustomWindowChrome {
public:
    static constexpr float kCaptionBtnW = 46.0f;

    explicit CustomWindowChrome(float titleBarHeightDip = 40.0f) : titleBarH_(titleBarHeightDip) {}

    float captionButtonsTotalWidth() const { return kCaptionBtnW * 3.0f; }
    bool isActive() const { return active_; }

    static SIZE outerSizeForClient(int clientWPx, int clientHPx, UINT dpi);

    void attach(HWND hwnd);
    void updateLayout(float clientWDip);
    bool clearCaptionHover(bool alsoClearPress = false);

    bool handleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, float dpiScale,
                       const std::function<bool(float xDip, float yDip)>& isClientInteractive,
                       LRESULT& outResult);

    void renderCaptionButtons(HWND hwnd, ID2D1RenderTarget* rt, const UiPalette& pal, float dpiScale) const;

private:
    void showSystemMenu(HWND hwnd, POINT screenPt) const;

    float titleBarH_ = 40.0f;
    bool active_ = true;
    int hoveredBtn_ = 0;
    int pressedBtn_ = 0;
    bool trackingNcLeave_ = false;
    RectF minRect_{}, maxRect_{}, closeRect_{};
};

void drawGearGlyph(ID2D1Factory* factory, ID2D1RenderTarget* rt, const RectF& btnRect,
                   bool hovered, bool windowActive, const UiPalette& pal);

// Reusable titlebar CC glyph + active live dot painter shared between MainWindow and CaptionWindow.
void drawLiveCaptionTitleGlyph(ID2D1RenderTarget* rt,
                               ID2D1Factory* factory,
                               const RectF& btnRect,
                               bool liveActive,
                               bool hovered,
                               const UiPalette& pal);

} // namespace ui
} // namespace hoverdict
