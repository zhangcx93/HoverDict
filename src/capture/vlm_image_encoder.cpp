#include "capture/screen_capture.h"
#include "platform/image_codec.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace hoverdict {

namespace {

void resampleCropBgraInto(const CapturedImage& img, const RectI& crop,
                          std::vector<uint8_t>& buf, int canvasW,
                          int dstX, int dstY, int dstW, int dstH) {
    const int cropW = crop.width(), cropH = crop.height();
    if (dstW == cropW && dstH == cropH) {
        const size_t rowBytes = static_cast<size_t>(cropW) * 4;
        for (int y = 0; y < cropH; ++y) {
            const uint8_t* sRow = img.bgra.data() + (static_cast<size_t>(crop.top + y) * img.width + crop.left) * 4;
            uint8_t* dRow = buf.data() + (static_cast<size_t>(dstY + y) * canvasW + dstX) * 4;
            std::memcpy(dRow, sRow, rowBytes);
        }
        return;
    }

    const double scaleX = static_cast<double>(dstW) / cropW;
    const double scaleY = static_cast<double>(dstH) / cropH;
    struct BilinearXTap {
        size_t off0;
        size_t off1;
        double w0;
        double w1;
    };
    std::vector<BilinearXTap> xTaps(static_cast<size_t>(dstW));
    for (int x = 0; x < dstW; ++x) {
        const double sx = static_cast<double>(crop.left) + (x + 0.5) / scaleX - 0.5;
        const int x0 = std::clamp(static_cast<int>(std::floor(sx)), crop.left, crop.right - 1);
        const int x1 = std::min(crop.right - 1, x0 + 1);
        const double fx = std::clamp(sx - x0, 0.0, 1.0);
        xTaps[static_cast<size_t>(x)] = {
            static_cast<size_t>(x0) * 4,
            static_cast<size_t>(x1) * 4,
            1.0 - fx,
            fx
        };
    }

    const size_t srcStride = static_cast<size_t>(img.width) * 4;
    for (int y = 0; y < dstH; ++y) {
        const double sy = static_cast<double>(crop.top) + (y + 0.5) / scaleY - 0.5;
        const int y0 = std::clamp(static_cast<int>(std::floor(sy)), crop.top, crop.bottom - 1);
        const int y1 = std::min(crop.bottom - 1, y0 + 1);
        const double fy = std::clamp(sy - y0, 0.0, 1.0);
        const double fy0 = 1.0 - fy;
        const uint8_t* sRow0 = img.bgra.data() + static_cast<size_t>(y0) * srcStride;
        const uint8_t* sRow1 = img.bgra.data() + static_cast<size_t>(y1) * srcStride;
        uint8_t* dRow = buf.data() + (static_cast<size_t>(dstY + y) * canvasW + dstX) * 4;
        for (int x = 0; x < dstW; ++x) {
            const auto& t = xTaps[static_cast<size_t>(x)];
            const uint8_t* p00 = sRow0 + t.off0;
            const uint8_t* p10 = sRow0 + t.off1;
            const uint8_t* p01 = sRow1 + t.off0;
            const uint8_t* p11 = sRow1 + t.off1;
            const double w00 = t.w0 * fy0;
            const double w10 = t.w1 * fy0;
            const double w01 = t.w0 * fy;
            const double w11 = t.w1 * fy;
            uint8_t* dst = dRow + static_cast<size_t>(x) * 4;
            for (int c = 0; c < 3; ++c) {
                const double v = w00 * p00[c] + w10 * p10[c] + w01 * p01[c] + w11 * p11[c];
                dst[c] = static_cast<uint8_t>(std::clamp(v, 0.0, 255.0));
            }
            dst[3] = 255;
        }
    }
}

void resampleCropBgra(const CapturedImage& img, const RectI& crop,
                      int dstW, int dstH, std::vector<uint8_t>& buf) {
    buf.resize(static_cast<size_t>(dstW) * dstH * 4);
    resampleCropBgraInto(img, crop, buf, dstW, 0, 0, dstW, dstH);
}

inline double catmullRomWeight(double t) {
    t = std::abs(t);
    if (t < 1.0) return (1.5 * t - 2.5) * t * t + 1.0;
    if (t < 2.0) return ((-0.5 * t + 2.5) * t - 4.0) * t + 2.0;
    return 0.0;
}

// Separable Catmull-Rom bicubic upscale for crisp magnified glyph strokes.
void resampleCropCatmullRomInto(const CapturedImage& img, const RectI& crop,
                                std::vector<uint8_t>& buf, int canvasW,
                                int dstX, int dstY, int dstW, int dstH) {
    const int cropW = crop.width(), cropH = crop.height();
    if (cropW <= 0 || cropH <= 0 || dstW <= 0 || dstH <= 0) return;

    const double scaleX = static_cast<double>(dstW) / cropW;
    const double scaleY = static_cast<double>(dstH) / cropH;

    struct CubicXTap {
        size_t off[4];
        double w[4];
    };
    std::vector<CubicXTap> xTaps(static_cast<size_t>(dstW));
    for (int x = 0; x < dstW; ++x) {
        const double sx = (x + 0.5) / scaleX - 0.5;
        const int ix0 = static_cast<int>(std::floor(sx)) - 1;
        double ws[4];
        double wsum = 0.0;
        for (int k = 0; k < 4; ++k) {
            ws[k] = catmullRomWeight(sx - (ix0 + k));
            wsum += ws[k];
        }
        const double invW = (wsum > 1e-9) ? (1.0 / wsum) : 1.0;
        auto& tap = xTaps[static_cast<size_t>(x)];
        for (int k = 0; k < 4; ++k) {
            const int cx = std::clamp(crop.left + std::clamp(ix0 + k, 0, cropW - 1), 0, img.width - 1);
            tap.off[k] = static_cast<size_t>(cx) * 4;
            tap.w[k] = ws[k] * invW;
        }
    }

    std::vector<float> tmp(static_cast<size_t>(dstW) * cropH * 3);
    const size_t srcStride = static_cast<size_t>(img.width) * 4;
    for (int y = 0; y < cropH; ++y) {
        const int sy = std::clamp(crop.top + y, 0, img.height - 1);
        const uint8_t* row = img.bgra.data() + static_cast<size_t>(sy) * srcStride;
        float* tRow = tmp.data() + static_cast<size_t>(y) * dstW * 3;
        for (int x = 0; x < dstW; ++x) {
            const auto& tap = xTaps[static_cast<size_t>(x)];
            double c0 = 0.0, c1 = 0.0, c2 = 0.0;
            for (int k = 0; k < 4; ++k) {
                const uint8_t* p = row + tap.off[k];
                const double wk = tap.w[k];
                c0 += p[0] * wk;
                c1 += p[1] * wk;
                c2 += p[2] * wk;
            }
            float* tp = tRow + static_cast<size_t>(x) * 3;
            tp[0] = static_cast<float>(c0);
            tp[1] = static_cast<float>(c1);
            tp[2] = static_cast<float>(c2);
        }
    }

    for (int y = 0; y < dstH; ++y) {
        const double sy = (y + 0.5) / scaleY - 0.5;
        const int iy0 = static_cast<int>(std::floor(sy)) - 1;
        double ws[4];
        double wsum = 0.0;
        for (int k = 0; k < 4; ++k) {
            ws[k] = catmullRomWeight(sy - (iy0 + k));
            wsum += ws[k];
        }
        const double invW = (wsum > 1e-9) ? (1.0 / wsum) : 1.0;
        const float* tRows[4];
        for (int k = 0; k < 4; ++k) {
            const int cy = std::clamp(iy0 + k, 0, cropH - 1);
            tRows[k] = tmp.data() + static_cast<size_t>(cy) * dstW * 3;
            ws[k] *= invW;
        }
        uint8_t* dRow = buf.data() + (static_cast<size_t>(dstY + y) * canvasW + dstX) * 4;
        for (int x = 0; x < dstW; ++x) {
            const size_t xOff = static_cast<size_t>(x) * 3;
            double c0 = 0.0, c1 = 0.0, c2 = 0.0;
            for (int k = 0; k < 4; ++k) {
                const float* tp = tRows[k] + xOff;
                const double wk = ws[k];
                c0 += tp[0] * wk;
                c1 += tp[1] * wk;
                c2 += tp[2] * wk;
            }
            dRow[x * 4 + 0] = static_cast<uint8_t>(std::clamp(std::round(c0), 0.0, 255.0));
            dRow[x * 4 + 1] = static_cast<uint8_t>(std::clamp(std::round(c1), 0.0, 255.0));
            dRow[x * 4 + 2] = static_cast<uint8_t>(std::clamp(std::round(c2), 0.0, 255.0));
            dRow[x * 4 + 3] = 255;
        }
    }
}

void drawHollowRingMarker(std::vector<uint8_t>& buf, int canvasW,
                          int clipTop, int clipBottom,
                          int cx, int cy,
                          float innerR, float outerR, float haloR,
                          int tickStart, int tickEnd, float ringAlpha) {
    auto blendPixel = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b, float a) {
        if (x < 0 || x >= canvasW || y < clipTop || y >= clipBottom) return;
        uint8_t* p = &buf[(static_cast<size_t>(y) * canvasW + x) * 4];
        p[0] = static_cast<uint8_t>(p[0] * (1.0f - a) + b * a);
        p[1] = static_cast<uint8_t>(p[1] * (1.0f - a) + g * a);
        p[2] = static_cast<uint8_t>(p[2] * (1.0f - a) + r * a);
        p[3] = 255;
    };

