#pragma once

#include "common/i18n.h"
#include "common/types.h"
#include "platform/win/win32_window_utils.h"
#include "ui/win/d2d_surface.h"

#include <windows.h>

#include <functional>

namespace hoverdict {

// Ultra-lightweight, capture-excluded Direct2D marquee box overlay for whole-paragraph region selection.
// Supports two seamless modes:
//   1) Direct mouse-drag mode (Mouse5/Mouse4/Middle/Alt+Right): click-through, non-activating tight box.
//   2) Keyboard snip mode (e.g. Ctrl+Shift+Q / Tray): lightweight LWA_ALPHA crosshair veil + top hint pill
//      + left-drag box selection, cancelled with Esc or Right-click.
class RegionSelectionOverlay {
public:
    using SnipCommitCallback = std::function<void(const RectI& screenRect)>;
    using SnipHiddenCallback = std::function<void()>;

    RegionSelectionOverlay();
    ~RegionSelectionOverlay();

    RegionSelectionOverlay(const RegionSelectionOverlay&) = delete;
    RegionSelectionOverlay& operator=(const RegionSelectionOverlay&) = delete;

    bool create(HINSTANCE hInst);
    void destroy();

    void setSnipCommitCallback(SnipCommitCallback cb) { onSnipCommit_ = std::move(cb); }
    void setSnipHiddenCallback(SnipHiddenCallback cb) { onSnipHidden_ = std::move(cb); }

    // Direct mouse-drag updates (from global hook thread via controller HWND).
    void updateDragRect(const RectI& screenRect, bool dark);
    // Enter interactive keyboard-snip crosshair mode (left-drag to select, Esc/Right-click to cancel).
    void startSnipMode(UiLang uiLang, bool dark);

    void hideImmediate();
    void handleDisplayOrDpiChange();
    bool isVisible() const { return boxVisible_ || snipActive_; }
    bool isSnipActive() const { return snipActive_; }
    bool saveBoxSnapshotPng(const std::wstring& path, uint32_t backdropRgb = 0xFFFFFF) const;

private:
    static constexpr UINT_PTR kThrottleTimerId = 3201;
    static constexpr UINT WM_APP_REGION_VSYNC  = WM_APP + 163;

    LRESULT handleBoxMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT handleVeilMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT handleHintMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    void renderBoxNow(bool isRetry = false);
    void showHintPill(UiLang uiLang, bool dark);
    bool ensureWindowsCreated();
    void hideBoxOnly();
    void stopSnipModeInternal();

    HINSTANCE hInst_ = nullptr;
    HWND boxHwnd_ = nullptr;
    HWND veilHwnd_ = nullptr;
    HWND hintHwnd_ = nullptr;
    HBRUSH veilBrush_ = nullptr;

    ui::D2DSurface boxSurf_;
    ui::D2DSurface hintSurf_;
    ID2D1RenderTarget* cachedBoxRt_ = nullptr;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> boxBrush_;
    Microsoft::WRL::ComPtr<ID2D1StrokeStyle> draftDashStyle_;
    SnipCommitCallback onSnipCommit_;
    SnipHiddenCallback onSnipHidden_;

    bool boxVisible_ = false;
    bool dark_ = true;
    RectI pendingRect_{};
    bool hasPendingRender_ = false;
    bool throttleTimerRunning_ = false;
    platform::win32::VsyncFramePacer vsyncPacer_;
    bool vsyncReady_ = false;

    // Keyboard snip mode state
    bool snipActive_ = false;
    bool snipDragging_ = false;
    POINT snipStart_{};
};

} // namespace hoverdict
