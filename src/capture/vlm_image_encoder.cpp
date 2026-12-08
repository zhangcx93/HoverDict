#include "capture/screen_capture.h"

#include <wincodec.h>
#include <algorithm>
#include <cmath>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

namespace {

void resampleCropBgra(const CapturedImage& img, const RectI& crop,
                      int dstW, int dstH, std::vector<uint8_t>& buf) {
    const int cropW = crop.width(), cropH = crop.height();
    buf.resize(static_cast<size_t>(dstW) * dstH * 4);
    if (dstW == cropW && dstH == cropH) {
        const size_t rowBytes = static_cast<size_t>(cropW) * 4;
        for (int y = 0; y < cropH; ++y) {
            const uint8_t* sRow = img.bgra.data() + (static_cast<size_t>(crop.top + y) * img.width + crop.left) * 4;
            std::memcpy(buf.data() + static_cast<size_t>(y) * rowBytes, sRow, rowBytes);
        }
        return;
    }

    const double scaleX = static_cast<double>(dstW) / cropW;
    const double scaleY = static_cast<double>(dstH) / cropH;
    for (int y = 0; y < dstH; ++y) {
        double sy = static_cast<double>(crop.top) + (y + 0.5) / scaleY - 0.5;
        int y0 = std::clamp(static_cast<int>(std::floor(sy)), crop.top, crop.bottom - 1);
        int y1 = std::min(crop.bottom - 1, y0 + 1);
        double fy = std::clamp(sy - y0, 0.0, 1.0);
        for (int x = 0; x < dstW; ++x) {
            double sx = static_cast<double>(crop.left) + (x + 0.5) / scaleX - 0.5;
            int x0 = std::clamp(static_cast<int>(std::floor(sx)), crop.left, crop.right - 1);
            int x1 = std::min(crop.right - 1, x0 + 1);
            double fx = std::clamp(sx - x0, 0.0, 1.0);
            const uint8_t* p00 = &img.bgra[(y0 * img.width + x0) * 4];
            const uint8_t* p10 = &img.bgra[(y0 * img.width + x1) * 4];
            const uint8_t* p01 = &img.bgra[(y1 * img.width + x0) * 4];
            const uint8_t* p11 = &img.bgra[(y1 * img.width + x1) * 4];
            uint8_t* dst = &buf[(y * dstW + x) * 4];
            for (int c = 0; c < 3; ++c) {
                double v = (1 - fx) * (1 - fy) * p00[c] + fx * (1 - fy) * p10[c] +
                           (1 - fx) * fy * p01[c] + fx * fy * p11[c];
                dst[c] = static_cast<uint8_t>(std::clamp(v, 0.0, 255.0));
            }
            dst[3] = 255;
        }
    }
}

bool encodeBgraBufferToJpeg(const std::vector<uint8_t>& buf, int dstW, int dstH,
                            int jpegQuality, std::vector<uint8_t>& outJpeg) {
    outJpeg.clear();
    if (dstW <= 0 || dstH <= 0 || buf.size() < static_cast<size_t>(dstW) * dstH * 4) return false;

    ComPtr<IWICImagingFactory> wic;
    ComPtr<IStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
        FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) ||
        FAILED(wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder)) ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(encoder->CreateNewFrame(&frame, &props))) {
        return false;
    }

    PROPBAG2 opt{};
    opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
    VARIANT var{};
    var.vt = VT_R4;
    var.fltVal = std::clamp(static_cast<float>(jpegQuality) / 100.0f, 0.1f, 1.0f);
    props->Write(1, &opt, &var);

    WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
    if (FAILED(frame->Initialize(props.Get())) ||
        FAILED(frame->SetSize(static_cast<UINT>(dstW), static_cast<UINT>(dstH))) ||
        FAILED(frame->SetPixelFormat(&pf))) {
        return false;
    }

    std::vector<uint8_t> bgr(static_cast<size_t>(dstW) * dstH * 3);
    for (size_t i = 0, j = 0; i < static_cast<size_t>(dstW) * dstH * 4; i += 4, j += 3) {
        bgr[j] = buf[i]; bgr[j + 1] = buf[i + 1]; bgr[j + 2] = buf[i + 2];
    }
    if (FAILED(frame->WritePixels(static_cast<UINT>(dstH), static_cast<UINT>(dstW * 3),
                                  static_cast<UINT>(bgr.size()), bgr.data())) ||
        FAILED(frame->Commit()) || FAILED(encoder->Commit())) {
        return false;
    }

    STATSTG stat{};
    if (FAILED(stream->Stat(&stat, STATFLAG_NONAME))) return false;
    size_t sz = static_cast<size_t>(stat.cbSize.QuadPart);
    outJpeg.resize(sz);
    LARGE_INTEGER zero{};
    stream->Seek(zero, STREAM_SEEK_SET, nullptr);
    ULONG read = 0;
    if (FAILED(stream->Read(outJpeg.data(), static_cast<ULONG>(sz), &read))) return false;
    outJpeg.resize(read);
    return !outJpeg.empty();
}

} // namespace

