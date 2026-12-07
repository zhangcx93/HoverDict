#include "ui/design_system.h"
#include "common/utf8.h"

#include <dwmapi.h>
#include <algorithm>
#include <cmath>
#include <cwctype>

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
    if (FAILED(dwrite->GetSystemFontCollection(&coll)) || !coll) return false;
    return hasFontFamily(coll.Get(), name);
}

} // namespace

bool resolveDarkTheme(const std::string& themePref) {
    if (themePref == "dark") return true;
    if (themePref == "light") return false;
    DWORD val = 0;
    DWORD sz = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS) {
        return val == 0;
    }
    return true;
}

UiPalette getPalette(bool dark) {
    if (dark) {
        UiPalette p{};
        p.canvasBg          = rgba(16, 18, 24);
        p.canvasBgRef       = RGB(16, 18, 24);
        p.surface           = rgba(24, 27, 35);
        p.popupBg           = rgba(22, 24, 32, 0.97f);
        p.surfaceBorder     = rgba(255, 255, 255, 0.085f);
        p.popupBorder       = rgba(255, 255, 255, 0.11f);
        p.topSpecular       = rgba(255, 255, 255, 0.14f);
        p.divider           = rgba(255, 255, 255, 0.075f);

        p.insetBg           = rgba(255, 255, 255, 0.036f);
        p.insetBorder       = rgba(255, 255, 255, 0.07f);

        p.inputBg           = rgba(18, 20, 27);
        p.inputBgDisabled   = rgba(21, 24, 31);
        p.inputBgRef        = RGB(18, 20, 27);
        p.inputBgDisabledRef= RGB(21, 24, 31);
        p.inputFgRef        = RGB(241, 245, 249);
        p.inputFgDisabledRef= RGB(100, 112, 132);
        p.inputBorder       = rgba(255, 255, 255, 0.11f);
        p.controlBg         = rgba(255, 255, 255, 0.055f);
        p.controlHover      = rgba(255, 255, 255, 0.105f);
        p.controlPressed    = rgba(255, 255, 255, 0.14f);
        p.segTrackBg        = rgba(14, 16, 22);
        p.segActiveBg       = rgba(39, 44, 58);
        p.segActiveBorder   = rgba(255, 255, 255, 0.12f);

        p.textPrimary       = rgba(243, 245, 249);
        p.textSecondary     = rgba(196, 204, 219);
        p.textMuted         = rgba(132, 143, 165);
        p.textDisabled      = rgba(88, 97, 115);

        p.accent            = rgba(129, 140, 248);         // Indigo-400
        p.accentHover       = rgba(146, 156, 252);
        p.accentSoft        = rgba(129, 140, 248, 0.15f);
        p.accentBorder      = rgba(129, 140, 248, 0.34f);
        p.accentText        = rgba(165, 180, 252);         // Indigo-300
        p.onAccent          = rgba(255, 255, 255);

        p.success           = rgba(52, 211, 153);
        p.successSoft       = rgba(16, 185, 129, 0.14f);
        p.warning           = rgba(251, 191, 36);
        p.warningSoft       = rgba(245, 158, 11, 0.14f);
        p.danger            = rgba(248, 113, 113);
        p.dangerSoft        = rgba(239, 68, 68, 0.15f);

        // Editorial warm amber highlight: refined, luminous, never muddy
        p.hlBg              = rgba(251, 191, 36, 0.15f);
        p.hlUnderline       = rgba(251, 191, 36, 0.72f);
        p.hlText            = rgba(253, 230, 138);         // Amber-200

        p.lemmaBg           = rgba(56, 189, 248, 0.13f);
        p.lemmaBorder       = rgba(56, 189, 248, 0.28f);
        p.lemmaText         = rgba(125, 211, 252);

        p.tagBg             = rgba(255, 255, 255, 0.055f);
        p.tagBorder         = rgba(255, 255, 255, 0.085f);

        p.scrollThumb       = rgba(255, 255, 255, 0.24f);
        p.shadowColor       = rgba(0, 0, 0, 0.28f);
        return p;
    }

    UiPalette p{};
    p.canvasBg          = rgba(244, 246, 251);
    p.canvasBgRef       = RGB(244, 246, 251);
    p.surface           = rgba(255, 255, 255);
    p.popupBg           = rgba(255, 255, 255, 0.985f);
    p.surfaceBorder     = rgba(15, 23, 42, 0.085f);
    p.popupBorder       = rgba(15, 23, 42, 0.10f);
    p.topSpecular       = rgba(255, 255, 255, 0.92f);
    p.divider           = rgba(15, 23, 42, 0.075f);

    p.insetBg           = rgba(247, 249, 252);
    p.insetBorder       = rgba(15, 23, 42, 0.075f);

    p.inputBg           = rgba(255, 255, 255);
    p.inputBgDisabled   = rgba(243, 245, 249);
    p.inputBgRef        = RGB(255, 255, 255);
    p.inputBgDisabledRef= RGB(243, 245, 249);
    p.inputFgRef        = RGB(15, 23, 42);
    p.inputFgDisabledRef= RGB(148, 163, 184);
    p.inputBorder       = rgba(15, 23, 42, 0.13f);
    p.controlBg         = rgba(15, 23, 42, 0.045f);
    p.controlHover      = rgba(15, 23, 42, 0.085f);
    p.controlPressed    = rgba(15, 23, 42, 0.125f);
    p.segTrackBg        = rgba(238, 241, 247);
    p.segActiveBg       = rgba(255, 255, 255);
    p.segActiveBorder   = rgba(15, 23, 42, 0.09f);

    p.textPrimary       = rgba(15, 23, 42);            // Slate-900
    p.textSecondary     = rgba(51, 65, 85);            // Slate-700
    p.textMuted         = rgba(100, 116, 139);         // Slate-500
    p.textDisabled      = rgba(148, 163, 184);

    p.accent            = rgba(79, 70, 229);           // Indigo-600
    p.accentHover       = rgba(67, 56, 202);           // Indigo-700
    p.accentSoft        = rgba(79, 70, 229, 0.095f);
    p.accentBorder      = rgba(79, 70, 229, 0.25f);
    p.accentText        = rgba(67, 56, 202);
    p.onAccent          = rgba(255, 255, 255);

    p.success           = rgba(16, 185, 129);
    p.successSoft       = rgba(16, 185, 129, 0.11f);
    p.warning           = rgba(217, 119, 6);
    p.warningSoft       = rgba(245, 158, 11, 0.12f);
    p.danger            = rgba(220, 38, 38);
    p.dangerSoft        = rgba(239, 68, 68, 0.11f);

    p.hlBg              = rgba(245, 158, 11, 0.15f);
    p.hlUnderline       = rgba(217, 119, 6, 0.68f);
    p.hlText            = rgba(161, 66, 7);            // Deep warm amber-brown

    p.lemmaBg           = rgba(14, 165, 233, 0.10f);
    p.lemmaBorder       = rgba(14, 165, 233, 0.24f);
    p.lemmaText         = rgba(3, 105, 161);

    p.tagBg             = rgba(15, 23, 42, 0.045f);
    p.tagBorder         = rgba(15, 23, 42, 0.08f);

    p.scrollThumb       = rgba(15, 23, 42, 0.22f);
    p.shadowColor       = rgba(15, 23, 42, 0.11f);
    return p;
}

