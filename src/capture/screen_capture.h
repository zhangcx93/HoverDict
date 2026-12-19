#pragma once

#include "common/types.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace hoverdict {

// Exact IEEE-754 binary16 -> linear HDR shoulder -> sRGB8 reference conversion.
inline uint8_t fp16BitsToSrgb8Reference(uint16_t h) {
    uint32_t s = (h >> 15) & 0x1u, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu, f = 0;
    if (e == 0) {
        if (m == 0) f = s << 31;
        else {
            while ((m & 0x400u) == 0) { m <<= 1; --e; }
            ++e; m &= ~0x400u;
            f = (s << 31) | ((e + 112u) << 23) | (m << 13);
        }
    } else if (e == 31) {
        f = (s << 31) | 0x7F800000u | (m << 13);
    } else {
        f = (s << 31) | ((e + 112u) << 23) | (m << 13);
    }
    float v = 0.0f;
    std::memcpy(&v, &f, 4);
    if (!(v > 0.0f)) return 0;
    if (v > 1.0f) v = std::min(1.0f, v / (1.0f + (v - 1.0f) * 0.5f));
    float sr = (v <= 0.0031308f) ? (12.92f * v) : (1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f);
    return static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(sr * 255.0f)), 0, 255));
}

// O(1) 64 KB lookup table mapping every 16-bit FP16 channel directly to sRGB8 (eliminates ~19.3M std::pow calls on 4K HDR).
inline const uint8_t* fp16ToSrgb8Lut() {
    static uint8_t sLut[65536];
    static std::once_flag sOnce;
    std::call_once(sOnce, []() {
        for (uint32_t i = 0; i < 65536u; ++i) {
            sLut[i] = fp16BitsToSrgb8Reference(static_cast<uint16_t>(i));
        }
    });
    return sLut;
}

inline uint8_t fp16BitsToSrgb8(uint16_t h) {
    return fp16ToSrgb8Lut()[h];
}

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

    // Captures the underlying visual scene on `monitorRect` cleanly for background context reasoning,
    // excluding HoverDict's own opaque windows without sending synchronous cross-process WM_PRINT calls.
    // Default implementation delegates to `captureRegion(monitorRect, outImg)`.
    virtual bool captureSceneExcludingOverlays(const RectI& monitorRect,
                                               CapturedImage& outImg,
                                               bool /*maskCaptionOverlay*/ = true) {
        return captureRegion(monitorRect, outImg);
    }

    // Lightweight zero-pixel query for the topmost non-overlay application window on `monitorRect`.
    // Returns true when fast metadata-only probing is supported so window-switch checks avoid GPU capture.
    virtual bool querySceneWindowContextExcludingOverlays(const RectI& /*monitorRect*/,
                                                          ScreenContext& /*outCtx*/) {
        return false;
    }

    // Called on display topology / HDR / resolution / DPI changes to tear down stale capture resources.
    virtual void invalidate() = 0;

    // Computes the top-panel VLM context crop in `img` pixel coordinates for `cropMode`.
    static RectI computeVlmContextCropRect(const CapturedImage& img,
                                           const RectI* focusScreenRect = nullptr,
                                           VlmCropMode cropMode = VlmCropMode::ProseParagraph);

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
