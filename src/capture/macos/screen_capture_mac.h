#pragma once

#include "capture/screen_capture.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace hoverdict {

// Native macOS screen capture backend powered by ScreenCaptureKit
// (SCScreenshotManager on macOS 14+ with SCStream single-frame fallback on macOS 13),
// excluding only HoverDict's floating overlay windows (popup, word highlight, region veil)
// so HoverDict's own Main Window sandbox remains fully capturable across all monitors.
class MacScreenCapture final : public IScreenCapture {
public:
    using OverlayWindowIdsProvider = std::function<std::vector<uint32_t>()>;

    MacScreenCapture();
    ~MacScreenCapture() override;

    // Provides CGWindowIDs of HoverDict's overlay windows (popup, highlight, snip veil, caption)
    // to exclude from capture without hiding HoverDict's normal Main/Settings windows.
    void setOverlayWindowNumbersProvider(OverlayWindowIdsProvider provider);
    void setCaptionWindowNumber(uint32_t windowNumber);

    bool captureAroundCursor(int cursorX, int cursorY, CapturedImage& outImg) override;
    bool captureRegion(const RectI& regionRect, CapturedImage& outImg) override;
    bool captureSceneExcludingOverlays(const RectI& monitorRect,
                                       CapturedImage& outImg,
                                       bool maskCaptionOverlay = true) override;
    bool querySceneWindowContextExcludingOverlays(const RectI& monitorRect,
                                                  ScreenContext& outCtx) override;
    void invalidate() override;

    // Fast preflight check without triggering a system prompt.
    static bool hasScreenCapturePermission();
    // Triggers the system Screen Recording permission prompt once.
    static bool requestScreenCapturePermission();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace hoverdict