PosStyle getPosStyle(const std::string& pos, bool dark) {
    std::string p = toLowerAscii(pos);
    if (p.rfind("n", 0) == 0) {
        return dark
            ? PosStyle{ rgba(99, 102, 241, 0.16f), rgba(129, 140, 248, 0.26f), rgba(165, 180, 252) }
            : PosStyle{ rgba(79, 70, 229, 0.085f), rgba(79, 70, 229, 0.20f),  rgba(67, 56, 202) };
    }
    if (p.rfind("v", 0) == 0) {
        return dark
            ? PosStyle{ rgba(16, 185, 129, 0.15f), rgba(52, 211, 153, 0.25f), rgba(110, 231, 183) }
            : PosStyle{ rgba(5, 150, 105, 0.085f), rgba(5, 150, 105, 0.20f),  rgba(4, 120, 87) };
    }
    if (p.rfind("a", 0) == 0) {
        return dark
            ? PosStyle{ rgba(245, 158, 11, 0.16f), rgba(251, 191, 36, 0.26f), rgba(252, 211, 77) }
            : PosStyle{ rgba(217, 119, 6, 0.095f), rgba(217, 119, 6, 0.22f),  rgba(180, 83, 9) };
    }
    return dark
        ? PosStyle{ rgba(148, 163, 184, 0.14f), rgba(148, 163, 184, 0.24f), rgba(203, 213, 225) }
        : PosStyle{ rgba(100, 116, 139, 0.09f), rgba(100, 116, 139, 0.20f), rgba(71, 85, 105) };
}

