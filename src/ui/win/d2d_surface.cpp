#include "ui/win/d2d_surface.h"
#include "ui/win/resource_ids.h"
#include "common/utf8.h"

#include <wincodec.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace hoverdict {
namespace ui {

namespace {

struct CachedIconImage {
    UINT width = 0, height = 0;
    std::vector<uint8_t> pbgra;
};

const CachedIconImage* getCachedAppIconFrame(int targetPx) {
    static std::mutex mu;
    static std::map<int, CachedIconImage> cache;
    static constexpr int kSizes[] = { 16, 20, 24, 32, 40, 48, 64, 128, 256 };
    int chosenPx = 256;
    for (int s : kSizes) { if (s >= targetPx) { chosenPx = s; break; } }

    std::lock_guard<std::mutex> lock(mu);
    if (auto it = cache.find(chosenPx); it != cache.end()) {
        return it->second.pbgra.empty() ? nullptr : &it->second;
    }

    CachedIconImage img;
    HMODULE hMod = GetModuleHandleW(nullptr);
    HRSRC hGrp = FindResourceW(hMod, MAKEINTRESOURCEW(IDI_APP_ICON), RT_GROUP_ICON);
    HGLOBAL hGrpMem = hGrp ? LoadResource(hMod, hGrp) : nullptr;
    auto* dirBytes = hGrpMem ? static_cast<PBYTE>(LockResource(hGrpMem)) : nullptr;
    int iconId = dirBytes ? LookupIconIdFromDirectoryEx(dirBytes, TRUE, chosenPx, chosenPx, LR_DEFAULTCOLOR) : 0;
    HRSRC hIco = (iconId > 0) ? FindResourceW(hMod, MAKEINTRESOURCEW(iconId), RT_ICON) : nullptr;
    DWORD icoSz = hIco ? SizeofResource(hMod, hIco) : 0;
    HGLOBAL hIcoMem = hIco ? LoadResource(hMod, hIco) : nullptr;
    auto* icoBytes = hIcoMem ? static_cast<const uint8_t*>(LockResource(hIcoMem)) : nullptr;

    if (icoBytes && icoSz >= 8 && icoBytes[0] == 0x89 && icoBytes[1] == 0x50 &&
        icoBytes[2] == 0x4E && icoBytes[3] == 0x47) {
        ComPtr<IWICImagingFactory> wic;
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapDecoder> dec;
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICFormatConverter> conv;
        UINT w = 0, h = 0;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
            SUCCEEDED(wic->CreateStream(&stream)) &&
            SUCCEEDED(stream->InitializeFromMemory(const_cast<BYTE*>(icoBytes), icoSz)) &&
            SUCCEEDED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &dec)) &&
            SUCCEEDED(dec->GetFrame(0, &frame)) &&
            SUCCEEDED(wic->CreateFormatConverter(&conv)) &&
            SUCCEEDED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                       WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)) &&
            SUCCEEDED(conv->GetSize(&w, &h)) && w > 0 && h > 0) {
            std::vector<uint8_t> buf(static_cast<size_t>(w) * h * 4);
            if (SUCCEEDED(conv->CopyPixels(nullptr, w * 4, static_cast<UINT>(buf.size()), buf.data()))) {
                img.width = w; img.height = h; img.pbgra = std::move(buf);
            }
        }
    } else if (icoBytes && icoSz >= sizeof(BITMAPINFOHEADER)) {
        BITMAPINFOHEADER bih{};
        std::memcpy(&bih, icoBytes, sizeof(bih));
        if (bih.biSize >= sizeof(BITMAPINFOHEADER) && bih.biBitCount == 32 &&
            bih.biCompression == BI_RGB && bih.biWidth > 0 && bih.biHeight != 0) {
            const UINT w = static_cast<UINT>(bih.biWidth);
            const bool topDown = (bih.biHeight < 0);
            const UINT rawH = static_cast<UINT>(topDown ? -bih.biHeight : bih.biHeight);
            const UINT h = (rawH == w * 2) ? w : (rawH / 2);
            const size_t xorBytes = static_cast<size_t>(w) * h * 4;
            if (h > 0 && bih.biSize + xorBytes <= icoSz) {
                const uint8_t* src = icoBytes + bih.biSize;
                std::vector<uint8_t> buf(xorBytes);
                for (UINT y = 0; y < h; ++y) {
                    const uint8_t* sRow = src + static_cast<size_t>(topDown ? y : (h - 1 - y)) * w * 4;
                    uint8_t* dRow = buf.data() + static_cast<size_t>(y) * w * 4;
                    for (UINT x = 0; x < w; ++x) {
                        uint32_t a = sRow[x * 4 + 3];
                        dRow[x * 4 + 0] = static_cast<uint8_t>((sRow[x * 4 + 0] * a + 127) / 255);
                        dRow[x * 4 + 1] = static_cast<uint8_t>((sRow[x * 4 + 1] * a + 127) / 255);
                        dRow[x * 4 + 2] = static_cast<uint8_t>((sRow[x * 4 + 2] * a + 127) / 255);
                        dRow[x * 4 + 3] = static_cast<uint8_t>(a);
                    }
                }
                img.width = w; img.height = h; img.pbgra = std::move(buf);
            }
        }
    }

    auto res = cache.emplace(chosenPx, std::move(img));
    return res.first->second.pbgra.empty() ? nullptr : &res.first->second;
}

