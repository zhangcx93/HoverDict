#pragma once

#include "common/i18n.h"
#include "common/types.h"
#include "ui/layout.h"
#include "ui/typography.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict {

namespace ui {

inline D2D1_COLOR_F rgba(uint8_t r, uint8_t g, uint8_t b, float a = 1.0f) {
    return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, a);
}

inline D2D1_COLOR_F withAlpha(const D2D1_COLOR_F& c, float a) {
    return D2D1::ColorF(c.r, c.g, c.b, c.a * a);
}

struct PosStyle {
    D2D1_COLOR_F bg;
    D2D1_COLOR_F border;
    D2D1_COLOR_F fg;
};

struct UiPalette {
    // Canvases & architectural surfaces (derived directly from HoverDict icon)
    D2D1_COLOR_F canvasBg;       // Main/Settings window canvas (#F8FAFD / #111926)
    COLORREF canvasBgRef;
    COLORREF windowBorderRef;    // DWM border color matching hairline border
    D2D1_COLOR_F sidebarBg;      // Navigation rail surface (#F1F6FC / #0D141F)
    D2D1_COLOR_F surface;        // Elevated cards (#FFFFFF / #182232)
    D2D1_COLOR_F popupBg;        // Layered floating card surface
    D2D1_COLOR_F surfaceBorder;  // Hairline card border (#DCE7F5 / #263549)
    D2D1_COLOR_F popupBorder;    // Crisp floating card edge
    D2D1_COLOR_F topSpecular;    // Subtle top specular highlight
    D2D1_COLOR_F divider;        // Subtle 1px structural separator

    // Inset / recessed containers (sentence card, dictionary list) (#EEF5FC / #1E2B3E)
    D2D1_COLOR_F insetBg;
    D2D1_COLOR_F insetBorder;

    // Inputs & interactive controls
    D2D1_COLOR_F inputBg;
    D2D1_COLOR_F inputBgDisabled;
    COLORREF inputBgRef;
    COLORREF inputBgDisabledRef;
    COLORREF inputFgRef;
    COLORREF inputFgDisabledRef;
    D2D1_COLOR_F inputBorder;
    D2D1_COLOR_F controlBg;
    D2D1_COLOR_F controlHover;
    D2D1_COLOR_F controlPressed;
    D2D1_COLOR_F toggleOffBg;
    D2D1_COLOR_F toggleOffHoverBg;
    D2D1_COLOR_F captionHoverBg;
    D2D1_COLOR_F captionPressBg;
    D2D1_COLOR_F segTrackBg;
    D2D1_COLOR_F segActiveBg;
    D2D1_COLOR_F segActiveBorder;

    // Typography (#13263E / #F1F5FA anchored)
    D2D1_COLOR_F textPrimary;
    D2D1_COLOR_F textSecondary;
    D2D1_COLOR_F textMuted;
    D2D1_COLOR_F textDisabled;

    // Brand accent (Icon Fluent Cobalt #1A5FE2 / #338FFF + Cyan glow #47E6FF)
    D2D1_COLOR_F accent;
    D2D1_COLOR_F accentHover;
    D2D1_COLOR_F accentPressed;
    D2D1_COLOR_F accentSoft;
    D2D1_COLOR_F accentBorder;
    D2D1_COLOR_F accentText;
    D2D1_COLOR_F accentGlow;
    D2D1_COLOR_F onAccent;

    // Restrained semantic status
    D2D1_COLOR_F success;
    D2D1_COLOR_F successSoft;
    D2D1_COLOR_F successBorder;
    D2D1_COLOR_F warning;
    D2D1_COLOR_F warningSoft;
    D2D1_COLOR_F warningBorder;
    D2D1_COLOR_F danger;
    D2D1_COLOR_F dangerSoft;
    D2D1_COLOR_F dangerBorder;

    // Icon-derived word highlight (#CEEBFB + #0F3A68 light; rgba(71,230,255,0.16) + #47E6FF dark)
    D2D1_COLOR_F hlBg;
    D2D1_COLOR_F hlUnderline;
    D2D1_COLOR_F hlText;

    // Lemma chip (harmonized cobalt-sky tint)
    D2D1_COLOR_F lemmaBg;
    D2D1_COLOR_F lemmaBorder;
    D2D1_COLOR_F lemmaText;

    // Tag pill
    D2D1_COLOR_F tagBg;
    D2D1_COLOR_F tagBorder;

    // Scrollbar & ambient navy-tinted shadow
    D2D1_COLOR_F scrollThumb;
    D2D1_COLOR_F shadowColor;
};

struct HighlightRange16 {
    uint32_t start = 0;
    uint32_t length = 0;
};

// Cached physical font metrics (DIP) for exact cap-height optical centering and baseline alignment.
struct FontMetricsDip {
    float fontSize = 12.5f;
    float ascent = 10.5f;
    float descent = 2.8f;
    float capHeight = 8.8f;
    float xHeight = 6.4f;
    float lineHeight = 16.0f;
    float baseline = 11.5f;
    // Distance from layout top to the visual vertical center of uppercase / CJK glyphs.
    float opticalMidOffset = 7.1f;
};

// Single sanctioned factory for GDI-backed Direct2D UI render targets.
// Always uses D2D1_RENDER_TARGET_TYPE_SOFTWARE so UI windows never spin up a hardware
// D3D/DXGI device on the UI thread (avoiding 200-650ms UI/DWM freezes during Vulkan load).
bool createUiDCRenderTarget(ID2D1Factory* factory,
                            Microsoft::WRL::ComPtr<ID2D1DCRenderTarget>& out);