bool createUiDCRenderTarget(ID2D1Factory* factory,
                            ComPtr<ID2D1DCRenderTarget>& out) {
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

    // Seamless Win11 titlebar blending with window canvas background (gracefully ignored on Win10)
    const UiPalette pal = getPalette(dark);
    COLORREF captionCol = pal.canvasBgRef;
    DwmSetWindowAttribute(hwnd, kDwmwaCaptionColor, &captionCol, sizeof(captionCol));
    COLORREF borderCol = dark ? RGB(42, 47, 60) : RGB(214, 220, 232);
    DwmSetWindowAttribute(hwnd, kDwmwaBorderColor, &borderCol, sizeof(borderCol));
}

std::wstring pickLatinFontFamily(IDWriteFactory* dwrite, bool display) {
    if (display && hasFontFamily(dwrite, L"Segoe UI Variable Display")) {
        return L"Segoe UI Variable Display";
    }
    if (hasFontFamily(dwrite, L"Segoe UI Variable Text")) {
        return L"Segoe UI Variable Text";
    }
    return L"Segoe UI";
}

std::wstring pickCjkFontFamily(IDWriteFactory* dwrite, UiLang uiLang) {
    ComPtr<IDWriteFontCollection> coll;
    if (dwrite) dwrite->GetSystemFontCollection(&coll);
    auto pickFirst = [&](std::initializer_list<const wchar_t*> names) -> std::wstring {
        for (const wchar_t* n : names) {
            if (hasFontFamily(coll.Get(), n)) return n;
        }
        return L"Microsoft YaHei UI";
    };
    switch (uiLang) {
        case UiLang::ZhHant:
            return pickFirst({ L"Microsoft JhengHei UI", L"Microsoft JhengHei", L"Microsoft YaHei UI", L"Microsoft YaHei" });
        case UiLang::Ja:
            return pickFirst({ L"Yu Gothic UI", L"Meiryo UI", L"Yu Gothic", L"Microsoft YaHei UI" });
        case UiLang::Ko:
            return pickFirst({ L"Malgun Gothic", L"Microsoft YaHei UI" });
        default:
            return pickFirst({ L"Microsoft YaHei UI", L"Microsoft YaHei" });
    }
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
    switch (slot) {
        case FontSlot::Display: return display.c_str();
        case FontSlot::Cjk:     return cjk.c_str();
        case FontSlot::Ui:
        default:                return ui.c_str();
    }
}

const wchar_t* ResolvedFontFamilies::localeFor(FontSlot slot) const {
    return (slot == FontSlot::Cjk) ? cjkLocale.c_str() : uiLocale.c_str();
}

