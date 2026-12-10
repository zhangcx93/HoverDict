#include "platform/image_codec.h"

#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>

using Microsoft::WRL::ComPtr;

namespace hoverdict {
namespace platform {

bool encodeBgraToJpeg(const uint8_t* bgra,
                      int width,
                      int height,
                      int jpegQuality,
                      std::vector<uint8_t>& outJpeg) {
    outJpeg.clear();
    if (!bgra || width <= 0 || height <= 0) return false;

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
        FAILED(frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height))) ||
        FAILED(frame->SetPixelFormat(&pf))) {
        return false;
    }

    const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
    std::vector<uint8_t> bgr(pixelCount * 3);
    for (size_t i = 0, j = 0; i < pixelCount * 4; i += 4, j += 3) {
        bgr[j] = bgra[i];
        bgr[j + 1] = bgra[i + 1];
        bgr[j + 2] = bgra[i + 2];
    }
    if (FAILED(frame->WritePixels(static_cast<UINT>(height), static_cast<UINT>(width * 3),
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

} // namespace platform
} // namespace hoverdict
