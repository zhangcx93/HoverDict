#include "ui/design_system.h"

#include <dwmapi.h>
#include <algorithm>
#include <initializer_list>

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

bool resolveDarkTheme(const std::string& themePref) {
    if (themePref == "dark") return true;
    if (themePref == "light") return false;
    DWORD val = 0, sz = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS) {
        return val == 0;
    }
    return true;
}

UiPalette getPalette(bool dark) {
    UiPalette p{};
    if (dark) {
        p.canvasBg          = rgba(17, 25, 38);
        p.canvasBgRef       = RGB(17, 25, 38);
        p.windowBorderRef   = RGB(38, 53, 73);
        p.sidebarBg         = rgba(13, 20, 31);
        p.surface           = rgba(24, 34, 50);
        p.popupBg           = rgba(24, 34, 50, 0.985f);
        p.surfaceBorder     = rgba(38, 53, 73);
        p.popupBorder       = rgba(47, 66, 92);
        p.topSpecular       = rgba(117, 184, 255, 0.16f);
        p.divider           = rgba(33, 47, 67);
        p.insetBg           = rgba(30, 43, 62);
        p.insetBorder       = rgba(42, 59, 83);
        p.inputBg           = rgba(19, 28, 42);
        p.inputBgDisabled   = rgba(21, 31, 46);
        p.inputBgRef        = RGB(19, 28, 42);
        p.inputBgDisabledRef= RGB(21, 31, 46);
        p.inputFgRef        = RGB(241, 245, 250);
        p.inputFgDisabledRef= RGB(76, 96, 121);
        p.inputBorder       = rgba(44, 62, 86);
        p.controlBg         = rgba(241, 245, 250, 0.052f);
        p.controlHover      = rgba(241, 245, 250, 0.095f);
        p.toggleOffBg       = rgba(241, 245, 250, 0.09f);
        p.toggleOffHoverBg  = rgba(241, 245, 250, 0.14f);
        p.captionHoverBg    = rgba(241, 245, 250, 0.075f);
        p.captionPressBg    = rgba(241, 245, 250, 0.125f);
        p.segTrackBg        = rgba(15, 22, 34);
        p.segActiveBg       = rgba(34, 49, 71);
        p.segActiveBorder   = rgba(49, 69, 99);
        p.textPrimary       = rgba(241, 245, 250);
        p.textSecondary     = rgba(186, 200, 218);
        p.textMuted         = rgba(125, 147, 174);
        p.textDisabled      = rgba(76, 96, 121);
        p.accent            = rgba(34, 108, 232);
        p.accentHover       = rgba(51, 143, 255);
        p.accentSoft        = rgba(51, 143, 255, 0.13f);
        p.accentBorder      = rgba(51, 143, 255, 0.34f);
        p.accentText        = rgba(102, 173, 255);
        p.accentGlow        = rgba(71, 230, 255);
        p.onAccent          = rgba(255, 255, 255);
        p.success           = rgba(52, 211, 153);
        p.successSoft       = rgba(52, 211, 153, 0.11f);
        p.successBorder     = rgba(52, 211, 153, 0.28f);
        p.warning           = rgba(251, 191, 36);
        p.warningSoft       = rgba(251, 191, 36, 0.12f);
        p.warningBorder     = rgba(251, 191, 36, 0.30f);
        p.danger            = rgba(248, 113, 113);
        p.dangerSoft        = rgba(248, 113, 113, 0.13f);
        p.dangerBorder      = rgba(248, 113, 113, 0.32f);
        p.hlBg              = rgba(71, 230, 255, 0.16f);
        p.hlUnderline       = rgba(71, 230, 255, 0.78f);
        p.hlText            = rgba(71, 230, 255);
        p.hlHoverBg         = rgba(251, 191, 36, 0.20f);
        p.hlHoverUnderline  = rgba(251, 191, 36, 0.88f);
        p.hlHoverText       = rgba(253, 224, 116);
        p.lemmaBg           = rgba(51, 143, 255, 0.12f);
        p.lemmaBorder       = rgba(51, 143, 255, 0.28f);
        p.lemmaText         = rgba(122, 192, 255);
        p.tagBg             = rgba(241, 245, 250, 0.055f);
        p.tagBorder         = rgba(241, 245, 250, 0.10f);
        p.scrollThumb       = rgba(241, 245, 250, 0.22f);
        p.shadowColor       = rgba(4, 12, 28, 0.34f);
        return p;
    }

    p.canvasBg          = rgba(248, 250, 253);
    p.canvasBgRef       = RGB(248, 250, 253);
    p.windowBorderRef   = RGB(205, 221, 240);
    p.sidebarBg         = rgba(241, 246, 252);
    p.surface           = rgba(255, 255, 255);
    p.popupBg           = rgba(255, 255, 255, 0.99f);
    p.surfaceBorder     = rgba(220, 231, 245);
    p.popupBorder       = rgba(201, 218, 238);
    p.topSpecular       = rgba(255, 255, 255, 0.95f);
    p.divider           = rgba(226, 236, 247);
    p.insetBg           = rgba(238, 245, 252);
    p.insetBorder       = rgba(217, 230, 245);
    p.inputBg           = rgba(255, 255, 255);
    p.inputBgDisabled   = rgba(243, 247, 252);
    p.inputBgRef        = RGB(255, 255, 255);
    p.inputBgDisabledRef= RGB(243, 247, 252);
    p.inputFgRef        = RGB(19, 38, 62);
    p.inputFgDisabledRef= RGB(155, 176, 199);
    p.inputBorder       = rgba(200, 217, 236);
    p.controlBg         = rgba(241, 246, 252);
    p.controlHover      = rgba(230, 239, 250);
    p.toggleOffBg       = rgba(19, 38, 62, 0.14f);
    p.toggleOffHoverBg  = rgba(19, 38, 62, 0.22f);
    p.captionHoverBg    = rgba(19, 38, 62, 0.055f);
    p.captionPressBg    = rgba(19, 38, 62, 0.10f);
    p.segTrackBg        = rgba(234, 241, 250);
    p.segActiveBg       = rgba(255, 255, 255);
    p.segActiveBorder   = rgba(206, 221, 240);
    p.textPrimary       = rgba(19, 38, 62);
    p.textSecondary     = rgba(59, 81, 107);
    p.textMuted         = rgba(100, 122, 148);
    p.textDisabled      = rgba(155, 176, 199);
    p.accent            = rgba(26, 95, 226);
    p.accentHover       = rgba(21, 82, 199);
    p.accentSoft        = rgba(26, 95, 226, 0.085f);
    p.accentBorder      = rgba(26, 95, 226, 0.26f);
    p.accentText        = rgba(21, 82, 199);
    p.accentGlow        = rgba(51, 143, 255);
    p.onAccent          = rgba(255, 255, 255);
    p.success           = rgba(15, 138, 101);
    p.successSoft       = rgba(15, 138, 101, 0.09f);
    p.successBorder     = rgba(15, 138, 101, 0.25f);
    p.warning           = rgba(184, 107, 9);
    p.warningSoft       = rgba(217, 119, 6, 0.10f);
    p.warningBorder     = rgba(217, 119, 6, 0.28f);
    p.danger            = rgba(200, 50, 50);
    p.dangerSoft        = rgba(200, 50, 50, 0.09f);
    p.dangerBorder      = rgba(200, 50, 50, 0.28f);
    p.hlBg              = rgba(206, 235, 251);
    p.hlUnderline       = rgba(34, 146, 228, 0.85f);
    p.hlText            = rgba(15, 58, 104);
    p.hlHoverBg         = rgba(254, 232, 174);
    p.hlHoverUnderline  = rgba(217, 119, 6, 0.85f);
    p.hlHoverText       = rgba(124, 58, 4);
    p.lemmaBg           = rgba(234, 244, 253);
    p.lemmaBorder       = rgba(189, 217, 244);
    p.lemmaText         = rgba(21, 82, 199);
    p.tagBg             = rgba(238, 244, 251);
    p.tagBorder         = rgba(214, 227, 242);
    p.scrollThumb       = rgba(19, 38, 62, 0.20f);
    p.shadowColor       = rgba(11, 34, 77, 0.12f);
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