bool ScreenCapture::encodeRoiWithCursorMarkerJpeg(const CapturedImage& img,
                                                  std::vector<uint8_t>& outJpeg,
                                                  int maxWidth,
                                                  int jpegQuality,
                                                  const RectI* focusScreenRect,
                                                  VlmCropMode cropMode,
                                                  int maxHeight) {
    if (!img.valid()) return false;

    const float dpiScale = std::max(1.0f, static_cast<float>(img.dpi) / 96.0f);
    const int cursorImgX = img.cursorX - img.screenX;
    const int cursorImgY = img.cursorY - img.screenY;

    RectI crop{ 0, 0, img.width, img.height };
    if (cropMode == VlmCropMode::ProseParagraph && focusScreenRect && !focusScreenRect->empty()) {
        const int padX = static_cast<int>(std::round(64.0f * dpiScale));
        const int padY = static_cast<int>(std::round(72.0f * dpiScale));
        const int minCurX = static_cast<int>(std::round(360.0f * dpiScale));
        const int minCurY = static_cast<int>(std::round(200.0f * dpiScale));
        int fL = std::min(focusScreenRect->left - img.screenX - padX, cursorImgX - minCurX);
        int fT = std::min(focusScreenRect->top - img.screenY - padY, cursorImgY - minCurY);
        int fR = std::max(focusScreenRect->right - img.screenX + padX, cursorImgX + minCurX);
        int fB = std::max(focusScreenRect->bottom - img.screenY + padY, cursorImgY + minCurY);
        crop.left   = std::clamp(fL, 0, img.width - 1);
        crop.top    = std::clamp(fT, 0, img.height - 1);
        crop.right  = std::clamp(fR, crop.left + 1, img.width);
        crop.bottom = std::clamp(fB, crop.top + 1, img.height);
    } else {
        RectI bounds{ 0, 0, img.width, img.height };
        if (img.context.surfaceKind == "window" && !img.context.targetWindowRect.empty()) {
            RectI wr{
                std::max(0, img.context.targetWindowRect.left - img.screenX),
                std::max(0, img.context.targetWindowRect.top - img.screenY),
                std::min(img.width, img.context.targetWindowRect.right - img.screenX),
                std::min(img.height, img.context.targetWindowRect.bottom - img.screenY)
            };
            const int minAppW = static_cast<int>(std::round(420.0f * dpiScale));
            const int minAppH = static_cast<int>(std::round(260.0f * dpiScale));
            if (wr.contains(cursorImgX, cursorImgY) && wr.width() >= minAppW && wr.height() >= minAppH) {
                bounds = wr;
            }
        }
        const float halfWDips = (cropMode == VlmCropMode::VisionFallback) ? 480.0f : 640.0f;
        const float halfHDips = (cropMode == VlmCropMode::VisionFallback) ? 260.0f : 360.0f;
        crop = clampAndRebalanceRect(cursorImgX, cursorImgY,
                                     static_cast<int>(std::round(halfWDips * dpiScale)),
                                     static_cast<int>(std::round(halfHDips * dpiScale)),
                                     bounds);
    }

    const int cropW = crop.width(), cropH = crop.height();
    double scale = 1.0;
    if (maxWidth > 0 && cropW > maxWidth) scale = std::min(scale, static_cast<double>(maxWidth) / cropW);
    if (maxHeight > 0 && cropH > maxHeight) scale = std::min(scale, static_cast<double>(maxHeight) / cropH);
    const int dstW = std::max(1, static_cast<int>(std::round(cropW * scale)));
    const int dstH = std::max(1, static_cast<int>(std::round(cropH * scale)));
    const double scaleX = static_cast<double>(dstW) / cropW;
    const double scaleY = static_cast<double>(dstH) / cropH;

    std::vector<uint8_t> buf;
    resampleCropBgra(img, crop, dstW, dstH, buf);

    // Hollow crimson ring + outer cross ticks around exact cursor coordinate
    int cx = static_cast<int>(std::round((cursorImgX - crop.left) * scaleX));
    int cy = static_cast<int>(std::round((cursorImgY - crop.top) * scaleY));
    auto blendPixel = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b, float a) {
        if (x < 0 || y < 0 || x >= dstW || y >= dstH) return;
        uint8_t* p = &buf[(y * dstW + x) * 4];
        p[0] = static_cast<uint8_t>(p[0] * (1.0f - a) + b * a);
        p[1] = static_cast<uint8_t>(p[1] * (1.0f - a) + g * a);
        p[2] = static_cast<uint8_t>(p[2] * (1.0f - a) + r * a);
        p[3] = 255;
    };
    for (int dy = -16; dy <= 16; ++dy) {
        for (int dx = -16; dx <= 16; ++dx) {
            float d = std::sqrt(static_cast<float>(dx * dx + dy * dy));
            if (d >= 11.5f && d <= 14.0f) blendPixel(cx + dx, cy + dy, 255, 45, 85, 0.92f);
            else if (d > 14.0f && d <= 15.4f) blendPixel(cx + dx, cy + dy, 255, 255, 255, 0.65f);
        }
    }
    for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx)
            blendPixel(cx + dx, cy + dy, 255, 45, 85, 0.75f);
    for (int k = 16; k <= 22; ++k) {
        blendPixel(cx + k, cy, 255, 45, 85, 0.9f); blendPixel(cx - k, cy, 255, 45, 85, 0.9f);
        blendPixel(cx, cy + k, 255, 45, 85, 0.9f); blendPixel(cx, cy - k, 255, 45, 85, 0.9f);
    }

    return encodeBgraBufferToJpeg(buf, dstW, dstH, jpegQuality, outJpeg);
}

bool ScreenCapture::encodeRegionJpeg(const CapturedImage& img,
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