ResolvedFontFamilies resolveFontFamilies(IDWriteFactory* dwrite, UiLang uiLang) {
    ResolvedFontFamilies f;
    ComPtr<IDWriteFontCollection> coll;
    if (dwrite) {
        dwrite->GetSystemFontCollection(&coll);
    }

    const bool cjkPrimary = (uiLang == UiLang::ZhHans || uiLang == UiLang::ZhHant ||
                             uiLang == UiLang::Ja || uiLang == UiLang::Ko);
    f.isCjkPrimary = cjkPrimary;
    f.uiLocale = preferredLocaleForUiLang(uiLang);
    f.cjk = pickCjkFontFamily(dwrite, cjkPrimary ? uiLang : UiLang::ZhHans);
    f.cjkLocale = cjkPrimary ? f.uiLocale : L"zh-cn";

    if (cjkPrimary) {
        // Use the native Windows CJK UI typeface (Microsoft YaHei UI / JhengHei UI / Yu Gothic UI / Malgun Gothic)
        // with the exact CJK locale so DirectWrite never falls back Hanzi through en-US -> Japanese Yu Gothic!
        f.display = f.cjk;
        f.ui = f.cjk;
    } else if (uiLang == UiLang::Ar) {
        f.display = hasFontFamily(coll.Get(), L"Segoe UI") ? L"Segoe UI" : L"Segoe UI Variable Text";
        f.ui = f.display;
    } else {
        const bool hasVarText = hasFontFamily(coll.Get(), L"Segoe UI Variable Text");
        f.display = hasFontFamily(coll.Get(), L"Segoe UI Variable Display")
            ? L"Segoe UI Variable Display"
            : (hasVarText ? L"Segoe UI Variable Text" : L"Segoe UI");
        f.ui = hasVarText ? L"Segoe UI Variable Text" : L"Segoe UI";
    }
    return f;
}

DWRITE_FONT_WEIGHT toDWriteWeight(TextWeight weight) {
    return (weight == TextWeight::Semibold) ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
}

float computeCenteredBaseline(IDWriteFactory* dwrite,
                              const wchar_t* family,
                              DWRITE_FONT_WEIGHT weight,
                              float fontSize,
                              float lineSpacingDip) {
    float ascDip = fontSize * 0.85f;
    float descDip = fontSize * 0.22f;

    if (dwrite && family) {
        ComPtr<IDWriteFontCollection> coll;
        if (SUCCEEDED(dwrite->GetSystemFontCollection(&coll)) && coll) {
            UINT32 idx = 0;
            BOOL exists = FALSE;
            if (SUCCEEDED(coll->FindFamilyName(family, &idx, &exists)) && exists) {
                ComPtr<IDWriteFontFamily> fam;
                if (SUCCEEDED(coll->GetFontFamily(idx, &fam)) && fam) {
                    ComPtr<IDWriteFont> font;
                    if (SUCCEEDED(fam->GetFirstMatchingFont(weight, DWRITE_FONT_STRETCH_NORMAL,
                                                            DWRITE_FONT_STYLE_NORMAL, &font)) && font) {
                        DWRITE_FONT_METRICS fm{};
                        font->GetMetrics(&fm);
                        if (fm.designUnitsPerEm > 0) {
                            float scale = fontSize / static_cast<float>(fm.designUnitsPerEm);
                            ascDip = fm.ascent * scale;
                            descDip = fm.descent * scale;
                        }
                    }
                }
            }
        }
    }

    float naturalH = ascDip + descDip;
    float halfLead = std::max(0.0f, (lineSpacingDip - naturalH) * 0.5f);
    return ascDip + halfLead;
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
    HRESULT hr = dwrite->CreateTextFormat(
        family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, fontSize, locale ? locale : L"en-us", &out);
    if (FAILED(hr) || !out) return false;

    out->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    if (lineSpacingDip > 0.0f) {
        float baseline = computeCenteredBaseline(dwrite, family, weight, fontSize, lineSpacingDip);
        out->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, lineSpacingDip, baseline);
    }
    return true;
}

