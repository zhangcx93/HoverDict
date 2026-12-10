#pragma once

#include "common/types.h"

#include <cstdint>
#include <vector>

namespace hoverdict {

enum class VlmCropMode {
    ProseParagraph = 0, // Word sits in a sentence/paragraph: keep full paragraph crisp + generous visual margins
    VisualScene = 1,    // Confirmed UI button/menu/icon/game HUD/desktop: preserve broad visual scene around cursor
    VisionFallback = 2  // Local OCR missed (tiny PDF/unselected script/stylized text): balanced sharper 960x520 DIP crop
};

// Platform-neutral screen capture interface (DXGI/BitBlt on Windows, ScreenCaptureKit/CoreGraphics on macOS).
class IScreenCapture {
public:
    virtual ~IScreenCapture() = default;

    // Captures a generous visual-context ROI around physical screen point (cursorX, cursorY)
    // along with target window/desktop/app metadata without freezing or interrupting the desktop or fullscreen app.
    virtual bool captureAroundCursor(int cursorX, int cursorY, CapturedImage& outImg) = 0;

    // Captures an explicit screen rectangle (e.g., user-drawn paragraph box).
    virtual bool captureRegion(const RectI& regionRect, CapturedImage& outImg) = 0;

    // Called on display topology / HDR / resolution / DPI changes to tear down stale capture resources.
    virtual void invalidate() = 0;

    // Shared cross-platform VLM image encoders (pixel crop + bicubic zoom strip + cursor marker + OS JPEG codec).
    static bool encodeRoiWithCursorMarkerJpeg(const CapturedImage& img,
                                              std::vector<uint8_t>& outJpeg,
                                              int maxWidth = 1152,
                                              int jpegQuality = 85,
                                              const RectI* focusScreenRect = nullptr,
                                              VlmCropMode cropMode = VlmCropMode::ProseParagraph,
                                              int maxHeight = 720,
                                              int cursorWordHeightPx = 0);

    static bool encodeRegionJpeg(const CapturedImage& img,
                                 std::vector<uint8_t>& outJpeg,
                                 int maxWidth = 1400,
                                 int maxHeight = 1400,
                                 int jpegQuality = 86);
};

} // namespace hoverdict