struct CachedRtIconBitmap {
    ID2D1RenderTarget* rt = nullptr;
    UINT chosenPx = 0;
    ComPtr<ID2D1Bitmap> bmp;
};

std::mutex gRtIconBitmapMu;
std::vector<CachedRtIconBitmap> gRtIconBitmaps;

void evictCachedAppIconsForTarget(ID2D1RenderTarget* rt) {
    if (!rt) return;
    std::lock_guard<std::mutex> lk(gRtIconBitmapMu);
    gRtIconBitmaps.erase(
        std::remove_if(gRtIconBitmaps.begin(), gRtIconBitmaps.end(),
                       [rt](const CachedRtIconBitmap& e) { return e.rt == rt; }),
        gRtIconBitmaps.end());
}

} // namespace

// =============================================================================
// UiBrushes
// =============================================================================

void UiBrushes::init(ID2D1RenderTarget* rt, const UiPalette& pal) {
    if (!rt) return;
    reset();
    rt->CreateSolidColorBrush(pal.canvasBg, &canvas);
    rt->CreateSolidColorBrush(pal.sidebarBg, &sidebar);
    rt->CreateSolidColorBrush(pal.surface, &surface);
    rt->CreateSolidColorBrush(pal.surfaceBorder, &border);
    rt->CreateSolidColorBrush(pal.divider, &div);
    rt->CreateSolidColorBrush(pal.insetBg, &inset);
    rt->CreateSolidColorBrush(pal.insetBorder, &insetBorder);
    rt->CreateSolidColorBrush(pal.inputBg, &input);
    rt->CreateSolidColorBrush(pal.inputBgDisabled, &inputDisabled);
    rt->CreateSolidColorBrush(pal.inputBorder, &inputBorder);
    rt->CreateSolidColorBrush(pal.controlBg, &ctrl);
    rt->CreateSolidColorBrush(pal.controlHover, &ctrlHover);
    rt->CreateSolidColorBrush(pal.toggleOffBg, &toggleOff);
    rt->CreateSolidColorBrush(pal.toggleOffHoverBg, &toggleOffHover);
    rt->CreateSolidColorBrush(pal.segTrackBg, &segTrack);
    rt->CreateSolidColorBrush(pal.segActiveBg, &segActive);
    rt->CreateSolidColorBrush(pal.segActiveBorder, &segActiveBd);
    rt->CreateSolidColorBrush(pal.textPrimary, &primary);
    rt->CreateSolidColorBrush(pal.textSecondary, &sec);
    rt->CreateSolidColorBrush(pal.textMuted, &muted);
    rt->CreateSolidColorBrush(pal.textDisabled, &disabled);
    rt->CreateSolidColorBrush(pal.accent, &accent);
    rt->CreateSolidColorBrush(pal.accentHover, &accentHover);
    rt->CreateSolidColorBrush(pal.accentSoft, &accentSoft);
    rt->CreateSolidColorBrush(pal.accentBorder, &accentBd);
    rt->CreateSolidColorBrush(pal.accentText, &accentTxt);
    rt->CreateSolidColorBrush(pal.onAccent, &onAccent);
    rt->CreateSolidColorBrush(pal.success, &success);
    rt->CreateSolidColorBrush(pal.successSoft, &successSoft);
    rt->CreateSolidColorBrush(pal.successBorder, &successBd);
    rt->CreateSolidColorBrush(pal.warning, &warning);
    rt->CreateSolidColorBrush(pal.warningSoft, &warningSoft);
    rt->CreateSolidColorBrush(pal.warningBorder, &warningBd);
    rt->CreateSolidColorBrush(pal.danger, &danger);
    rt->CreateSolidColorBrush(pal.dangerSoft, &dangerSoft);
    rt->CreateSolidColorBrush(pal.dangerBorder, &dangerBd);
    rt->CreateSolidColorBrush(pal.lemmaBg, &lemmaBg);
    rt->CreateSolidColorBrush(pal.lemmaBorder, &lemmaBd);
    rt->CreateSolidColorBrush(pal.lemmaText, &lemmaTxt);
    rt->CreateSolidColorBrush(pal.scrollThumb, &scrollThumb);
}