// Theme resolution & seamless Win10/11 titlebar styling
bool resolveDarkTheme(const std::string& themePref);
UiPalette getPalette(bool dark);
PosStyle getPosStyle(const std::string& pos, bool dark);
void applyWindowTheme(HWND hwnd, bool dark);

// Draws the multi-resolution embedded HoverDict icon (IDI_APP_ICON) into `destRect`
// using the exact optical-size PNG frame for `dpiScale` (smooth <=40px, pixel-crisp >=48px),
// with zero GDI/USER handle allocation on paint.
void drawAppIcon(ID2D1RenderTarget* rt,
                 const RectF& destRect,
                 float dpiScale,
                 float opacity = 1.0f);

// Typography helpers: resolve best installed Windows 11/10 font family & query exact metrics
struct ResolvedFontFamilies {
    std::wstring display;
    std::wstring ui;
    std::wstring cjk;
    std::wstring uiLocale = L"en-us";
    std::wstring cjkLocale = L"zh-cn";
    bool isCjkPrimary = false;

    const wchar_t* familyFor(FontSlot slot) const;
    const wchar_t* localeFor(FontSlot slot) const;
};

std::wstring pickLatinFontFamily(IDWriteFactory* dwrite, bool display);
std::wstring pickCjkFontFamily(IDWriteFactory* dwrite, UiLang uiLang = UiLang::ZhHans);
const wchar_t* preferredEditFontForUiLang(UiLang uiLang);
ResolvedFontFamilies resolveFontFamilies(IDWriteFactory* dwrite, UiLang uiLang = UiLang::En);
DWRITE_FONT_WEIGHT toDWriteWeight(TextWeight weight);

FontMetricsDip queryFontMetricsDip(IDWriteFactory* dwrite,
                                   const wchar_t* family,
                                   DWRITE_FONT_WEIGHT weight,
                                   float fontSize,
                                   float lineSpacingDip = 0.0f);

bool createTextFormat(IDWriteFactory* dwrite,
                      const wchar_t* family,
                      const wchar_t* locale,
                      DWRITE_FONT_WEIGHT weight,
                      float fontSize,
                      bool wrap,
                      float lineSpacingDip,
                      Microsoft::WRL::ComPtr<IDWriteTextFormat>& out);

bool createTextFormatForRole(IDWriteFactory* dwrite,
                             const ResolvedFontFamilies& families,
                             const TextRoleSpec& spec,
                             TextWeight weight,
                             Microsoft::WRL::ComPtr<IDWriteTextFormat>& out,
                             FontMetricsDip* outMetrics = nullptr);

// Returns exact optically centered uniform baseline for (family, weight, fontSize, lineSpacingDip)
float computeCenteredBaseline(IDWriteFactory* dwrite,
                              const wchar_t* family,
                              DWRITE_FONT_WEIGHT weight,
                              float fontSize,
                              float lineSpacingDip);

// Build clean UTF-16 highlight ranges, guaranteeing no leading/trailing whitespace is ever highlighted
std::vector<HighlightRange16> buildCleanHighlightRanges16(const std::string& utf8Text,
                                                          const std::vector<TextSpan>& utf8Spans);

// Draws a crisp POS (词性) pill optically centered against line 0 of `defLayout`
void drawAlignedPosBadge(ID2D1RenderTarget* rt,
                         const std::string& pos,
                         IDWriteTextLayout* posLayout,
                         float posFontSize,
                         IDWriteTextLayout* defLayout,
                         float defFontSize,
                         float x,
                         float defY,
                         float pillW,
                         float pillH,
                         bool dark,
                         float alpha = 1.0f);

// Draws designer-grade editorial highlights (tight glyph bounds, zero space bleed, icon-matched sky/cyan fill + bottom accent bar)
void drawEditorialHighlights(ID2D1RenderTarget* rt,
                             IDWriteTextLayout* layout,
                             float originX,
                             float originY,
                             const std::vector<HighlightRange16>& ranges,
                             const UiPalette& pal,
                             float fontSize,
                             bool isCjk,
                             float alpha = 1.0f);

// Shared vector speaker icon with hover pill and optional active wave pulse
void drawSpeakerGlyph(ID2D1Factory* factory,
                      ID2D1RenderTarget* rt,
                      const RectF& btnRect,
                      bool hovered,
                      bool pulsing,
                      float pulsePhase,
                      const UiPalette& pal);

// Measures and renders a clickable lemma/return pill ("[← word]" or "[↩ word]") using a crisp
// Direct2D vector arrow and physical font-metric optical alignment (zero font-glyph misalignment).
float measureLemmaChipWidth(IDWriteTextLayout* wordLayout);
void drawLemmaChip(ID2D1Factory* factory,
                   ID2D1RenderTarget* rt,
                   IDWriteFactory* dwrite,
                   const RectF& chipRect,
                   IDWriteTextLayout* wordLayout,
                   const std::wstring& wordText,
                   bool isReturnArrow,
                   bool hovered,
                   const UiPalette& pal,
                   bool dark,
                   float alpha = 1.0f);

// Formats integers cleanly with comma separators (e.g., 770611 -> "770,611")
std::wstring formatNumberWithCommas(size_t value);

} // namespace ui

} // namespace hoverdict
