#include "ui/win/design_system.h"

#include <dwmapi.h>
#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <mutex>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace hoverdict {
namespace ui {

namespace {

constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
constexpr DWORD kDwmwaBorderColor = 34;
constexpr DWORD kDwmwaCaptionColor = 35;

bool hasFontFamily(IDWriteFontCollection* coll, const wchar_t* name) {
    if (!coll || !name) return false;
    UINT32 idx = 0;
    BOOL exists = FALSE;
    return SUCCEEDED(coll->FindFamilyName(name, &idx, &exists)) && exists != FALSE;
}

bool hasFontFamily(IDWriteFactory* dwrite, const wchar_t* name) {
    if (!dwrite || !name) return false;
    ComPtr<IDWriteFontCollection> coll;
    return SUCCEEDED(dwrite->GetSystemFontCollection(&coll)) && coll && hasFontFamily(coll.Get(), name);
}

std::wstring pickCjkFontFamily(IDWriteFactory* dwrite, UiLang uiLang) {
    ComPtr<IDWriteFontCollection> coll;
    if (dwrite) dwrite->GetSystemFontCollection(&coll);
    auto pickFirst = [&](std::initializer_list<const wchar_t*> names) -> std::wstring {
        for (const wchar_t* n : names) if (hasFontFamily(coll.Get(), n)) return n;
        return L"Microsoft YaHei UI";
    };
    switch (uiLang) {
        case UiLang::ZhHant: return pickFirst({ L"Microsoft JhengHei UI", L"Microsoft JhengHei", L"Microsoft YaHei UI", L"Microsoft YaHei" });
        case UiLang::Ja:     return pickFirst({ L"Yu Gothic UI", L"Meiryo UI", L"Yu Gothic", L"Microsoft YaHei UI" });
        case UiLang::Ko:     return pickFirst({ L"Malgun Gothic", L"Microsoft YaHei UI" });
        default:             return pickFirst({ L"Microsoft YaHei UI", L"Microsoft YaHei" });
    }
}

} // namespace

UiPalette getPalette(bool dark) {
    const ThemePalette t = getThemePalette(dark);
    auto toD2d = [](const RgbaColor& c) -> D2D1_COLOR_F { return D2D1::ColorF(c.r, c.g, c.b, c.a); };
    auto toRef = [](const RgbaColor& c) -> COLORREF { return RGB(c.r8(), c.g8(), c.b8()); };

    UiPalette p{};
    p.canvasBg          = toD2d(t.canvasBg);
    p.canvasBgRef       = toRef(t.canvasBg);
    p.windowBorderRef   = toRef(t.windowBorder);
    p.sidebarBg         = toD2d(t.sidebarBg);
    p.surface           = toD2d(t.surface);
    p.popupBg           = toD2d(t.popupBg);
    p.surfaceBorder     = toD2d(t.surfaceBorder);
    p.popupBorder       = toD2d(t.popupBorder);
    p.topSpecular       = toD2d(t.topSpecular);
    p.divider           = toD2d(t.divider);
    p.insetBg           = toD2d(t.insetBg);
    p.insetBorder       = toD2d(t.insetBorder);
    p.inputBg           = toD2d(t.inputBg);
    p.inputBgDisabled   = toD2d(t.inputBgDisabled);
    p.inputBgRef        = toRef(t.inputBg);
    p.inputBgDisabledRef= toRef(t.inputBgDisabled);
    p.inputFgRef        = toRef(t.inputFg);
    p.inputFgDisabledRef= toRef(t.inputFgDisabled);
    p.inputBorder       = toD2d(t.inputBorder);
    p.controlBg         = toD2d(t.controlBg);
    p.controlHover      = toD2d(t.controlHover);
    p.toggleOffBg       = toD2d(t.toggleOffBg);
    p.toggleOffHoverBg  = toD2d(t.toggleOffHoverBg);
    p.captionHoverBg    = toD2d(t.captionHoverBg);
    p.captionPressBg    = toD2d(t.captionPressBg);
    p.segTrackBg        = toD2d(t.segTrackBg);
    p.segActiveBg       = toD2d(t.segActiveBg);
    p.segActiveBorder   = toD2d(t.segActiveBorder);
    p.textPrimary       = toD2d(t.textPrimary);
    p.textSecondary     = toD2d(t.textSecondary);
    p.textMuted         = toD2d(t.textMuted);
    p.textDisabled      = toD2d(t.textDisabled);
    p.accent            = toD2d(t.accent);
    p.accentHover       = toD2d(t.accentHover);
    p.accentSoft        = toD2d(t.accentSoft);
    p.accentBorder      = toD2d(t.accentBorder);
    p.accentText        = toD2d(t.accentText);
    p.accentGlow        = toD2d(t.accentGlow);
    p.onAccent          = toD2d(t.onAccent);
    p.success           = toD2d(t.success);
    p.successSoft       = toD2d(t.successSoft);
    p.successBorder     = toD2d(t.successBorder);
    p.warning           = toD2d(t.warning);
    p.warningSoft       = toD2d(t.warningSoft);
    p.warningBorder     = toD2d(t.warningBorder);
    p.danger            = toD2d(t.danger);
    p.dangerSoft        = toD2d(t.dangerSoft);
    p.dangerBorder      = toD2d(t.dangerBorder);
    p.hlBg              = toD2d(t.hlBg);
    p.hlUnderline       = toD2d(t.hlUnderline);
    p.hlText            = toD2d(t.hlText);
    p.hlHoverBg         = toD2d(t.hlHoverBg);
    p.hlHoverUnderline  = toD2d(t.hlHoverUnderline);
    p.hlHoverText       = toD2d(t.hlHoverText);
    p.senseMatchBg      = toD2d(t.senseMatchBg);
    p.senseMatchBar     = toD2d(t.senseMatchBar);
    p.lemmaBg           = toD2d(t.lemmaBg);
    p.lemmaBorder       = toD2d(t.lemmaBorder);
    p.lemmaText         = toD2d(t.lemmaText);
    p.tagBg             = toD2d(t.tagBg);
    p.tagBorder         = toD2d(t.tagBorder);
    p.scrollThumb       = toD2d(t.scrollThumb);
    p.shadowColor       = toD2d(t.shadowColor);
    return p;
}

bool createUiDCRenderTarget(ID2D1Factory* factory, ComPtr<ID2D1DCRenderTarget>& out) {
    out.Reset();
    if (!factory) return false;
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    return SUCCEEDED(factory->CreateDCRenderTarget(&props, &out)) && out != nullptr;
}

void applyWindowTheme(HWND hwnd, bool dark) {
    if (!hwnd) return;
    BOOL useDark = dark ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkMode, &useDark, sizeof(useDark));
    const UiPalette pal = getPalette(dark);
    COLORREF captionCol = pal.canvasBgRef, borderCol = pal.windowBorderRef;
    DwmSetWindowAttribute(hwnd, kDwmwaCaptionColor, &captionCol, sizeof(captionCol));
    DwmSetWindowAttribute(hwnd, kDwmwaBorderColor, &borderCol, sizeof(borderCol));
}

