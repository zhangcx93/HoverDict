#pragma once

#include "common/i18n.h"
#include "common/types.h"
#include "ui/win/d2d_surface.h"

#include <windows.h>

#include <chrono>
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

    RegionSelectionOverlay();
    ~RegionSelectionOverlay();

    RegionSelectionOverlay(const RegionSelectionOverlay&) = delete;
    RegionSelectionOverlay& operator=(const RegionSelectionOverlay&) = delete;

    bool create(HINSTANCE hInst);
    void destroy();

    void setSnipCommitCallback(SnipCommitCallback cb) { onSnipCommit_ = std::move(cb); }

    // Direct mouse-drag updates (from global hook thread via controller HWND).
    void updateDragRect(const RectI& screenRect, bool dark);
    // Enter interactive keyboard-snip crosshair mode (left-drag to select, Esc/Right-click to cancel).
    void startSnipMode(UiLang uiLang, bool dark);

    void hideImmediate();
    void handleDisplayOrDpiChange();
    bool isVisible() const { return boxVisible_ || snipActive_; }
    bool isSnipActive() const { return snipActive_; }

private:
    static constexpr UINT_PTR kThrottleTimerId = 3201;

    LRESULT handleBoxMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT handleVeilMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT handleHintMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    void renderBoxNow(bool isRetry = false);
    void showHintPill(UiLang uiLang, bool dark);
    void hideBoxOnly();
    void stopSnipModeInternal();

    HWND boxHwnd_ = nullptr;
    HWND veilHwnd_ = nullptr;
    HWND hintHwnd_ = nullptr;
    HBRUSH veilBrush_ = nullptr;

    ui::D2DSurface boxSurf_;
    ui::D2DSurface hintSurf_;
    SnipCommitCallback onSnipCommit_;

    bool boxVisible_ = false;
    bool dark_ = true;
    RectI activeRect_{};
    RectI pendingRect_{};
    bool hasPendingRender_ = false;
    bool throttleTimerRunning_ = false;
    std::chrono::steady_clock::time_point lastRender_{};

    // Keyboard snip mode state
    bool snipActive_ = false;
    bool snipDragging_ = false;
    POINT snipStart_{};
    UiLang snipLang_ = UiLang::En;
};

} // namespace hoverdict
