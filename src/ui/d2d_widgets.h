#pragma once

#include "common/types.h"
#include "ui/design_system.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict {
namespace ui {

// Shared Win32 EDIT / file-dialog / formatting helpers
std::string getEditTextUtf8(HWND h);
void setEditTextUtf8(HWND h, const std::string& utf8);
std::string browseForFile(HWND owner, const wchar_t* filter, const wchar_t* title);
uint64_t getFileSize64Utf8(const std::string& pathUtf8);
std::wstring formatVramEst(float gb);
std::wstring formatSpeed(double bps);
std::wstring formatDownloadsCompact(uint64_t dl);
bool rectsOverlap(const RectF& a, const RectF& b);

// Shared DirectWrite typography cache indexed by (TextRole, TextWeight).
// Every role builds both Regular and Semibold variants from the same TextRoleSpec,
// guaranteeing identical family, size, wrapping, and line metrics across weights.
class UiTextFormats {
public:
    bool init(IDWriteFactory* dwrite, UiLang uiLang = UiLang::En);
    bool setUiLanguage(IDWriteFactory* dwrite, UiLang uiLang);
    void reset();

    IDWriteTextFormat* get(TextStyle style) const { return get(style.role, style.weight); }
    IDWriteTextFormat* get(TextRole role, TextWeight weight) const;

private:
    std::array<std::array<Microsoft::WRL::ComPtr<IDWriteTextFormat>, kTextWeightCount>, kTextRoleCount> formats_{};
    UiLang uiLang_ = UiLang::En;
    bool initialized_ = false;
};

// Reusable Direct2D + GDI double-buffered DIB render target surface
class D2DSurface {
public:
    ~D2DSurface() { release(); }

    bool init(UiLang uiLang = UiLang::En);
    bool setUiLanguage(UiLang uiLang);
    bool ensureBackBuffer(int wPx, int hPx);
    bool beginDraw(int wPx, int hPx, float dpiScale);
    // Returns false if D2DERR_RECREATE_TARGET triggered a reset
    bool endDrawAndBlit(HDC targetDc, int wPx, int hPx);
    void releaseBackBuffer();
    void releaseTargetOnly();
    void release();

    ID2D1Factory* factory() const { return d2dFactory_.Get(); }
    ID2D1DCRenderTarget* rt() const { return rt_.Get(); }
    IDWriteFactory* dwrite() const { return dwrite_.Get(); }
    const UiTextFormats& formats() const { return formats_; }

private:
    Microsoft::WRL::ComPtr<ID2D1Factory> d2dFactory_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> rt_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_;
    UiTextFormats formats_;

    HDC backDc_ = nullptr;
    HBITMAP backBmp_ = nullptr;
    HGDIOBJ backOldBmp_ = nullptr;
    int backW_ = 0;
    int backH_ = 0;
};

// Pre-created per-frame brush palette shared by all Settings tabs and modal dialogs
struct UiBrushes {
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> sidebar, surface, border, div, inset, insetBorder;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> input, inputDisabled, inputBorder;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> ctrl, ctrlHover, segTrack, segActive, segActiveBd;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> primary, sec, muted, disabled;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> accent, accentHover, accentSoft, accentBd, accentTxt, onAccent;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> success, successSoft, warning, warningSoft, danger, dangerSoft;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> lemmaBg, lemmaBd, lemmaTxt;

    void init(ID2D1RenderTarget* rt, const UiPalette& pal, bool dark);
};

// Segmented-button item layout descriptor
struct SegmentItem {
    RectF rect{};
    bool hovered = false;
};

// Stateless Direct2D widget painter used by SettingsWindow and all native modal dialogs
struct UiPainter {
    ID2D1RenderTarget* rt = nullptr;
    IDWriteFactory* dwrite = nullptr;
    const UiPalette& pal;
    const UiTextFormats& fmt;
    const UiBrushes& br;
    bool dark = true;

    float measureTextW(const std::wstring& text, TextStyle style, float maxW = 400.0f) const;
    float measureBadgeW(const std::wstring& text) const;

    void drawText(const std::wstring& s, TextStyle style, const D2D1_RECT_F& r, ID2D1Brush* b) const;
    void drawCentered(const std::wstring& s, TextStyle style, const RectF& r, ID2D1Brush* b) const;
    void drawVCentered(const std::wstring& s, TextStyle style, const RectF& r, ID2D1Brush* b,
                       DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) const;

    void drawCard(const RectF& r, bool accentHighlight = false, float radius = kRadiusCard) const;
    float drawPill(float x, float y, const std::wstring& text, ID2D1Brush* bg, ID2D1Brush* bd, ID2D1Brush* fg) const;
    void drawPrimaryBtn(const RectF& r, const std::wstring& text, bool hovered, bool enabled = true) const;
    void drawSecondaryBtn(const RectF& r, const std::wstring& text, bool hovered, bool enabled = true,
                          bool dangerHover = false, bool accentTint = false) const;
    void drawInputFrame(const RectF& r, HWND editHwnd, const wchar_t* label,
                        bool enabled = true, const wchar_t* suffix = nullptr) const;
    void drawToggle(const RectF& rowR, bool on, bool hovered, const wchar_t* title, const wchar_t* sub = nullptr) const;
    void drawPickerBox(const RectF& r, const wchar_t* label, const std::wstring& value,
                       const std::wstring& sub, bool open, bool hovered) const;
    void drawSegmented(const std::vector<SegmentItem>& items, int activeIdx,
                       const std::vector<std::wstring>& labels) const;
    void drawMeterDots(float x, float y, int filled, int total, ID2D1Brush* activeBr) const;
    void drawProgressBar(const RectF& r, float frac) const;
};

} // namespace ui
} // namespace hoverdict
