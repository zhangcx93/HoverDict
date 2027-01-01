#pragma once

#include "ui/win/design_system.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <string>

namespace hoverdict {
namespace ui {

// RAII 32bpp top-down GDI DIB section (zero GDI handle leaks).
class DibBuffer {
public:
    DibBuffer() = default;
    ~DibBuffer() { release(); }
    DibBuffer(const DibBuffer&) = delete;
    DibBuffer& operator=(const DibBuffer&) = delete;

    bool ensure(int wPx, int hPx, bool allowOversize = false, bool preserveCapacity = false);
    void release();

    HDC dc() const { return dc_; }
    HBITMAP bmp() const { return bmp_; }
    void* bits() const { return bits_; }
    int width() const { return w_; }
    int height() const { return h_; }
    int capacityWidth() const { return capW_; }
    int capacityHeight() const { return capH_; }
    size_t strideBytes() const { return static_cast<size_t>(capW_) * 4; }
    uint64_t generation() const { return generation_; }
    bool valid() const { return dc_ != nullptr && bmp_ != nullptr && bits_ != nullptr && w_ > 0 && h_ > 0; }

private:
    HDC dc_ = nullptr;
    HBITMAP bmp_ = nullptr;
    HGDIOBJ oldBmp_ = nullptr;
    void* bits_ = nullptr;
    int w_ = 0;
    int h_ = 0;
    int capW_ = 0;
    int capH_ = 0;
    uint64_t generation_ = 0;
};

// Shared DirectWrite typography cache indexed by (TextRole, TextWeight).
class UiTextFormats {
public:
    bool init(IDWriteFactory* dwrite, UiLang uiLang = UiLang::En);
    bool setUiLanguage(IDWriteFactory* dwrite, UiLang uiLang);
    void reset();

    IDWriteTextFormat* get(TextStyle style) const { return get(style.role, style.weight); }
    IDWriteTextFormat* get(TextRole role, TextWeight weight) const;
    const FontMetricsDip& metrics(TextStyle style) const { return metrics(style.role, style.weight); }
    const FontMetricsDip& metrics(TextRole role, TextWeight weight) const;

private:
    std::array<std::array<Microsoft::WRL::ComPtr<IDWriteTextFormat>, kTextWeightCount>, kTextRoleCount> formats_{};
    std::array<std::array<FontMetricsDip, kTextWeightCount>, kTextRoleCount> metrics_{};
    UiLang uiLang_ = UiLang::En;
    bool initialized_ = false;
};

// Pre-created brush palette cached on D2DSurface across frames for zero per-WM_PAINT COM allocations.
struct UiBrushes {
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> canvas, sidebar, surface, border, div, inset, insetBorder;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> input, inputDisabled, inputBorder;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> ctrl, ctrlHover, segTrack, segActive, segActiveBd;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> toggleOff, toggleOffHover;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> primary, sec, muted, disabled;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> accent, accentHover, accentSoft, accentBd, accentTxt, onAccent;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> success, successSoft, successBd;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> warning, warningSoft, warningBd;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> danger, dangerSoft, dangerBd;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> lemmaBg, lemmaBd, lemmaTxt;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> scrollThumb;

    void init(ID2D1RenderTarget* rt, const UiPalette& pal);
    void reset();
};

// Reusable software Direct2D + GDI DIB surface for both opaque and layered windows.
class D2DSurface {
public:
    ~D2DSurface() { release(); }

    bool init(UiLang uiLang = UiLang::En);
    bool initMinimal(bool needDWrite = false);
    bool ensureRenderTarget();
    bool setUiLanguage(UiLang uiLang);
    bool ensureBackBuffer(int wPx, int hPx, bool allowOversize = false, bool preserveCapacity = false) {
        return dib_.ensure(wPx, hPx, allowOversize, preserveCapacity);
    }

    bool beginDraw(int wPx, int hPx, float dpiScale,
                   bool layeredGrayscale = false,
                   IDWriteRenderingParams* textParams = nullptr,
                   bool allowOversizeDib = false,
                   bool preserveCapacity = false);
    bool endDrawAndBlit(HDC targetDc, int wPx, int hPx);
    bool endDrawToLayeredWindow(HWND hwnd, POINT ptDst, BYTE constAlpha);
    bool presentLayeredAlphaOnly(HWND hwnd, BYTE constAlpha) const;
    const UiBrushes& brushes(const UiPalette& pal, bool dark);
    const UiBrushes& brushes(bool dark) { return brushes(getPalette(dark), dark); }