bool createTextFormatForRole(IDWriteFactory* dwrite,
                             const ResolvedFontFamilies& families,
                             const TextRoleSpec& spec,
                             TextWeight weight,
                             ComPtr<IDWriteTextFormat>& out) {
    float fontSize = spec.sizeDip;
    float lineSpacing = spec.lineSpacingDip;
    if (families.isCjkPrimary) {
        // Native CJK UI fonts (Microsoft YaHei UI / JhengHei UI) need at least 11.5-13px
        // for crisp stroke hinting without crowding multi-stroke ideographs.
        if (spec.role == TextRole::Section) {
            fontSize = 11.5f;
        } else if (spec.role == TextRole::Caption || spec.role == TextRole::CaptionWrap) {
            fontSize = 12.0f;
            if (lineSpacing > 0.0f) lineSpacing = 17.0f;
        } else if (spec.role == TextRole::Subtitle) {
            fontSize = 12.5f;
        } else if (spec.role == TextRole::Body || spec.role == TextRole::BodyWrap) {
            fontSize = 13.0f;
            if (lineSpacing > 0.0f) lineSpacing = 18.5f;
        }
    }
    return createTextFormat(dwrite,
                            families.familyFor(spec.font),
                            families.localeFor(spec.font),
                            toDWriteWeight(weight),
                            fontSize,
                            spec.wrap,
                            lineSpacing,
                            out);
}

std::vector<HighlightRange16> buildCleanHighlightRanges16(const std::string& utf8Text,
                                                          const std::vector<TextSpan>& utf8Spans) {
    std::vector<HighlightRange16> out;
    if (utf8Text.empty() || utf8Spans.empty()) return out;

    std::wstring wide = utf8ToWide(utf8Text);
    for (const auto& sp : utf8Spans) {
        uint32_t s16 = 0, l16 = 0;
        utf8SpanToUtf16Span(utf8Text, sp.start, sp.length, s16, l16);
        if (l16 == 0 || s16 >= wide.size()) continue;
        uint32_t e16 = std::min<uint32_t>(static_cast<uint32_t>(wide.size()), s16 + l16);

        // Trim any leading/trailing whitespace so highlight NEVER selects space around a word
        while (s16 < e16 && (std::iswspace(wide[s16]) || wide[s16] == 0x3000 || wide[s16] == 0x00A0)) {
            ++s16;
        }
        while (e16 > s16 && (std::iswspace(wide[e16 - 1]) || wide[e16 - 1] == 0x3000 || wide[e16 - 1] == 0x00A0)) {
            --e16;
        }
        if (e16 > s16) {
            out.push_back({ s16, e16 - s16 });
        }
    }
    return out;
}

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
                         float alpha) {
    if (!rt || !posLayout || pos.empty()) return;

    // 1) Query exact line-0 baseline of the definition layout for pixel-accurate optical centering
    float defBaseline = defFontSize * 1.12f;
    if (defLayout) {
        DWRITE_LINE_METRICS dl{};
        UINT32 cnt = 0;
        if (SUCCEEDED(defLayout->GetLineMetrics(&dl, 1, &cnt)) && cnt >= 1) {
            defBaseline = dl.baseline;
        }
    }
    // Optical vertical center of CJK ideographs / Latin text on line 0 sits ~0.35em above baseline
    float defOpticalMidY = defY + defBaseline - defFontSize * 0.35f;

    float pillTop = std::round((defOpticalMidY - pillH * 0.5f) * 2.0f) * 0.5f;
    float pillBot = pillTop + pillH;

    // 2) Query exact metrics + baseline of the POS label to center lowercase/ascender glyph optically inside pill
    DWRITE_TEXT_METRICS pm{};
    posLayout->GetMetrics(&pm);
    float posBaseline = posFontSize * 0.85f;
    {
        DWRITE_LINE_METRICS pl{};
        UINT32 cnt = 0;
        if (SUCCEEDED(posLayout->GetLineMetrics(&pl, 1, &cnt)) && cnt >= 1) {
            posBaseline = pl.baseline;
        }
    }
    // Lowercase POS glyphs ("n.", "v.", "a.", "adj.", "vt.") have optical center ~0.31em above baseline
    float posTextOriginY = (pillTop + pillH * 0.5f) - (posBaseline - posFontSize * 0.31f);
    float posTextOriginX = x + (pillW - pm.width) * 0.5f;

    PosStyle st = getPosStyle(pos, dark);
    ComPtr<ID2D1SolidColorBrush> bgBr, bdBr, fgBr;
    rt->CreateSolidColorBrush(withAlpha(st.bg, alpha), &bgBr);
    rt->CreateSolidColorBrush(withAlpha(st.border, alpha), &bdBr);
    rt->CreateSolidColorBrush(withAlpha(st.fg, alpha), &fgBr);

    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
        D2D1::RectF(x, pillTop, x + pillW, pillBot), kRadiusPill, kRadiusPill);
    rt->FillRoundedRectangle(rr, bgBr.Get());
    rt->DrawRoundedRectangle(rr, bdBr.Get(), 0.75f);
    rt->DrawTextLayout(D2D1::Point2F(posTextOriginX, posTextOriginY), posLayout, fgBr.Get());
}

