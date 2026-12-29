#include "platform/image_codec.h"

#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <mutex>

using Microsoft::WRL::ComPtr;

namespace hoverdict {
namespace platform {

namespace {

// Cached agile WIC factory (`CLSID_WICImagingFactory` is registered `ThreadingModel=Both`).
// Intentionally kept alive until OS process teardown so CRT `atexit` never calls `Release()`
// after `CoUninitialize()`.
IWICImagingFactory* getAgileWicFactory() {
    static std::atomic<IWICImagingFactory*> sFactory{ nullptr };
    if (IWICImagingFactory* f = sFactory.load(std::memory_order_acquire)) {
        return f;
    }
    static std::mutex sMu;
    std::lock_guard<std::mutex> lk(sMu);
    if (IWICImagingFactory* f = sFactory.load(std::memory_order_relaxed)) {
        return f;
    }
    ComPtr<IWICImagingFactory> created;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                   CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&created))) && created) {
        sFactory.store(created.Detach(), std::memory_order_release);
    }
    return sFactory.load(std::memory_order_relaxed);
}

} // namespace

bool encodeBgraToJpeg(const uint8_t* bgra,
                      int width,
                      int height,
                      int jpegQuality,
                      std::vector<uint8_t>& outJpeg) {
    outJpeg.clear();
    if (!bgra || width <= 0 || height <= 0) return false;

    IWICImagingFactory* wic = getAgileWicFactory();
    if (!wic) return false;

    ComPtr<IStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) ||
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

    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGR;
    if (FAILED(frame->Initialize(props.Get())) ||
        FAILED(frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height))) ||
        FAILED(frame->SetPixelFormat(&pf))) {
        return false;
    }

    if (IsEqualGUID(pf, GUID_WICPixelFormat32bppBGR)) {
        // Direct zero-copy 32bppBGR encode from the BGRA buffer (`width * 4` stride).
        const UINT stride = static_cast<UINT>(width) * 4u;
        const UINT totalBytes = stride * static_cast<UINT>(height);
        if (FAILED(frame->WritePixels(static_cast<UINT>(height), stride, totalBytes,
                                      const_cast<BYTE*>(bgra)))) {
            return false;
        }
    } else if (IsEqualGUID(pf, GUID_WICPixelFormat24bppBGR)) {
        // When WIC's JPEG encoder negotiates 24bppBGR via `[in,out]` SetPixelFormat, stream through
        // an L1/L2-resident 64 KB stack strip instead of allocating a 2-6 MB full-frame `bgr` vector.
        const size_t srcRowBytes = static_cast<size_t>(width) * 4;
        const size_t dstRowBytes = static_cast<size_t>(width) * 3;
        uint8_t stackBuf[65536];
        std::vector<uint8_t> wideRowFallback;
        uint8_t* strip = stackBuf;
        int maxRows = static_cast<int>(sizeof(stackBuf) / dstRowBytes);
        if (maxRows < 1) {
            wideRowFallback.resize(dstRowBytes);
            strip = wideRowFallback.data();
            maxRows = 1;
        }
        for (int y = 0; y < height; y += maxRows) {
            const int rows = std::min(maxRows, height - y);
            for (int r = 0; r < rows; ++r) {
                const uint8_t* s = bgra + static_cast<size_t>(y + r) * srcRowBytes;
                uint8_t* d = strip + static_cast<size_t>(r) * dstRowBytes;
                for (int x = 0; x < width; ++x) {
                    d[x * 3 + 0] = s[x * 4 + 0];
                    d[x * 3 + 1] = s[x * 4 + 1];
                    d[x * 3 + 2] = s[x * 4 + 2];
                }
            }
            if (FAILED(frame->WritePixels(static_cast<UINT>(rows),
                                          static_cast<UINT>(dstRowBytes),
                                          static_cast<UINT>(static_cast<size_t>(rows) * dstRowBytes),
                                          strip))) {
                return false;
            }
        }
    } else {
        return false;
    }

    if (FAILED(frame->Commit()) || FAILED(encoder->Commit())) {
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

} // namespace platform
} // namespace hoverdict