    // Completely hollow ring (NO center dot!) so interior strokes of small CJK/Latin glyphs stay untouched.
    const int rad = static_cast<int>(std::ceil(haloR)) + 1;
    for (int dy = -rad; dy <= rad; ++dy) {
        for (int dx = -rad; dx <= rad; ++dx) {
            float d = std::sqrt(static_cast<float>(dx * dx + dy * dy));
            if (d >= innerR && d <= outerR) {
                blendPixel(cx + dx, cy + dy, 255, 45, 85, ringAlpha);
            } else if (d > outerR && d <= haloR) {
                blendPixel(cx + dx, cy + dy, 255, 255, 255, 0.65f);
            }
        }
    }
    // Vertical ticks ONLY (above & below the ring) so horizontal neighbors on the same text line are never struck through.
    for (int k = tickStart; k <= tickEnd; ++k) {
        blendPixel(cx, cy - k, 255, 45, 85, 0.90f);
        blendPixel(cx, cy + k, 255, 45, 85, 0.90f);
    }
}

void drawBorderPointerTriangles(std::vector<uint8_t>& buf, int canvasW,
                                int clipLeft, int clipRight,
                                int clipTop, int clipBottom,
                                int zCx) {
    auto putPixel = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b, float a) {
        if (x < clipLeft || x >= clipRight || y < clipTop || y >= clipBottom) return;
        uint8_t* p = &buf[(static_cast<size_t>(y) * canvasW + x) * 4];
        p[0] = static_cast<uint8_t>(p[0] * (1.0f - a) + b * a);
        p[1] = static_cast<uint8_t>(p[1] * (1.0f - a) + g * a);
        p[2] = static_cast<uint8_t>(p[2] * (1.0f - a) + r * a);
        p[3] = 255;
    };

    // Crisp crimson downward triangle on top border & upward triangle on bottom border (with 1px white outline).
    constexpr int kTriH = 9;
    for (int dy = 0; dy <= kTriH; ++dy) {
        const int halfW = kTriH - dy;
        const int topY = clipTop + 1 + dy;
        const int botY = clipBottom - 2 - dy;
        for (int dx = -halfW - 1; dx <= halfW + 1; ++dx) {
            const bool border = (std::abs(dx) == halfW + 1 || dy == 0);
            if (border) {
                putPixel(zCx + dx, topY, 255, 255, 255, 0.92f);
                putPixel(zCx + dx, botY, 255, 255, 255, 0.92f);
            } else {
                putPixel(zCx + dx, topY, 255, 45, 85, 0.96f);
                putPixel(zCx + dx, botY, 255, 45, 85, 0.96f);
            }
        }
    }
}