std::wstring pickLatinFontFamily(IDWriteFactory* dwrite, bool display) {
    if (display && hasFontFamily(dwrite, L"Segoe UI Variable Display")) return L"Segoe UI Variable Display";
    if (hasFontFamily(dwrite, L"Segoe UI Variable Text")) return L"Segoe UI Variable Text";
    return L"Segoe UI";
}

const wchar_t* preferredEditFontForUiLang(UiLang uiLang) {
    switch (uiLang) {
        case UiLang::ZhHans: return L"Microsoft YaHei UI";
        case UiLang::ZhHant: return L"Microsoft JhengHei UI";
        case UiLang::Ja:     return L"Yu Gothic UI";
        case UiLang::Ko:     return L"Malgun Gothic";
        default:             return L"Segoe UI";
    }
}

const wchar_t* ResolvedFontFamilies::familyFor(FontSlot slot) const {
    if (slot == FontSlot::Display) return display.c_str();
    if (slot == FontSlot::Cjk) return cjk.c_str();
    return ui.c_str();
}

const wchar_t* ResolvedFontFamilies::localeFor(FontSlot slot) const {
    return (slot == FontSlot::Cjk) ? cjkLocale.c_str() : uiLocale.c_str();
}

ResolvedFontFamilies resolveFontFamilies(IDWriteFactory* dwrite, UiLang uiLang) {
    ResolvedFontFamilies f;
    ComPtr<IDWriteFontCollection> coll;
    if (dwrite) dwrite->GetSystemFontCollection(&coll);

    const bool cjkPrimary = (uiLang == UiLang::ZhHans || uiLang == UiLang::ZhHant ||
                             uiLang == UiLang::Ja || uiLang == UiLang::Ko);
    f.isCjkPrimary = cjkPrimary;
    f.uiLocale = preferredLocaleForUiLang(uiLang);
    f.cjk = pickCjkFontFamily(dwrite, cjkPrimary ? uiLang : UiLang::ZhHans);
    f.cjkLocale = cjkPrimary ? f.uiLocale : L"zh-cn";

    if (cjkPrimary) {
        f.display = f.ui = f.cjk;
    } else if (uiLang == UiLang::Ar) {
        f.display = f.ui = hasFontFamily(coll.Get(), L"Segoe UI") ? L"Segoe UI" : L"Segoe UI Variable Text";
    } else {
        const bool hasVarText = hasFontFamily(coll.Get(), L"Segoe UI Variable Text");
        f.display = hasFontFamily(coll.Get(), L"Segoe UI Variable Display")
            ? L"Segoe UI Variable Display" : (hasVarText ? L"Segoe UI Variable Text" : L"Segoe UI");
        f.ui = hasVarText ? L"Segoe UI Variable Text" : L"Segoe UI";
    }
    return f;
}

