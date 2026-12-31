#pragma once

#include "platform/win/win32_window_utils.h"
#include "ui/win/d2d_widgets.h"
#include "ui/win/settings/settings_widgets.h"
#include "ui/win/tray_icon.h"

#include <windows.h>
#include <chrono>
#include <functional>
#include <string>
#include <vector>

namespace hoverdict {

constexpr UINT WM_APP_MODAL_DIALOG_ASYNC = WM_APP + 61;
constexpr float kModalDlgFooterH = ui::kFooterH;

// Shared base for real native Win32 owned modal popup dialogs rendered cleanly with Direct2D.
class NativeModalDialogBase {
public:
    using ClosedCallback = std::function<void()>;

    virtual ~NativeModalDialogBase();

    bool isOpen() const { return hwnd_ != nullptr; }
    HWND hwnd() const { return hwnd_; }
    float dpiScale() const { return dpiScale_; }
    void close();

protected:
    struct ClickTarget {
        int kind = 0;
        int index = -1;
        RectF rect{};
    };

    bool createModalWindow(HINSTANCE hInst,
                           HWND owner,
                           const wchar_t* className,
                           const wchar_t* title,
                           float widthDip,
                           float heightDip,
                           bool dark,
                           UiLang uiLang = UiLang::En,
                           ClosedCallback onClosed = nullptr);

    void updateThemeVisuals();
    bool beginLayout();
    void addTarget(int kind, const RectF& r, int idx = -1) { targets_.push_back({ kind, idx, r }); }
    void addClippedTarget(int kind, const RectF& r, const RectF& clip, int idx = -1);
    bool applyScrollWheel(float& scrollY, float maxScrollY, int delta, float step = 48.0f);
    void relayoutAndRepaint();
    void startAnimPacer();
    void stopAnimPacer();
    void tickAnimation();
    void requestHoverRepaint();

    HWND makeEdit(int id, DWORD extraStyle, const wchar_t* cue = nullptr) {
        return editHost_.createEdit(id, extraStyle, cue);
    }
    void ensureEditFont() { editHost_.ensureFont(dpiScale_, uiLang_); }
    void placeEdit(HWND h, const RectF& frame, bool visible, bool enabled = true, float rightReserve = 10.0f) {
        editHost_.place(h, frame, dpiScale_, visible, enabled, rightReserve);
    }

    bool isTargetHovered(int kind, int idx = -1) const;
    std::vector<ui::SegmentItem> collectSegments(int actionKind, int count) const;
    float measureBtnW(const std::wstring& s, float minW = 78.0f, float padX = 16.0f) const {
        return surface_.measureButtonW(s, minW, padX);
    }

    virtual void onCreateControls() {}
    virtual void onDestroyControls() {}
    virtual void onComputeLayout() = 0;
    virtual void onPositionEdits() {}
    virtual void onRender(const ui::UiPainter& p) = 0;
    virtual void onClickTarget(const ClickTarget& ct) = 0;
    virtual bool onClickEditFrame(float x, float y) { return false; }
    virtual void onAsyncWake() {}
    virtual void onEditEnter(HWND editHwnd) {}
    virtual void onEditChanged(HWND editHwnd) {}
    virtual void onMouseWheel(int delta) {}
    virtual bool onOverlayMouseMove(float x, float y) { return false; }
    virtual bool onOverlayClick(float x, float y) { return false; }
    virtual void onEditInteraction() {}
    virtual bool onEscapeKey() { return false; }
    virtual void onDialogClosed();

    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    void paintToDC(HDC dc);

    HWND hwnd_ = nullptr;
    HWND owner_ = nullptr;
    HINSTANCE hInst_ = nullptr;
    AppIconHandles appIcons_;
    bool dark_ = true;
    UiLang uiLang_ = UiLang::En;
    ClosedCallback onClosed_;
    bool ownerDisabled_ = false;
    float dpiScale_ = 1.0f;
    bool inDpiChange_ = false;
    float clientW_ = 520.0f;
    float clientH_ = 400.0f;

    settings_ui::NativeEditHost editHost_;
    std::vector<ClickTarget> targets_;
    int hoveredTargetIdx_ = -1;
    bool trackingMouseLeave_ = false;
    POINT lastMouseClientPx_{ -99999, -99999 };
    platform::win32::VsyncFramePacer vsyncPacer_;
    bool vsyncReady_ = false;
    bool animRunning_ = false;
    bool hoverPaintPending_ = false;
    float* scrollTargetPtr_ = nullptr;
    float scrollMaxY_ = 0.0f;
    float targetScrollY_ = 0.0f;
    std::chrono::steady_clock::time_point lastAnimTick_{};
    ui::D2DSurface surface_;
};

} // namespace hoverdict