void drawFocusBoxFrame(std::vector<uint8_t>& buf, int canvasW,
                       int boxL, int boxT, int boxW, int boxH,
                       int fCx, int fCy) {
    auto setPx = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b) {
        if (x < boxL || x >= boxL + boxW || y < boxT || y >= boxT + boxH) return;
        uint8_t* p = &buf[(static_cast<size_t>(y) * canvasW + x) * 4];
        p[0] = b; p[1] = g; p[2] = r; p[3] = 255;
    };

    // Crisp 3px crimson border around the outer perimeter of the focus box (never touches interior glyph pixels).
    for (int t = 0; t < 3; ++t) {
        for (int x = boxL; x < boxL + boxW; ++x) {
            setPx(x, boxT + t, 255, 45, 85);
            setPx(x, boxT + boxH - 1 - t, 255, 45, 85);
        }
        for (int y = boxT; y < boxT + boxH; ++y) {
            setPx(boxL + t, y, 255, 45, 85);
            setPx(boxL + boxW - 1 - t, y, 255, 45, 85);
        }
    }

    // Short 6px inward border ticks aligned with the exact cursor coordinate (still well outside glyph center).
    const int cx = std::clamp(fCx, boxL + 8, boxL + boxW - 9);
    const int cy = std::clamp(fCy, boxT + 8, boxT + boxH - 9);
    for (int k = 3; k < 9; ++k) {
        for (int o = -1; o <= 1; ++o) {
            setPx(cx + o, boxT + k, 255, 45, 85);
            setPx(cx + o, boxT + boxH - 1 - k, 255, 45, 85);
            setPx(boxL + k, cy + o, 255, 45, 85);
            setPx(boxL + boxW - 1 - k, cy + o, 255, 45, 85);
        }
    }
}