    void releaseBackBuffer() {
        dib_.release();
        boundDibGen_ = 0;
        boundDc_ = nullptr;
        boundW_ = 0;
        boundH_ = 0;
    }
    void releaseTargetOnly();
    void release();

    ID2D1Factory* factory() const { return d2dFactory_.Get(); }
    ID2D1DCRenderTarget* rt() const { return rt_.Get(); }
    IDWriteFactory* dwrite() const { return dwrite_.Get(); }
    const UiTextFormats& formats() const { return formats_; }
    const DibBuffer& backBuffer() const { return dib_; }

    float measureTextW(const std::wstring& text, TextStyle style, float maxW = 480.0f) const;
    float measureTextH(const std::wstring& text, TextStyle style, float maxW) const;
    float measureButtonW(const std::wstring& text, float minW = 76.0f, float padX = 16.0f) const;

private:
    Microsoft::WRL::ComPtr<ID2D1Factory> d2dFactory_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> rt_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_;
    UiTextFormats formats_;
    DibBuffer dib_;
    uint64_t boundDibGen_ = 0;
    HDC boundDc_ = nullptr;
    int boundW_ = 0;
    int boundH_ = 0;
    float boundDpiScale_ = 0.0f;
    bool fullFormats_ = false;
    UiBrushes cachedBrushes_;
    ID2D1RenderTarget* cachedBrushesRt_ = nullptr;
    bool cachedBrushesDark_ = true;
};

// Embedded multi-resolution HoverDict icon rendering (zero GDI/USER handle allocation).
void drawAppIcon(ID2D1RenderTarget* rt, const RectF& destRect, float dpiScale, float opacity = 1.0f);

// Shared WIC 32bpp BGRA PNG writer & premultiplied-DIB snapshot compositor.
bool saveBgraPng(const std::wstring& path, const uint8_t* bgra, int width, int height);
bool savePremulDibSnapshotPng(const DibBuffer& dib, const std::wstring& path,
                              uint32_t backdropRgb, float alphaScale = 1.0f,
                              int cropTop = 0, int cropH = -1);

// Shared Win32 & D2D utilities
void applyEllipsisTrimming(IDWriteFactory* dwrite, IDWriteTextFormat* fmt);
void applyEllipsisTrimming(IDWriteFactory* dwrite, IDWriteTextFormat* fmt, IDWriteTextLayout* layout);
float measureTextWidth(IDWriteFactory* dwrite, IDWriteTextFormat* tf, const std::wstring& text, float maxW = 480.0f);
Microsoft::WRL::ComPtr<ID2D1StrokeStyle> makeRoundStrokeStyle(ID2D1Factory* factory);
inline float dpiToScale(UINT dpi) {
    return std::max(1.0f, static_cast<float>(dpi ? dpi : 96u) / 96.0f);
}
UINT queryWindowDpi(HWND hwnd);
float queryWindowDpiScale(HWND hwnd);
void applyDpiChanged(HWND hwnd, WPARAM wParam, LPARAM lParam, float& dpiScale, bool& inDpiChange,
                     const std::function<void()>& onAfterResize = {});
void clampRectToMonitorWorkArea(int& x, int& y, int w, int h, HMONITOR hMon, int margin = 0);
HMONITOR monitorForCursor(bool primaryFallback = false);
POINT centerWindowOnMonitor(HMONITOR hMon, int wPx, int hPx);
void copyUtf8ToClipboard(HWND owner, const std::string& utf8);
Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> makeLinearGradientBrush(
    ID2D1RenderTarget* rt, D2D1_POINT_2F p0, D2D1_POINT_2F p1,
    const D2D1_GRADIENT_STOP* stops, uint32_t count);

// Reusable Win32 WNDPROC thunk binding GWLP_USERDATA + storing `self->*HwndMember` on WM_NCCREATE.
template <typename T, HWND T::*HwndMember, LRESULT (T::*Handler)(UINT, WPARAM, LPARAM)>
LRESULT CALLBACK windowThunk(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    T* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<T*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self) self->*HwndMember = hwnd;
    } else {
        self = reinterpret_cast<T*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? (self->*Handler)(msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace ui
} // namespace hoverdict
