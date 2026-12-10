#pragma once

#include "capture/screen_capture.h"

namespace hoverdict {

// macOS screen capture backend (ready for ScreenCaptureKit on macOS 13+ during Mac development).
class MacScreenCapture final : public IScreenCapture {
public:
    MacScreenCapture() = default;
    ~MacScreenCapture() override = default;

    bool captureAroundCursor(int cursorX, int cursorY, CapturedImage& outImg) override;
    bool captureRegion(const RectI& regionRect, CapturedImage& outImg) override;
    void invalidate() override;
};

} // namespace hoverdict
