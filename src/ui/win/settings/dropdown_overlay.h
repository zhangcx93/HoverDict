#pragma once

#include "common/i18n.h"
#include "platform/win/window_driver_win.h"
#include "ui/win/d2d_surface.h"
#include "ui/win/d2d_widgets.h"

#include <windows.h>

#include <functional>
#include <string>
#include <vector>

namespace hoverdict {
namespace settings_ui {

struct DropdownItem {
    std::string id;
    std::wstring title;
    std::wstring subtitle;
    bool selected = false;
    bool playable = false;
};

struct DropdownDemoChip {
    std::string langCode;
    std::wstring label;
    bool active = false;
    bool isTarget = false;
};

struct DropdownHit {
    enum class Kind { None = 0, SelectItem, PlayItem, DemoChip };
    Kind kind = Kind::None;
    int index = -1;
    std::string id;
};

// Self-contained scrollable Direct2D dropdown overlay hosted in its own top-Z-order
// WS_CHILD | WS_CLIPSIBLINGS Win32 child window. Because it is a real sibling window at
// HWND_TOP, it cleanly overlaps sibling EDIT controls without ever hiding or disturbing them.
class DropdownOverlay {
public:
    struct Callbacks {
        std::function<void(int tag, const DropdownHit& hit)> onHit;
    };

    ~DropdownOverlay() { destroy(); }

    void attach(HWND parent, HINSTANCE hInst, Callbacks cb = {});
    void destroy();
    void setAppearance(bool dark, UiLang uiLang, float dpiScale);

    void open(int tag,
              std::vector<DropdownItem> items,
              const RectF& anchorWinRect,
              float minLeft,
              float maxRight,
              float minTop,
              float maxBottom,
              float itemH,
              bool twoLine,
              float maxH = 280.0f,
              float minW = 220.0f);
    void setDemoHeader(std::wstring prefixLabel, std::vector<DropdownDemoChip> chips);
    void setPlaybackState(bool playing, std::string playingId,
                          bool loading, std::string loadingId);
    void setErrorNotice(std::wstring err);
    void updateItemsPreservingScroll(std::vector<DropdownItem> items);
    bool close();

    bool isOpen() const { return open_; }
    HWND hwnd() const { return hwnd_; }
    int tag() const { return tag_; }
    const RectF& rect() const { return rect_; }
    bool hasHover() const { return hoverIdx_ >= 0 || hoverPlayIdx_ >= 0 || hoverChipIdx_ >= 0; }
    const std::vector<DropdownItem>& items() const { return items_; }
    int firstUnselectedIndex() const {
        for (size_t i = 0; i < items_.size(); ++i) {
            if (!items_[i].selected) return static_cast<int>(i);
        }
        return items_.empty() ? -1 : 0;
    }
    bool itemSelectClientPointPx(int idx, POINT& outPt) const {
        if (!open_ || !hwnd_ || idx < 0 || idx >= static_cast<int>(items_.size())) return false;
        const float xDip = std::min(listRectLocal_.left + 28.0f, std::max(listRectLocal_.left + 8.0f, listRectLocal_.right - 64.0f));
        const float yDip = listRectLocal_.top + 5.0f - scroll_.snappedDip(dpiScale_) + (static_cast<float>(idx) + 0.5f) * itemH_;
        if (!listRectLocal_.contains(xDip, yDip)) return false;
        outPt = { static_cast<LONG>(std::round(xDip * dpiScale_)),
                  static_cast<LONG>(std::round(yDip * dpiScale_)) };
        return true;
    }

    bool handleWheel(int delta);
    void renderShadowOnParent(const ui::UiPainter& p) const;

private:
    bool ensureChildWindow();
    void layoutInternal();
    void syncWindowGeometry();
    void repaintOverlay() const;
    RectF playButtonRectLocal(const RectF& itemRect) const;
    DropdownHit hitTestActionLocal(float x, float y) const;
    bool tickAnimation(const ui::FrameTime& ft);
    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    void paintToDC(HDC targetDc);

    HWND parent_ = nullptr;
    HINSTANCE hInst_ = nullptr;
    HWND hwnd_ = nullptr;
    Callbacks cb_;
    ui::D2DSurface surface_;

    bool dark_ = true;
    UiLang uiLang_ = UiLang::En;
    float dpiScale_ = 1.0f;

    bool open_ = false;
    int tag_ = 0;
    bool twoLine_ = false;
    float itemH_ = 32.0f;
    float maxH_ = 280.0f;
    float minW_ = 220.0f;
    float minLeft_ = 0.0f;
    float maxRight_ = 800.0f;
    float minTop_ = 0.0f;
    float maxBottom_ = 600.0f;
    RectF anchorWinRect_{};

    std::vector<DropdownItem> items_;
    std::wstring demoPrefix_;
    std::vector<DropdownDemoChip> demoChips_;
    std::vector<RectF> chipRectsLocal_;
    bool hasPlaying_ = false;
    bool hasLoading_ = false;
    std::string playingId_;
    std::string loadingId_;
    std::wstring errorNotice_;

    float headerH_ = 0.0f;
    float footerErrH_ = 0.0f;
    RectF rect_{};          // Parent client DIPs
    RectF listRectLocal_{}; // Overlay-local DIPs (origin 0,0)
    int hoverIdx_ = -1;
    int hoverPlayIdx_ = -1;
    int hoverChipIdx_ = -1;
    bool trackingLeave_ = false;
    ui::SmoothScroller scroll_;
    platform::win32::WindowFrameDriver frameDriver_;
};

} // namespace settings_ui
} // namespace hoverdict