FontMetricsDip queryFontMetricsDip(IDWriteFactory* dwrite,
                                   const wchar_t* family,
                                   DWRITE_FONT_WEIGHT weight,
                                   float fontSize,
                                   float lineSpacingDip) {
    struct CachedMetricsEntry {
        std::wstring family;
        DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL;
        float fontSize = 0.0f;
        float lineSpacingDip = 0.0f;
        FontMetricsDip metrics{};
    };
    static std::mutex sMetricsMu;
    static std::vector<CachedMetricsEntry> sMetricsCache;
    if (dwrite && family && family[0]) {
        std::lock_guard<std::mutex> lk(sMetricsMu);
        for (const auto& e : sMetricsCache) {
            if (e.weight == weight &&
                std::fabs(e.fontSize - fontSize) < 0.001f &&
                std::fabs(e.lineSpacingDip - lineSpacingDip) < 0.001f &&
                e.family == family) {
                return e.metrics;
            }
        }
    }

    FontMetricsDip out{};
    out.fontSize = fontSize;
    out.ascent = fontSize * 0.85f;
    out.descent = fontSize * 0.22f;
    out.capHeight = fontSize * 0.70f;
    out.xHeight = fontSize * 0.52f;

    if (dwrite && family) {
        ComPtr<IDWriteFontCollection> coll;
        UINT32 idx = 0;
        BOOL exists = FALSE;
        ComPtr<IDWriteFontFamily> fam;
        ComPtr<IDWriteFont> font;
        if (SUCCEEDED(dwrite->GetSystemFontCollection(&coll)) && coll &&
            SUCCEEDED(coll->FindFamilyName(family, &idx, &exists)) && exists &&
            SUCCEEDED(coll->GetFontFamily(idx, &fam)) && fam &&
            SUCCEEDED(fam->GetFirstMatchingFont(weight, DWRITE_FONT_STRETCH_NORMAL,
                                                DWRITE_FONT_STYLE_NORMAL, &font)) && font) {
            DWRITE_FONT_METRICS fm{};
            font->GetMetrics(&fm);
            if (fm.designUnitsPerEm > 0) {
                float sc = fontSize / static_cast<float>(fm.designUnitsPerEm);
                out.ascent = fm.ascent * sc;
                out.descent = fm.descent * sc;
                out.capHeight = (fm.capHeight > 0) ? (fm.capHeight * sc) : (fontSize * 0.70f);
                out.xHeight = (fm.xHeight > 0) ? (fm.xHeight * sc) : (out.capHeight * 0.74f);
            }
        }
    }

    float naturalH = out.ascent + out.descent;
    if (lineSpacingDip > 0.0f) {
        out.lineHeight = lineSpacingDip;
        out.baseline = out.ascent + std::max(0.0f, (lineSpacingDip - naturalH) * 0.5f);
    } else {
        out.lineHeight = naturalH;
        out.baseline = out.ascent;
    }
    out.opticalMidOffset = out.baseline - out.capHeight * 0.5f;
    if (dwrite && family && family[0]) {
        std::lock_guard<std::mutex> lk(sMetricsMu);
        if (sMetricsCache.size() >= 24) sMetricsCache.erase(sMetricsCache.begin());
        sMetricsCache.push_back({ family, weight, fontSize, lineSpacingDip, out });
    }
    return out;
}