void UiBrushes::reset() {
    *this = UiBrushes{};
}

// =============================================================================
// DibBuffer
// =============================================================================

bool DibBuffer::ensure(int wPx, int hPx, bool allowOversize, bool preserveCapacity) {
    if (wPx <= 0 || hPx <= 0) return false;
    const int allocW = allowOversize ? std::max(wPx, ((wPx + 255) / 256) * 256) : wPx;
    const int allocH = allowOversize ? std::max(hPx, ((hPx + 191) / 192) * 192) : hPx;
    if (dc_ && bmp_ && bits_) {
        if (allowOversize || preserveCapacity) {
            const bool shrinkExcessive = !preserveCapacity &&
                                         ((capW_ > allocW + 512) || (capH_ > allocH + 384));
            if (wPx <= capW_ && hPx <= capH_ && !shrinkExcessive) {
                w_ = wPx;
                h_ = hPx;
                return true;
            }
        } else if (w_ == wPx && h_ == hPx && capW_ == wPx && capH_ == hPx) {
            return true;
        }
    }
    release();

    HDC sdc = GetDC(nullptr);
    if (!sdc) return false;
    dc_ = CreateCompatibleDC(sdc);
    ReleaseDC(nullptr, sdc);
    if (!dc_) return false;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = allocW;
    bmi.bmiHeader.biHeight = -allocH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    bmp_ = CreateDIBSection(dc_, &bmi, DIB_RGB_COLORS, &bits_, nullptr, 0);
    if (!bmp_ || !bits_) { release(); return false; }
    oldBmp_ = SelectObject(dc_, bmp_);
    w_ = wPx;
    h_ = hPx;
    capW_ = allocW;
    capH_ = allocH;
    ++generation_;
    if (generation_ == 0) generation_ = 1;
    return true;
}

void DibBuffer::release() {
    if (dc_) {
        if (oldBmp_) { SelectObject(dc_, oldBmp_); oldBmp_ = nullptr; }
        if (bmp_) { DeleteObject(bmp_); bmp_ = nullptr; }
        DeleteDC(dc_);
        dc_ = nullptr;
    }
    bits_ = nullptr;
    w_ = 0;
    h_ = 0;
    capW_ = 0;
    capH_ = 0;
}

// =============================================================================
// UiTextFormats
// =============================================================================

bool UiTextFormats::init(IDWriteFactory* dwrite, UiLang uiLang) {
    if (!dwrite) return false;
    if (initialized_ && uiLang_ == uiLang) return true;

    ResolvedFontFamilies families = resolveFontFamilies(dwrite, uiLang);
    for (size_t r = 0; r < kTextRoleCount; ++r) {
        const TextRoleSpec& spec = kTextRoleSpecs[r];
        for (size_t w = 0; w < kTextWeightCount; ++w) {
            if (!createTextFormatForRole(dwrite, families, spec, static_cast<TextWeight>(w),
                                         formats_[r][w], &metrics_[r][w])) {
                reset();
                return false;
            }
            if (spec.ellipsis) applyEllipsisTrimming(dwrite, formats_[r][w].Get());
        }
    }
    uiLang_ = uiLang;
    initialized_ = true;
    return true;
}

bool UiTextFormats::setUiLanguage(IDWriteFactory* dwrite, UiLang uiLang) {
    return (initialized_ && uiLang_ == uiLang) ? true : init(dwrite, uiLang);
}

