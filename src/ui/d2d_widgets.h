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
// Stores both IDWriteTextFormat and exact physical FontMetricsDip for sub-pixel
// optical vertical centering and baseline alignment across Latin and CJK fonts.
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

// Pre-created per-frame brush palette shared by all windows and modal dialogs
struct UiBrushes {
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> canvas, sidebar, surface, border, div, inset, insetBorder;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> input, inputDisabled, inputBorder;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> ctrl, ctrlHover, ctrlPressed, segTrack, segActive, segActiveBd;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> toggleOff, toggleOffHover;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> primary, sec, muted, disabled;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> accent, accentHover, accentPressed, accentSoft, accentBd, accentTxt, accentGlow, onAccent;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> success, successSoft, successBd;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> warning, warningSoft, warningBd;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> danger, dangerSoft, dangerBd;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> lemmaBg, lemmaBd, lemmaTxt;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> tagBg, tagBd, scrollThumb;

    void init(ID2D1RenderTarget* rt, const UiPalette& pal, bool dark);
};

// Segmented-button item layout descriptor
struct SegmentItem {
    RectF rect{};
    bool hovered = false;
};

// Stateless Direct2D widget painter with font-metric optical alignment and
// principled icon-derived Fluent 2 styling.
struct UiPainter {
    ID2D1RenderTarget* rt = nullptr;
    IDWriteFactory* dwrite = nullptr;
    const UiPalette& pal;
    const UiTextFormats& fmt;
    const UiBrushes& br;
    bool dark = true;

    float measureTextW(const std::wstring& text, TextStyle style, float maxW = 480.0f) const;
    float measureTextH(const std::wstring& text, TextStyle style, float maxW) const;
    float measureBadgeW(const std::wstring& text) const;
    float measureButtonW(const std::wstring& text, float minW = 76.0f, float padX = 16.0f) const;

    // Raw top-aligned text (for wrapped copy and explicit layout rects)
    void drawText(const std::wstring& s, TextStyle style, const D2D1_RECT_F& r, ID2D1Brush* b) const;
    void drawText(const std::wstring& s, TextStyle style, const RectF& r, ID2D1Brush* b) const {
        drawText(s, style, D2D1::RectF(r.left, r.top, r.right, r.bottom), b);
    }

    // Optically centered text (uses true cap-height center for single-line roles,
    // full measured block center for wrapped roles).
    void drawCentered(const std::wstring& s, TextStyle style, const RectF& r, ID2D1Brush* b) const;
    void drawVCentered(const std::wstring& s, TextStyle style, const RectF& r, ID2D1Brush* b,
                       DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) const;

    // Places single-line text so its exact typographic baseline lands on `baselineY`.
    void drawAtBaseline(const std::wstring& s, TextStyle style, float x, float baselineY,
                        float maxW, ID2D1Brush* b,
                        DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) const;

    // Draws the real multi-resolution app icon + title (+ optional baseline-aligned subtitle) in a custom title bar.
    void drawHeaderBrand(const RectF& titleBarRect,
                         const std::wstring& title,
                         const std::wstring& subtitle,
                         float dpiScale,
                         bool windowActive,
                         float leftPad = kSpaceLG) const;

    // Quiet, disciplined section label (neutral muted by default, never loud purple)
    void drawSectionLabel(const RectF& r, const std::wstring& text, bool accentTint = false) const;

    void drawCard(const RectF& r, bool accentHighlight = false, float radius = kRadiusCard) const;
    float drawPill(float x, float y, const std::wstring& text, ID2D1Brush* bg, ID2D1Brush* bd, ID2D1Brush* fg,
                   float height = kBadgeH) const;
    float drawPillCenteredY(float x, float midY, const std::wstring& text, ID2D1Brush* bg, ID2D1Brush* bd, ID2D1Brush* fg,
                            float height = kBadgeH) const;

    void drawPrimaryBtn(const RectF& r, const std::wstring& text, bool hovered, bool enabled = true) const;
    void drawSecondaryBtn(const RectF& r, const std::wstring& text, bool hovered, bool enabled = true,
                          bool dangerHover = false, bool accentTint = false) const;

    void drawLabeledInput(const LabeledField& field, HWND editHwnd, const wchar_t* label,
                          bool enabled = true, const wchar_t* suffix = nullptr) const;
    void drawInputFrame(const RectF& r, HWND editHwnd, const wchar_t* label,
                        bool enabled = true, const wchar_t* suffix = nullptr) const;

    void drawToggle(const RectF& rowR, bool on, bool hovered, const wchar_t* title, const wchar_t* sub = nullptr) const;

    void drawLabeledPicker(const LabeledField& field, const wchar_t* label, const std::wstring& value,
                           const std::wstring& sub, bool open, bool hovered) const;
    void drawPickerBox(const RectF& r, const wchar_t* label, const std::wstring& value,
                       const std::wstring& sub, bool open, bool hovered) const;

    void drawSegmented(const std::vector<SegmentItem>& items, int activeIdx,
                       const std::vector<std::wstring>& labels) const;
    void drawMeterDots(float x, float y, int filled, int total, ID2D1Brush* activeBr) const;
    void drawProgressBar(const RectF& r, float frac) const;
    void drawScrollbar(const RectF& viewportRect, float scrollY, float maxScrollY, float contentH) const;
};

} // namespace ui
} // namespace hoverdict