void drawEditorialHighlights(ID2D1RenderTarget* rt,
                             IDWriteTextLayout* layout,
                             float originX,
                             float originY,
                             const std::vector<HighlightRange16>& ranges,
                             const UiPalette& pal,
                             float fontSize,
                             bool isCjk,
                             float alpha) {
    if (!rt || !layout || ranges.empty() || alpha <= 0.01f) return;

    // Gather exact line positions & baselines so highlight rects hug the actual glyph ink box
    UINT32 lineCount = 0;
    layout->GetLineMetrics(nullptr, 0, &lineCount);
    std::vector<DWRITE_LINE_METRICS> lineMetrics(lineCount);
    if (lineCount > 0) {
        layout->GetLineMetrics(lineMetrics.data(), lineCount, &lineCount);
    }
    struct LineBand {
        float top;
        float bottom;
        float baseline;
    };
    std::vector<LineBand> bands;
    bands.reserve(lineCount);
    float curY = originY;
    for (UINT32 i = 0; i < lineCount; ++i) {
        bands.push_back({ curY, curY + lineMetrics[i].height, curY + lineMetrics[i].baseline });
        curY += lineMetrics[i].height;
    }

    auto findBaselineForMetric = [&](const DWRITE_HIT_TEST_METRICS& m) -> float {
        float midY = m.top + m.height * 0.5f;
        for (const auto& b : bands) {
            if (midY >= b.top - 0.5f && midY <= b.bottom + 0.5f) {
                return b.baseline;
            }
        }
        return m.top + fontSize * 1.05f;
    };

    ComPtr<ID2D1SolidColorBrush> bgBr, ulBr;
    rt->CreateSolidColorBrush(withAlpha(pal.hlBg, alpha), &bgBr);
    rt->CreateSolidColorBrush(withAlpha(pal.hlUnderline, alpha), &ulBr);
    if (!bgBr || !ulBr) return;

    // Razor-clean horizontal padding: never eats spaces around English words or bleeds under adjacent CJK glyphs
    const float padX = isCjk ? 0.9f : 1.15f;

    for (const auto& r : ranges) {
        if (r.length == 0) continue;
        UINT32 count = 0;
        layout->HitTestTextRange(r.start, r.length, originX, originY, nullptr, 0, &count);
        if (count == 0) continue;
        std::vector<DWRITE_HIT_TEST_METRICS> metrics(count);
        if (FAILED(layout->HitTestTextRange(r.start, r.length, originX, originY,
                                            metrics.data(), count, &count))) {
            continue;
        }
        for (UINT32 i = 0; i < count; ++i) {
            const auto& m = metrics[i];
            if (m.width <= 0.5f) continue;

            float baseline = findBaselineForMetric(m);
            float top = isCjk
                ? (baseline - fontSize * 0.90f)
                : (baseline - fontSize * 0.82f);
            float bot = isCjk
                ? (baseline + fontSize * 0.30f)
                : (baseline + fontSize * 0.30f);

            float left = std::max(originX - 1.5f, m.left - padX);
            float right = m.left + m.width + padX;

            // 1) Soft luminous rounded backdrop snugly framing the word
            D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(
                D2D1::RectF(left, top, right, bot), kRadiusHighlight, kRadiusHighlight);
            rt->FillRoundedRectangle(pill, bgBr.Get());

            // 2) Crisp editorial bottom accent underline cleanly clear of glyph bottom strokes
            float ulInset = std::min(2.0f, (right - left) * 0.12f);
            float ulH = 1.35f;
            D2D1_ROUNDED_RECT ul = D2D1::RoundedRect(
                D2D1::RectF(left + ulInset, bot - ulH, right - ulInset, bot),
                0.7f, 0.7f);
            rt->FillRoundedRectangle(ul, ulBr.Get());
        }
    }
}