void UiTextFormats::reset() {
    for (auto& row : formats_) for (auto& slot : row) slot.Reset();
    initialized_ = false;
}

IDWriteTextFormat* UiTextFormats::get(TextRole role, TextWeight weight) const {
    size_t r = static_cast<size_t>(role), w = static_cast<size_t>(weight);
    if (r >= kTextRoleCount) r = static_cast<size_t>(TextRole::Body);
    if (w >= kTextWeightCount) w = static_cast<size_t>(TextWeight::Regular);
    return formats_[r][w].Get();
}

const FontMetricsDip& UiTextFormats::metrics(TextRole role, TextWeight weight) const {
    size_t r = static_cast<size_t>(role), w = static_cast<size_t>(weight);
    if (r >= kTextRoleCount) r = static_cast<size_t>(TextRole::Body);
    if (w >= kTextWeightCount) w = static_cast<size_t>(TextWeight::Regular);
    return metrics_[r][w];
}

// =============================================================================
// D2DSurface
// =============================================================================

bool D2DSurface::initMinimal(bool needDWrite) {
    if (!d2dFactory_ && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2dFactory_.GetAddressOf()))) {
        return false;
    }
    if (needDWrite && !dwrite_ &&
        FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf())))) {
        return false;
    }
    return true;
}

bool D2DSurface::ensureRenderTarget() {
    if (!d2dFactory_ && !initMinimal(false)) return false;
    return rt_ ? true : createUiDCRenderTarget(d2dFactory_.Get(), rt_);
}

bool D2DSurface::init(UiLang uiLang) {
    if (!initMinimal(true)) return false;
    fullFormats_ = true;
    if (!formats_.init(dwrite_.Get(), uiLang)) return false;
    return ensureRenderTarget();
}

bool D2DSurface::setUiLanguage(UiLang uiLang) {
    if (!dwrite_) return init(uiLang);
    fullFormats_ = true;
    return formats_.setUiLanguage(dwrite_.Get(), uiLang);
}

bool D2DSurface::beginDraw(int wPx, int hPx, float dpiScale,
                           bool layeredGrayscale, IDWriteRenderingParams* textParams,
                           bool allowOversizeDib, bool preserveCapacity) {
    if (!rt_) {
        boundDibGen_ = 0;
        boundDc_ = nullptr;
        boundDpiScale_ = 0.0f;
        if (fullFormats_ ? !init() : !ensureRenderTarget()) return false;
    }
    if (!dib_.ensure(wPx, hPx, allowOversizeDib, preserveCapacity)) return false;
    if (boundDibGen_ != dib_.generation() || boundDc_ != dib_.dc() || boundW_ != wPx || boundH_ != hPx) {
        RECT bindRc{ 0, 0, wPx, hPx };
        if (FAILED(rt_->BindDC(dib_.dc(), &bindRc))) return false;
        boundDibGen_ = dib_.generation();
        boundDc_ = dib_.dc();
        boundW_ = wPx;
        boundH_ = hPx;
        boundDpiScale_ = 0.0f; // Re-apply DPI after every BindDC so resized HiDPI surfaces never drift
    }
    if (std::fabs(boundDpiScale_ - dpiScale) > 1e-4f) {
        rt_->SetDpi(96.0f * dpiScale, 96.0f * dpiScale);
        boundDpiScale_ = dpiScale;
    }
    rt_->BeginDraw();
    rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt_->SetTextAntialiasMode(layeredGrayscale ? D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE
                                               : D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    if (textParams) rt_->SetTextRenderingParams(textParams);
    rt_->SetTransform(D2D1::Matrix3x2F::Identity());
    return true;
}

bool D2DSurface::endDrawAndBlit(HDC targetDc, int wPx, int hPx) {
    if (!rt_) return false;
    HRESULT hr = rt_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) { releaseTargetOnly(); return false; }
    if (targetDc && dib_.dc()) BitBlt(targetDc, 0, 0, wPx, hPx, dib_.dc(), 0, 0, SRCCOPY);
    return SUCCEEDED(hr);
}