bool createTextFormat(IDWriteFactory* dwrite,
                      const wchar_t* family,
                      const wchar_t* locale,
                      DWRITE_FONT_WEIGHT weight,
                      float fontSize,
                      bool wrap,
                      float lineSpacingDip,
                      ComPtr<IDWriteTextFormat>& out) {
    out.Reset();
    if (!dwrite) return false;
    if (FAILED(dwrite->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                        DWRITE_FONT_STRETCH_NORMAL, fontSize,
                                        locale ? locale : L"en-us", &out)) || !out) {
        return false;
    }
    out->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    if (lineSpacingDip > 0.0f) {
        float baseline = queryFontMetricsDip(dwrite, family, weight, fontSize, lineSpacingDip).baseline;
        out->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, lineSpacingDip, baseline);
    }
    return true;
}

bool createTextFormatForRole(IDWriteFactory* dwrite,
                             const ResolvedFontFamilies& families,
                             const TextRoleSpec& spec,
                             TextWeight weight,
                             ComPtr<IDWriteTextFormat>& out,
                             FontMetricsDip* outMetrics) {
    float fontSize = spec.sizeDip, lineSpacing = spec.lineSpacingDip;
    if (families.isCjkPrimary) {
        if (spec.role == TextRole::Section) fontSize = 11.5f;
        else if (spec.role == TextRole::Caption || spec.role == TextRole::CaptionWrap) {
            fontSize = 12.0f;
            if (lineSpacing > 0.0f) lineSpacing = 17.5f;
        } else if (spec.role == TextRole::Subtitle) {
            fontSize = 12.5f;
        } else if (spec.role == TextRole::Body || spec.role == TextRole::BodyWrap) {
            fontSize = 13.0f;
            if (lineSpacing > 0.0f) lineSpacing = 19.0f;
        }
    }
    const wchar_t* fam = families.familyFor(spec.font);
    const DWRITE_FONT_WEIGHT dw = (weight == TextWeight::Semibold) ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
    if (outMetrics) *outMetrics = queryFontMetricsDip(dwrite, fam, dw, fontSize, lineSpacing);
    return createTextFormat(dwrite, fam, families.localeFor(spec.font), dw, fontSize, spec.wrap, lineSpacing, out);
}

std::wstring formatNumberWithCommas(size_t value) {
    std::wstring s = std::to_wstring(value);
    if (s.size() <= 3) return s;
    std::wstring out;
    out.reserve(s.size() + s.size() / 3);
    size_t rem = s.size() % 3;
    for (size_t i = 0; i < s.size(); ++i) {
        if (i > 0 && ((i - rem) % 3 == 0)) out.push_back(L',');
        out.push_back(s[i]);
    }
    return out;
}

} // namespace ui
} // namespace hoverdict