bool encodeBgraBufferToJpeg(const std::vector<uint8_t>& buf, int dstW, int dstH,
                            int jpegQuality, std::vector<uint8_t>& outJpeg) {
    if (dstW <= 0 || dstH <= 0 || buf.size() < static_cast<size_t>(dstW) * dstH * 4) {
        outJpeg.clear();
        return false;
    }
    return platform::encodeBgraToJpeg(buf.data(), dstW, dstH, jpegQuality, outJpeg);
}

} // namespace

RectI IScreenCapture::computeVlmContextCropRect(const CapturedImage& img,
                                                const RectI* focusScreenRect,
                                                VlmCropMode cropMode) {
    if (img.width <= 0 || img.height <= 0) return {};
    const float pxScale = std::max(1.0f, img.pixelScale);
    const float dpiScale = std::max(1.0f, static_cast<float>(img.dpi) / 96.0f) * pxScale;
    const int cursorImgX = static_cast<int>(std::lround((img.cursorX - img.screenX) * pxScale));
    const int cursorImgY = static_cast<int>(std::lround((img.cursorY - img.screenY) * pxScale));

    RectI crop{ 0, 0, img.width, img.height };
    if (cropMode == VlmCropMode::ProseParagraph && focusScreenRect && !focusScreenRect->empty()) {
        const int padX = static_cast<int>(std::round(64.0f * dpiScale));
        const int padY = static_cast<int>(std::round(72.0f * dpiScale));
        const int minCurX = static_cast<int>(std::round(360.0f * dpiScale));
        const int minCurY = static_cast<int>(std::round(200.0f * dpiScale));
        const int focusL = static_cast<int>(std::floor((focusScreenRect->left - img.screenX) * pxScale));
        const int focusT = static_cast<int>(std::floor((focusScreenRect->top - img.screenY) * pxScale));
        const int focusR = static_cast<int>(std::ceil((focusScreenRect->right - img.screenX) * pxScale));
        const int focusB = static_cast<int>(std::ceil((focusScreenRect->bottom - img.screenY) * pxScale));
        int fL = std::min(focusL - padX, cursorImgX - minCurX);
        int fT = std::min(focusT - padY, cursorImgY - minCurY);
        int fR = std::max(focusR + padX, cursorImgX + minCurX);
        int fB = std::max(focusB + padY, cursorImgY + minCurY);
        crop.left   = std::clamp(fL, 0, img.width - 1);
        crop.top    = std::clamp(fT, 0, img.height - 1);
        crop.right  = std::clamp(fR, crop.left + 1, img.width);
        crop.bottom = std::clamp(fB, crop.top + 1, img.height);
    } else {
        RectI bounds{ 0, 0, img.width, img.height };
        if (img.context.surfaceKind == "window" && !img.context.targetWindowRect.empty()) {
            RectI wr{
                std::max(0, static_cast<int>(std::floor((img.context.targetWindowRect.left - img.screenX) * pxScale))),
                std::max(0, static_cast<int>(std::floor((img.context.targetWindowRect.top - img.screenY) * pxScale))),
                std::min(img.width, static_cast<int>(std::ceil((img.context.targetWindowRect.right - img.screenX) * pxScale))),
                std::min(img.height, static_cast<int>(std::ceil((img.context.targetWindowRect.bottom - img.screenY) * pxScale)))
            };
            const int minAppW = static_cast<int>(std::round(420.0f * dpiScale));
            const int minAppH = static_cast<int>(std::round(260.0f * dpiScale));
            if (wr.contains(cursorImgX, cursorImgY) && wr.width() >= minAppW && wr.height() >= minAppH) {
                bounds = wr;
            }
        }
        const float halfWDips = (cropMode == VlmCropMode::VisionFallback) ? 560.0f : 640.0f;
        const float halfHDips = (cropMode == VlmCropMode::VisionFallback) ? 240.0f : 360.0f;
        crop = clampAndRebalanceRect(cursorImgX, cursorImgY,
                                     static_cast<int>(std::round(halfWDips * dpiScale)),
                                     static_cast<int>(std::round(halfHDips * dpiScale)),
                                     bounds);
    }
    return crop;
}