bool D2DSurface::endDrawToLayeredWindow(HWND hwnd, POINT ptDst, BYTE constAlpha) {
    if (!rt_) return false;
    HRESULT hr = rt_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) { releaseTargetOnly(); return false; }
    if (hwnd && dib_.dc()) {
        SIZE szWnd{ dib_.width(), dib_.height() };
        POINT ptSrc{ 0, 0 };
        BLENDFUNCTION bf{ AC_SRC_OVER, 0, constAlpha, AC_SRC_ALPHA };
        UpdateLayeredWindow(hwnd, nullptr, &ptDst, &szWnd, dib_.dc(), &ptSrc, 0, &bf, ULW_ALPHA);
    }
    return SUCCEEDED(hr);
}

bool D2DSurface::presentLayeredAlphaOnly(HWND hwnd, BYTE constAlpha) const {
    if (!hwnd || !dib_.valid()) return false;
    BLENDFUNCTION bf{ AC_SRC_OVER, 0, constAlpha, AC_SRC_ALPHA };
    return UpdateLayeredWindow(hwnd, nullptr, nullptr, nullptr, nullptr, nullptr, 0, &bf, ULW_ALPHA) != FALSE;
}

const UiBrushes& D2DSurface::brushes(const UiPalette& pal, bool dark) {
    if (rt_ && (cachedBrushesRt_ != rt_.Get() || cachedBrushesDark_ != dark || !cachedBrushes_.canvas)) {
        cachedBrushes_.init(rt_.Get(), pal);
        cachedBrushesRt_ = rt_.Get();
        cachedBrushesDark_ = dark;
    }
    return cachedBrushes_;
}

void D2DSurface::releaseTargetOnly() {
    evictCachedAppIconsForTarget(rt_.Get());
    cachedBrushes_.reset();
    cachedBrushesRt_ = nullptr;
    rt_.Reset();
    dib_.release();
    boundDibGen_ = 0;
    boundDc_ = nullptr;
    boundW_ = 0;
    boundH_ = 0;
    boundDpiScale_ = 0.0f;
}

void D2DSurface::release() {
    releaseTargetOnly();
    formats_.reset();
    fullFormats_ = false;
    dwrite_.Reset();
    d2dFactory_.Reset();
}

float D2DSurface::measureTextW(const std::wstring& text, TextStyle style, float maxW) const {
    return measureTextWidth(dwrite_.Get(), formats_.get(style), text, maxW);
}

float D2DSurface::measureTextH(const std::wstring& text, TextStyle style, float maxW) const {
    IDWriteTextFormat* tf = formats_.get(style);
    if (!dwrite_ || !tf || text.empty() || maxW <= 1.0f) return 0.0f;
    ComPtr<IDWriteTextLayout> tl;
    if (FAILED(dwrite_->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), tf, maxW, 8192.0f, &tl)) || !tl) {
        return 0.0f;
    }
    DWRITE_TEXT_METRICS tm{};
    return SUCCEEDED(tl->GetMetrics(&tm)) ? tm.height : 0.0f;
}

float D2DSurface::measureButtonW(const std::wstring& text, float minW, float padX) const {
    return std::max(minW, std::ceil(measureTextW(text, text::controlLabel(), 420.0f) + padX * 2.0f));
}

void applyEllipsisTrimming(IDWriteFactory* dwrite, IDWriteTextFormat* fmt) {
    if (!dwrite || !fmt) return;
    ComPtr<IDWriteInlineObject> sign;
    if (SUCCEEDED(dwrite->CreateEllipsisTrimmingSign(fmt, &sign)) && sign) {
        DWRITE_TRIMMING tr{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        fmt->SetTrimming(&tr, sign.Get());
    }
}

void applyEllipsisTrimming(IDWriteFactory* dwrite, IDWriteTextFormat* fmt, IDWriteTextLayout* layout) {
    if (!dwrite || !fmt || !layout) return;
    ComPtr<IDWriteInlineObject> sign;
    if (SUCCEEDED(dwrite->CreateEllipsisTrimmingSign(fmt, &sign)) && sign) {
        DWRITE_TRIMMING tr{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        layout->SetTrimming(&tr, sign.Get());
    }
}

float measureTextWidth(IDWriteFactory* dwrite, IDWriteTextFormat* tf, const std::wstring& text, float maxW) {
    if (!dwrite || !tf || text.empty()) return 0.0f;
    ComPtr<IDWriteTextLayout> tl;
    if (SUCCEEDED(dwrite->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), tf,
                                           std::max(1.0f, maxW), 40.0f, &tl)) && tl) {
        DWRITE_TEXT_METRICS tm{};
        tl->GetMetrics(&tm);
        return std::ceil(tm.width);
    }
    return 0.0f;
}

