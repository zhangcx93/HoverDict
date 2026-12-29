#pragma once

#include "common/i18n.h"
#include "common/types.h"
#include "ui/layout.h"
#include "ui/theme_tokens.h"
#include "ui/typography.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>

namespace hoverdict {
namespace ui {

inline D2D1_COLOR_F rgba(uint8_t r, uint8_t g, uint8_t b, float a = 1.0f) {
    return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, a);
}

inline D2D1_COLOR_F withAlpha(const D2D1_COLOR_F& c, float a) {
    return D2D1::ColorF(c.r, c.g, c.b, c.a * a);
}

struct UiPalette {
    // Canvases & architectural surfaces (derived directly from HoverDict icon)
    D2D1_COLOR_F canvasBg;
    COLORREF canvasBgRef;
    COLORREF windowBorderRef;
    D2D1_COLOR_F sidebarBg;
    D2D1_COLOR_F surface;
    D2D1_COLOR_F popupBg;
    D2D1_COLOR_F surfaceBorder;
    D2D1_COLOR_F popupBorder;
    D2D1_COLOR_F topSpecular;
    D2D1_COLOR_F divider;

    // Inset / recessed containers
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
    D2D1_COLOR_F toggleOffBg;
    D2D1_COLOR_F toggleOffHoverBg;
    D2D1_COLOR_F captionHoverBg;
    D2D1_COLOR_F captionPressBg;
    D2D1_COLOR_F segTrackBg;
    D2D1_COLOR_F segActiveBg;
    D2D1_COLOR_F segActiveBorder;

    // Typography
    D2D1_COLOR_F textPrimary;
    D2D1_COLOR_F textSecondary;
    D2D1_COLOR_F textMuted;
    D2D1_COLOR_F textDisabled;

    // Brand accent
    D2D1_COLOR_F accent;
    D2D1_COLOR_F accentHover;
    D2D1_COLOR_F accentSoft;
    D2D1_COLOR_F accentBorder;
    D2D1_COLOR_F accentText;
    D2D1_COLOR_F accentGlow;
    D2D1_COLOR_F onAccent;

    // Semantic status
    D2D1_COLOR_F success;
    D2D1_COLOR_F successSoft;
    D2D1_COLOR_F successBorder;
    D2D1_COLOR_F warning;
    D2D1_COLOR_F warningSoft;
    D2D1_COLOR_F warningBorder;
    D2D1_COLOR_F danger;
    D2D1_COLOR_F dangerSoft;
    D2D1_COLOR_F dangerBorder;

    // Editorial word highlight (default selected word)
    D2D1_COLOR_F hlBg;
    D2D1_COLOR_F hlUnderline;
    D2D1_COLOR_F hlText;

    // Interactive hover word-pair highlight (warm amber/gold, distinct from primary highlight)
    D2D1_COLOR_F hlHoverBg;
    D2D1_COLOR_F hlHoverUnderline;
    D2D1_COLOR_F hlHoverText;

    // Subtle context-matched dictionary sense highlight (cool sapphire wash + left margin indicator)
    D2D1_COLOR_F senseMatchBg;
    D2D1_COLOR_F senseMatchBar;

    // Lemma chip & tag pill
    D2D1_COLOR_F lemmaBg;
    D2D1_COLOR_F lemmaBorder;
    D2D1_COLOR_F lemmaText;
    D2D1_COLOR_F tagBg;
    D2D1_COLOR_F tagBorder;

    // Scrollbar & ambient shadow
    D2D1_COLOR_F scrollThumb;
    D2D1_COLOR_F shadowColor;
};

struct FontMetricsDip {
    float fontSize = 12.5f;
    float ascent = 10.5f;
    float descent = 2.8f;
    float capHeight = 8.8f;
    float xHeight = 6.4f;
    float lineHeight = 16.0f;
    float baseline = 11.5f;
    float opticalMidOffset = 7.1f;
};

// Single sanctioned factory for GDI-backed Direct2D UI render targets (software-only).
bool createUiDCRenderTarget(ID2D1Factory* factory,
                            Microsoft::WRL::ComPtr<ID2D1DCRenderTarget>& out);

UiPalette getPalette(bool dark);
void applyWindowTheme(HWND hwnd, bool dark);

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
const wchar_t* preferredEditFontForUiLang(UiLang uiLang);
ResolvedFontFamilies resolveFontFamilies(IDWriteFactory* dwrite, UiLang uiLang = UiLang::En);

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

std::wstring formatNumberWithCommas(size_t value);

} // namespace ui
} // namespace hoverdict