bool IScreenCapture::encodeRoiWithCursorMarkerJpeg(const CapturedImage& img,
                                                  std::vector<uint8_t>& outJpeg,
                                                  int maxWidth,
                                                  int jpegQuality,
                                                  const RectI* focusScreenRect,
                                                  VlmCropMode cropMode,
                                                  int maxHeight,
                                                  int cursorWordHeightPx) {
    if (!img.valid()) return false;

    const float pxScale = std::max(1.0f, img.pixelScale);
    const float dpiScale = std::max(1.0f, static_cast<float>(img.dpi) / 96.0f) * pxScale;
    const int cursorImgX = static_cast<int>(std::lround((img.cursorX - img.screenX) * pxScale));
    const int cursorImgY = static_cast<int>(std::lround((img.cursorY - img.screenY) * pxScale));
    const int scaledWordHeightPx = (cursorWordHeightPx > 0)
        ? static_cast<int>(std::lround(cursorWordHeightPx * pxScale))
        : 0;

    const RectI crop = computeVlmContextCropRect(img, focusScreenRect, cropMode);

    const bool allowZoomStrip = (maxWidth <= 0 || maxWidth >= 240) &&
                                (maxHeight <= 0 || maxHeight >= 260) &&
                                img.width >= 64 && img.height >= 48;
    const int sepH = allowZoomStrip ? 4 : 0;
    const int stripH = allowZoomStrip
        ? std::clamp(maxHeight > 0 ? (maxHeight * 27 / 100) : 148, 124, 168)
        : 0;
    const int mainMaxH = (maxHeight > 0 && allowZoomStrip)
        ? std::max(120, maxHeight - stripH - sepH) : maxHeight;

    const int cropW = crop.width(), cropH = crop.height();
    double scale = 1.0;
    if (maxWidth > 0 && cropW > maxWidth) scale = std::min(scale, static_cast<double>(maxWidth) / cropW);
    if (mainMaxH > 0 && cropH > mainMaxH) scale = std::min(scale, static_cast<double>(mainMaxH) / cropH);
    const int mainW = std::max(1, static_cast<int>(std::round(cropW * scale)));
    const int mainH = std::max(1, static_cast<int>(std::round(cropH * scale)));
    const double scaleX = static_cast<double>(mainW) / cropW;
    const double scaleY = static_cast<double>(mainH) / cropH;

    const bool useZoomStrip = allowZoomStrip && mainW >= 200;
    const int totalH = mainH + (useZoomStrip ? (sepH + stripH) : 0);

    std::vector<uint8_t> buf(static_cast<size_t>(mainW) * totalH * 4, 255);
    resampleCropBgraInto(img, crop, buf, mainW, 0, 0, mainW, mainH);

    // Top panel marker: hollow crimson ring + vertical ticks (no center dot, no horizontal strike-through).
    const int mainCx = static_cast<int>(std::round((cursorImgX - crop.left + 0.5) * scaleX - 0.5));
    const int mainCy = static_cast<int>(std::round((cursorImgY - crop.top + 0.5) * scaleY - 0.5));
    drawHollowRingMarker(buf, mainW, 0, mainH, mainCx, mainCy, 11.5f, 13.8f, 15.2f, 16, 22, 0.90f);

    if (useZoomStrip) {
        // Crisp dark separator bar with crimson border lines between full scene and bottom close-up panels.
        for (int y = mainH; y < mainH + sepH; ++y) {
            uint8_t* row = buf.data() + static_cast<size_t>(y) * mainW * 4;
            const bool edge = (y == mainH || y == mainH + sepH - 1);
            const uint8_t b = edge ? 88 : 50;
            const uint8_t g = edge ? 50 : 40;
            const uint8_t r = edge ? 215 : 36;
            for (int x = 0; x < mainW; ++x) {
                row[x * 4 + 0] = b; row[x * 4 + 1] = g; row[x * 4 + 2] = r; row[x * 4 + 3] = 255;
            }
        }

        const int stripTopY = mainH + sepH;
        const int smallCutoff = static_cast<int>(std::round(24.0f * dpiScale));
        const bool isLargeGlyph = (scaledWordHeightPx > smallCutoff);
        const int desiredWideFocusW = static_cast<int>(std::lround(stripH * 1.45));
        const bool useWideFocus = !isLargeGlyph && (mainW >= desiredWideFocusW + sepH + 240);
        const bool useFocusBox = useWideFocus || (mainW >= stripH + sepH + 200);
        const int focusW = useWideFocus ? desiredWideFocusW : (useFocusBox ? stripH : 0);
        const int lineW = useFocusBox ? (mainW - focusW - sepH) : mainW;

        // Bottom-left panel: UNOCCLUDED magnified close-up strip of the cursor line.
        // Marked strictly by top/bottom border arrows (no ring painted over glyph strokes!).
        // ~1.85x zoom at 96 DPI spans ~390 DIPs horizontally (~24 CJK chars) + ~85 DIPs vertically,
        // keeping full wrapped lines (e.g. 11-char Japanese clauses + next line) unclipped inside the strip.
        const double zoomLine = std::clamp(1.85 / static_cast<double>(dpiScale), 1.25, 2.1);
        const int srcStripW = std::clamp(static_cast<int>(std::round(static_cast<double>(lineW) / zoomLine)), 32, img.width);
        const int srcStripH = std::clamp(static_cast<int>(std::round(static_cast<double>(stripH) / zoomLine)), 16, img.height);
        const int sL = std::clamp(cursorImgX - srcStripW / 2, 0, std::max(0, img.width - srcStripW));
        const int sT = std::clamp(cursorImgY - srcStripH / 2, 0, std::max(0, img.height - srcStripH));
        const RectI stripSrc{ sL, sT, sL + srcStripW, sT + srcStripH };

        resampleCropCatmullRomInto(img, stripSrc, buf, mainW, 0, stripTopY, lineW, stripH);

        const double zScaleX = static_cast<double>(lineW) / srcStripW;
        const int zCx = static_cast<int>(std::round((cursorImgX - sL + 0.5) * zScaleX - 0.5));
        drawBorderPointerTriangles(buf, mainW, 0, lineW, stripTopY, totalH, zCx);

        if (useFocusBox) {
            // Vertical dark separator between line strip and red-framed target focus box.
            for (int y = stripTopY; y < totalH; ++y) {
                uint8_t* row = buf.data() + static_cast<size_t>(y) * mainW * 4;
                for (int x = lineW; x < lineW + sepH; ++x) {
                    row[x * 4 + 0] = 50; row[x * 4 + 1] = 40; row[x * 4 + 2] = 36; row[x * 4 + 3] = 255;
                }
            }

            // Bottom-right panel: UNOCCLUDED square close-up centered directly on the hovered character/word.
            // Keep >=2.5x zoom (58 DIPs) on tiny <=16px or unknown-height glyphs so 12-14px CJK inner strokes
            // ('闻' vs '闫') stay razor-sharp, while widening 17-24px prose boxes (~74-86 DIPs) for 4-char words.
            int desiredSrcBox = static_cast<int>(std::round(58.0f * dpiScale));
            if (scaledWordHeightPx > 0) {
                const int tinyCutoff = static_cast<int>(std::round(16.0f * dpiScale));
                if (scaledWordHeightPx <= tinyCutoff) {
                    desiredSrcBox = std::clamp(static_cast<int>(std::round(scaledWordHeightPx * 3.5)),
                                               static_cast<int>(std::round(40.0f * dpiScale)),
                                               static_cast<int>(std::round(60.0f * dpiScale)));
                } else if (scaledWordHeightPx <= smallCutoff) {
                    desiredSrcBox = std::clamp(static_cast<int>(std::round(scaledWordHeightPx * 3.2)),
                                               static_cast<int>(std::round(58.0f * dpiScale)),
                                               static_cast<int>(std::round(74.0f * dpiScale)));
                } else {
                    desiredSrcBox = std::clamp(static_cast<int>(std::round(scaledWordHeightPx * 1.75)),
                                               static_cast<int>(std::round(58.0f * dpiScale)),
                                               static_cast<int>(std::round(132.0f * dpiScale)));
                }
            }
            const int srcBoxH = std::clamp(desiredSrcBox, 24, std::max(24, img.height));
            const double focusAspect = (stripH > 0) ? (static_cast<double>(focusW) / static_cast<double>(stripH)) : 1.0;
            const int srcBoxW = std::clamp(static_cast<int>(std::lround(srcBoxH * focusAspect)), 24, std::max(24, img.width));
            const int fL = std::clamp(cursorImgX - srcBoxW / 2, 0, std::max(0, img.width - srcBoxW));
            const int fT = std::clamp(cursorImgY - srcBoxH / 2, 0, std::max(0, img.height - srcBoxH));
            const RectI focusSrc{ fL, fT, fL + srcBoxW, fT + srcBoxH };

            const int focusX = lineW + sepH;
            resampleCropCatmullRomInto(img, focusSrc, buf, mainW, focusX, stripTopY, focusW, stripH);

            const double fScaleX = static_cast<double>(focusW) / srcBoxW;
            const double fScaleY = static_cast<double>(stripH) / srcBoxH;
            const int fCx = focusX + static_cast<int>(std::round((cursorImgX - fL + 0.5) * fScaleX - 0.5));
            const int fCy = stripTopY + static_cast<int>(std::round((cursorImgY - fT + 0.5) * fScaleY - 0.5));
            drawFocusBoxFrame(buf, mainW, focusX, stripTopY, focusW, stripH, fCx, fCy);
        }
    }

    return encodeBgraBufferToJpeg(buf, mainW, totalH, jpegQuality, outJpeg);
}

bool IScreenCapture::encodeRegionJpeg(const CapturedImage& img,
                                     std::vector<uint8_t>& outJpeg,
                                     int maxWidth,
                                     int maxHeight,
                                     int jpegQuality) {
    if (!img.valid()) return false;
    const RectI crop{ 0, 0, img.width, img.height };
    double scale = 1.0;
    if (maxWidth > 0 && img.width > maxWidth) scale = std::min(scale, static_cast<double>(maxWidth) / img.width);
    if (maxHeight > 0 && img.height > maxHeight) scale = std::min(scale, static_cast<double>(maxHeight) / img.height);
    const int dstW = std::max(1, static_cast<int>(std::round(img.width * scale)));
    const int dstH = std::max(1, static_cast<int>(std::round(img.height * scale)));

    std::vector<uint8_t> buf;
    resampleCropBgra(img, crop, dstW, dstH, buf);
    return encodeBgraBufferToJpeg(buf, dstW, dstH, jpegQuality, outJpeg);
}

} // namespace hoverdict