ComPtr<ID2D1StrokeStyle> makeRoundStrokeStyle(ID2D1Factory* factory) {
    ComPtr<ID2D1StrokeStyle> stroke;
    if (factory) {
        factory->CreateStrokeStyle(
            D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                        D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
            nullptr, 0, &stroke);
    }
    return stroke;
}

UINT queryWindowDpi(HWND hwnd) {
    if (hwnd) {
        if (UINT dpi = GetDpiForWindow(hwnd); dpi > 0) return dpi;
    }
    UINT sysDpi = GetDpiForSystem();
    return sysDpi > 0 ? sysDpi : 96u;
}

float queryWindowDpiScale(HWND hwnd) {
    return dpiToScale(queryWindowDpi(hwnd));
}

void applyDpiChanged(HWND hwnd, WPARAM wParam, LPARAM lParam, float& dpiScale, bool& inDpiChange,
                     const std::function<void()>& onAfterResize) {
    UINT newDpi = HIWORD(wParam);
    if (newDpi == 0) newDpi = LOWORD(wParam);
    if (newDpi == 0) newDpi = queryWindowDpi(hwnd);
    dpiScale = dpiToScale(newDpi);

    const bool prevInDpiChange = inDpiChange;
    inDpiChange = true;
    if (hwnd) {
        if (const auto* s = reinterpret_cast<const RECT*>(lParam)) {
            SetWindowPos(hwnd, nullptr, s->left, s->top, s->right - s->left, s->bottom - s->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
    if (onAfterResize) onAfterResize();
    inDpiChange = prevInDpiChange;
}

void clampRectToMonitorWorkArea(int& x, int& y, int w, int h, HMONITOR hMon, int margin) {
    MONITORINFO mi{ sizeof(mi) };
    if (!GetMonitorInfoW(hMon, &mi)) return;
    const int minX = mi.rcWork.left + margin;
    const int minY = mi.rcWork.top + margin;
    const int maxX = std::max(minX, static_cast<int>(mi.rcWork.right) - w - margin);
    const int maxY = std::max(minY, static_cast<int>(mi.rcWork.bottom) - h - margin);
    x = std::max(minX, std::min(maxX, x));
    y = std::max(minY, std::min(maxY, y));
}

void drawAppIcon(ID2D1RenderTarget* rt, const RectF& destRect, float dpiScale, float opacity) {
    if (!rt || destRect.empty()) return;
    int targetPx = std::max(16, static_cast<int>(std::ceil(
        std::max(destRect.width(), destRect.height()) * std::max(1.0f, dpiScale))));
    const CachedIconImage* img = getCachedAppIconFrame(targetPx);
    if (!img || img->width == 0 || img->height == 0 || img->pbgra.empty()) return;

    ComPtr<ID2D1Bitmap> bmp;
    {
        std::lock_guard<std::mutex> lk(gRtIconBitmapMu);
        for (const auto& entry : gRtIconBitmaps) {
            if (entry.rt == rt && entry.chosenPx == img->width) {
                bmp = entry.bmp;
                break;
            }
        }
    }
    if (!bmp) {
        D2D1_BITMAP_PROPERTIES bmpProps = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
        if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(img->width, img->height),
                                       img->pbgra.data(), img->width * 4, bmpProps, &bmp)) && bmp) {
            std::lock_guard<std::mutex> lk(gRtIconBitmapMu);
            gRtIconBitmaps.push_back({ rt, img->width, bmp });
        }
    }
    if (bmp) {
        rt->DrawBitmap(bmp.Get(), D2D1::RectF(destRect.left, destRect.top, destRect.right, destRect.bottom),
                       opacity, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }
}

bool saveBgraPng(const std::wstring& path, const uint8_t* bgra, int width, int height) {
    if (!bgra || width <= 0 || height <= 0) return false;
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
           SUCCEEDED(wic->CreateStream(&stream)) &&
           SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
           SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
           SUCCEEDED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
           SUCCEEDED(enc->CreateNewFrame(&frame, nullptr)) &&
           SUCCEEDED(frame->Initialize(nullptr)) &&
           SUCCEEDED(frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height))) &&
           SUCCEEDED(frame->SetPixelFormat(&pf)) &&
           SUCCEEDED(frame->WritePixels(static_cast<UINT>(height), static_cast<UINT>(width * 4),
                                        static_cast<UINT>(static_cast<size_t>(width) * height * 4),
                                        const_cast<BYTE*>(bgra))) &&
           SUCCEEDED(frame->Commit()) &&
           SUCCEEDED(enc->Commit());
}

