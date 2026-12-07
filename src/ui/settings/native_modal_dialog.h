#pragma once

#include "ui/d2d_widgets.h"
#include "ui/tray_icon.h"

#include <windows.h>
#include <string>
#include <vector>

namespace hoverdict {

constexpr UINT WM_APP_MODAL_DIALOG_ASYNC = WM_APP + 61;
constexpr float kModalDlgFooterH = ui::kFooterH;

// Shared base for real native Win32 owned modal popup dialogs rendered cleanly with Direct2D.
class NativeModalDialogBase {
public:
    virtual ~NativeModalDialogBase();

    bool isOpen() const { return hwnd_ != nullptr; }
    HWND hwnd() const { return hwnd_; }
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
                           UiLang uiLang = UiLang::En);

    void updateThemeVisuals();
    HWND makeEdit(int id, DWORD extraStyle, const wchar_t* cue);
    void ensureEditFont();
    void placeEdit(HWND h, const RectF& frame, bool visible, bool enabled = true, float rightReserve = 10.0f);
    void cleanupEditSubclasses(const std::vector<HWND>& edits);

    bool isTargetHovered(int kind, int idx = -1) const;
    std::vector<ui::SegmentItem> collectSegments(int actionKind, int count) const;
    float measureTextW(const std::wstring& s, ui::TextStyle style, float maxW = 360.0f) const;
    float measureBtnW(const std::wstring& s, float minW = 78.0f, float padX = 16.0f) const;

    virtual void onCreateControls() = 0;
    virtual void onDestroyControls() = 0;
    virtual void onComputeLayout() = 0;
    virtual void onPositionEdits() = 0;
    virtual void onRender(const ui::UiPainter& p) = 0;
    virtual void onClickTarget(const ClickTarget& ct) = 0;
    virtual bool onClickEditFrame(float x, float y) { return false; }
    virtual void onAsyncWake() {}
    virtual void onEditEnter(HWND editHwnd) {}
    virtual void onEditChanged(HWND editHwnd) {}
    virtual void onMouseWheel(int delta) {}
    virtual bool onOverlayMouseMove(float x, float y) { return false; }
    virtual bool onOverlayClick(float x, float y) { return false; }
    virtual bool onEscapeKey() { return false; }
    virtual void onDialogClosed() {}

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK editSubProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                        UINT_PTR uid, DWORD_PTR refData);
    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    void paintToDC(HDC dc);

    HWND hwnd_ = nullptr;
    HWND owner_ = nullptr;
    HINSTANCE hInst_ = nullptr;
    AppIconHandles appIcons_;
    bool dark_ = true;
    UiLang dialogUiLang_ = UiLang::En;
    bool ownerDisabled_ = false;
    float dpiScale_ = 1.0f;
    float clientW_ = 520.0f;
    float clientH_ = 400.0f;

    HFONT editFont_ = nullptr;
    float editFontDpi_ = 0.0f;
    UiLang editFontLang_ = UiLang::En;
    int editHeightPx_ = 20;
    HBRUSH editBgBrush_ = nullptr;
    HBRUSH editDisabledBgBrush_ = nullptr;

    std::vector<ClickTarget> targets_;
    int hoveredTargetIdx_ = -1;
    ui::D2DSurface surface_;
};

} // namespace hoverdict