void drawSpeakerGlyph(ID2D1Factory* factory,
                      ID2D1RenderTarget* rt,
                      const RectF& btnRect,
                      bool hovered,
                      bool pulsing,
                      float pulsePhase,
                      const UiPalette& pal) {
    if (!factory || !rt) return;

    ComPtr<ID2D1SolidColorBrush> br;
    if (hovered || pulsing) {
        rt->CreateSolidColorBrush(
            pulsing ? withAlpha(pal.accent, 0.18f) : pal.controlHover, &br);
        D2D1_ROUNDED_RECT bg = D2D1::RoundedRect(
            D2D1::RectF(btnRect.left, btnRect.top, btnRect.right, btnRect.bottom), 6.0f, 6.0f);
        rt->FillRoundedRectangle(bg, br.Get());
    }

    D2D1_COLOR_F iconCol = (hovered || pulsing) ? pal.accent : pal.textMuted;
    rt->CreateSolidColorBrush(iconCol, &br);

    float cx = (btnRect.left + btnRect.right) * 0.5f;
    float cy = (btnRect.top + btnRect.bottom) * 0.5f;

    ComPtr<ID2D1PathGeometry> cone;
    if (SUCCEEDED(factory->CreatePathGeometry(&cone))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(cone->Open(&sink))) {
            sink->BeginFigure(D2D1::Point2F(cx - 5.2f, cy - 2.0f), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(D2D1::Point2F(cx - 2.8f, cy - 2.0f));
            sink->AddLine(D2D1::Point2F(cx + 0.3f, cy - 4.7f));
            sink->AddLine(D2D1::Point2F(cx + 0.3f, cy + 4.7f));
            sink->AddLine(D2D1::Point2F(cx - 2.8f, cy + 2.0f));
            sink->AddLine(D2D1::Point2F(cx - 5.2f, cy + 2.0f));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            rt->FillGeometry(cone.Get(), br.Get());
        }
    }

    auto drawArc = [&](float radius, float alphaMul) {
        ComPtr<ID2D1SolidColorBrush> arcBr;
        rt->CreateSolidColorBrush(withAlpha(iconCol, alphaMul), &arcBr);
        ComPtr<ID2D1PathGeometry> arc;
        if (SUCCEEDED(factory->CreatePathGeometry(&arc))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(arc->Open(&sink))) {
                float dy = radius * 0.68f;
                float dx = radius * 0.72f;
                sink->BeginFigure(D2D1::Point2F(cx + 0.9f + dx * 0.4f, cy - dy), D2D1_FIGURE_BEGIN_HOLLOW);
                D2D1_ARC_SEGMENT seg{};
                seg.point = D2D1::Point2F(cx + 0.9f + dx * 0.4f, cy + dy);
                seg.size = D2D1::SizeF(radius, radius);
                seg.sweepDirection = D2D1_SWEEP_DIRECTION_CLOCKWISE;
                seg.arcSize = D2D1_ARC_SIZE_SMALL;
                sink->AddArc(seg);
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                rt->DrawGeometry(arc.Get(), arcBr.Get(), 1.35f);
            }
        }
    };

    float w1 = pulsing ? (0.45f + 0.55f * std::sin(pulsePhase * 6.28318f)) : 0.88f;
    float w2 = pulsing ? (0.45f + 0.55f * std::sin((pulsePhase - 0.25f) * 6.28318f)) : 0.55f;
    drawArc(3.3f, w1);
    drawArc(5.8f, w2);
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
