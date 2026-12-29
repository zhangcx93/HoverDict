#pragma once

#include "common/types.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace hoverdict {

// Exact IEEE-754 binary16 -> linear float decoder.
inline float decodeFp16ToLinearFloat(uint16_t h) {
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
    return v;
}

inline uint8_t linearFloatToSrgb8(float v) {
    if (!(v > 0.0f)) return 0;
    v = std::min(1.0f, v);
    const float sr = (v <= 0.0031308f) ? (12.92f * v) : (1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f);
    return static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(sr * 255.0f)), 0, 255));
}

// Exact IEEE-754 binary16 -> linear HDR shoulder -> sRGB8 reference conversion (1.0 == 80 nits SDR paper white).
inline uint8_t fp16BitsToSrgb8Reference(uint16_t h) {
    float v = decodeFp16ToLinearFloat(h);
    if (!(v > 0.0f)) return 0;
    if (v > 1.0f) v = std::min(1.0f, v / (1.0f + (v - 1.0f) * 0.5f));
    return linearFloatToSrgb8(v);
}

// Per-monitor SDR-white-normalized scRGB FP16 -> sRGB8 conversion (`sdrWhiteScale = SDRWhiteLevel / 1000.0f`,
// e.g. 2.5-4.0 for 200-320 nit Windows HDR desktops/games). Preserves exact `fp16BitsToSrgb8Reference` at 1.0f,
// while preventing 80-300 nit HDR game scenes from clipping into 240-nit white dialogue subtitles.
inline uint8_t fp16BitsToSrgb8Hdr(uint16_t h, float sdrWhiteScale) {
    if (!(sdrWhiteScale > 1.02f)) return fp16BitsToSrgb8Reference(h);
    const float v = decodeFp16ToLinearFloat(h);
    if (!(v > 0.0f)) return 0;
    if (!std::isfinite(v)) return 255;
    const float x = v / std::clamp(sdrWhiteScale, 1.0f, 12.5f);
    constexpr float kKnee = 0.82f;
    constexpr float kHead = 1.0f - kKnee;
    const float mapped = (x <= kKnee)
        ? x
        : (kKnee + kHead * ((x - kKnee) / (kHead + (x - kKnee))));
    return linearFloatToSrgb8(mapped);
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

// Cached 64 KB LUT for the active monitor's `DISPLAYCONFIG_SDR_WHITE_LEVEL` scale (rebuilt only when slider scale changes).
inline const uint8_t* fp16ToSrgb8HdrLut(float sdrWhiteScale) {
    if (!(sdrWhiteScale > 1.02f)) return fp16ToSrgb8Lut();
    const int quantKey = static_cast<int>(std::lround(std::clamp(sdrWhiteScale, 1.0f, 12.5f) * 20.0f));
    static std::mutex sMu;
    static int sCachedKey = -1;
    static uint8_t sHdrLut[65536];
    std::lock_guard<std::mutex> lk(sMu);
    if (sCachedKey != quantKey) {
        const float qScale = static_cast<float>(quantKey) / 20.0f;
        for (uint32_t i = 0; i < 65536u; ++i) {
            sHdrLut[i] = fp16BitsToSrgb8Hdr(static_cast<uint16_t>(i), qScale);
        }
        sCachedKey = quantKey;
    }
    return sHdrLut;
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