bool savePremulDibSnapshotPng(const DibBuffer& dib, const std::wstring& path,
                              uint32_t backdropRgb, float alphaScale,
                              int cropTop, int cropH) {
    if (!dib.valid()) return false;
    const int w = dib.width();
    const int top = std::max(0, std::min(dib.height(), cropTop));
    const int h = (cropH < 0) ? (dib.height() - top) : std::min(dib.height() - top, cropH);
    if (h <= 0) return false;

    const auto* base = static_cast<const uint8_t*>(dib.bits());
    const size_t srcStride = dib.strideBytes();
    std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4);
    const float sc = std::max(0.0f, std::min(1.0f, alphaScale));
    const uint8_t bgR = static_cast<uint8_t>((backdropRgb >> 16) & 0xFF);
    const uint8_t bgG = static_cast<uint8_t>((backdropRgb >> 8) & 0xFF);
    const uint8_t bgB = static_cast<uint8_t>(backdropRgb & 0xFF);

    for (int y = 0; y < h; ++y) {
        const uint8_t* srcRow = base + static_cast<size_t>(top + y) * srcStride;
        uint8_t* dstRow = bgra.data() + static_cast<size_t>(y) * w * 4;
        for (int x = 0; x < w; ++x) {
            const size_t si = static_cast<size_t>(x) * 4;
            const float invA = 1.0f - (srcRow[si + 3] / 255.0f) * sc;
            dstRow[si + 0] = static_cast<uint8_t>(std::min(255.0f, srcRow[si + 0] * sc + bgB * invA));
            dstRow[si + 1] = static_cast<uint8_t>(std::min(255.0f, srcRow[si + 1] * sc + bgG * invA));
            dstRow[si + 2] = static_cast<uint8_t>(std::min(255.0f, srcRow[si + 2] * sc + bgR * invA));
            dstRow[si + 3] = 255;
        }
    }
    return saveBgraPng(path, bgra.data(), w, h);
}

HMONITOR monitorForCursor(bool primaryFallback) {
    POINT pt{};
    GetCursorPos(&pt);
    return MonitorFromPoint(pt, primaryFallback ? MONITOR_DEFAULTTOPRIMARY : MONITOR_DEFAULTTONEAREST);
}

POINT centerWindowOnMonitor(HMONITOR hMon, int wPx, int hPx) {
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!hMon || !GetMonitorInfoW(hMon, &mi)) {
        return { 0, 0 };
    }
    int monW = mi.rcWork.right - mi.rcWork.left;
    int monH = mi.rcWork.bottom - mi.rcWork.top;
    return { mi.rcWork.left + std::max(0, (monW - wPx) / 2),
             mi.rcWork.top + std::max(0, (monH - hPx) / 2) };
}

void copyUtf8ToClipboard(HWND owner, const std::string& utf8) {
    std::wstring w = utf8ToWide(utf8);
    if (w.empty() || !OpenClipboard(owner)) return;
    EmptyClipboard();
    if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (w.size() + 1) * sizeof(wchar_t))) {
        if (void* dst = GlobalLock(mem)) {
            std::memcpy(dst, w.c_str(), (w.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(mem);
            SetClipboardData(CF_UNICODETEXT, mem);
        } else {
            GlobalFree(mem);
        }
    }
    CloseClipboard();
}

ComPtr<ID2D1LinearGradientBrush> makeLinearGradientBrush(
    ID2D1RenderTarget* rt, D2D1_POINT_2F p0, D2D1_POINT_2F p1,
    const D2D1_GRADIENT_STOP* stops, uint32_t count) {
    ComPtr<ID2D1GradientStopCollection> gsc;
    ComPtr<ID2D1LinearGradientBrush> grad;
    if (rt && stops && count > 0 &&
        SUCCEEDED(rt->CreateGradientStopCollection(stops, count, &gsc)) &&
        SUCCEEDED(rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(p0, p1), gsc.Get(), &grad))) {
        return grad;
    }
    return nullptr;
}

} // namespace ui
} // namespace hoverdict
