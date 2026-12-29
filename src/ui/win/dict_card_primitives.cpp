#include "ui/win/dict_card_primitives.h"
#include "ui/win/d2d_surface.h"
#include "ui/theme_tokens.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <cwctype>

using Microsoft::WRL::ComPtr;

namespace hoverdict {
namespace ui {

namespace {

constexpr float kLemmaChipPadL = 7.0f;
constexpr float kLemmaArrowW   = 8.0f;
constexpr float kLemmaArrowGap = 4.5f;
constexpr float kLemmaChipPadR = 7.5f;

D2D1_COLOR_F toD2dColor(RgbaColor c) {
    return D2D1::ColorF(c.r, c.g, c.b, c.a);
}

float firstLineBaseline(IDWriteTextLayout* layout, float fallback) {
    if (!layout) return fallback;
    DWRITE_LINE_METRICS lms[8]{};
    UINT32 cnt = 0;
    const HRESULT hr = layout->GetLineMetrics(lms, 8, &cnt);
    if (SUCCEEDED(hr) && cnt >= 1) return lms[0].baseline;
    if (hr == E_NOT_SUFFICIENT_BUFFER && cnt > 8) {
        std::vector<DWRITE_LINE_METRICS> all(cnt);
        if (SUCCEEDED(layout->GetLineMetrics(all.data(), cnt, &cnt)) && cnt >= 1) return all[0].baseline;
    }
    return fallback;
}

} // namespace

float getOpticalMidOffset(IDWriteTextLayout* layout, float fontSize, float factor) {
    if (!layout) return fontSize * 0.55f;
    return firstLineBaseline(layout, fontSize * (0.55f + factor)) - fontSize * factor;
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
        while (s16 < e16 && (std::iswspace(wide[s16]) || wide[s16] == 0x3000 || wide[s16] == 0x00A0)) ++s16;
        while (e16 > s16 && (std::iswspace(wide[e16 - 1]) || wide[e16 - 1] == 0x3000 || wide[e16 - 1] == 0x00A0)) --e16;
        if (e16 > s16) out.push_back({ s16, e16 - s16 });
    }
    return out;
}

void drawAlignedPosBadge(ID2D1RenderTarget* rt, const std::string& pos, IDWriteTextLayout* posLayout,
                         float posFontSize, IDWriteTextLayout* defLayout, float defFontSize,
                         float x, float defY, float pillW, float pillH, bool dark, float alpha) {
    if (!rt || !posLayout || pos.empty()) return;

    const float defBaseline = firstLineBaseline(defLayout, defFontSize * 1.12f);
    float defOpticalMidY = defY + defBaseline - defFontSize * 0.35f;
    float pillTop = std::round((defOpticalMidY - pillH * 0.5f) * 2.0f) * 0.5f;

    DWRITE_TEXT_METRICS pm{};
    posLayout->GetMetrics(&pm);
    const float posBaseline = firstLineBaseline(posLayout, posFontSize * 0.85f);

    const PosBadgeColors st = posBadgeColors(pos, dark);
    ComPtr<ID2D1SolidColorBrush> bgBr, bdBr, fgBr;
    rt->CreateSolidColorBrush(withAlpha(toD2dColor(st.bg), alpha), &bgBr);
    rt->CreateSolidColorBrush(withAlpha(toD2dColor(st.border), alpha), &bdBr);
    rt->CreateSolidColorBrush(withAlpha(toD2dColor(st.fg), alpha), &fgBr);

    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(x, pillTop, x + pillW, pillTop + pillH), kRadiusPill, kRadiusPill);
    rt->FillRoundedRectangle(rr, bgBr.Get());
    rt->DrawRoundedRectangle(rr, bdBr.Get(), 0.75f);
    rt->DrawTextLayout(D2D1::Point2F(x + (pillW - pm.width) * 0.5f,
                                     (pillTop + pillH * 0.5f) - (posBaseline - posFontSize * 0.31f)),
                       posLayout, fgBr.Get());
}

void drawEditorialHighlightsStyled(ID2D1RenderTarget* rt, IDWriteTextLayout* layout,
                                   float originX, float originY, const std::vector<HighlightRange16>& ranges,
                                   const D2D1_COLOR_F& bgCol, const D2D1_COLOR_F& ulCol,
                                   float fontSize, bool isCjk, float alpha) {
    if (!rt || !layout || ranges.empty() || alpha <= 0.01f) return;

    UINT32 lineCount = 0;
    layout->GetLineMetrics(nullptr, 0, &lineCount);
    std::vector<DWRITE_LINE_METRICS> lineMetrics(lineCount);
    if (lineCount > 0) layout->GetLineMetrics(lineMetrics.data(), lineCount, &lineCount);

    struct LineBand { float top, bottom, baseline; };
    std::vector<LineBand> bands;
    bands.reserve(lineCount);
    float curY = originY;
    for (UINT32 i = 0; i < lineCount; ++i) {
        bands.push_back({ curY, curY + lineMetrics[i].height, curY + lineMetrics[i].baseline });
        curY += lineMetrics[i].height;
    }

    auto findBaseline = [&](const DWRITE_HIT_TEST_METRICS& m) -> float {
        float midY = m.top + m.height * 0.5f;
        for (const auto& b : bands) if (midY >= b.top - 0.5f && midY <= b.bottom + 0.5f) return b.baseline;
        return m.top + fontSize * 1.05f;
    };

    ComPtr<ID2D1SolidColorBrush> bgBr, ulBr;
    rt->CreateSolidColorBrush(withAlpha(bgCol, alpha), &bgBr);
    rt->CreateSolidColorBrush(withAlpha(ulCol, alpha), &ulBr);
    if (!bgBr || !ulBr) return;

    const float padX = isCjk ? 1.0f : 1.6f;
    const float maxRight = originX + layout->GetMaxWidth() + 1.5f;
    for (const auto& r : ranges) {
        if (r.length == 0) continue;
        UINT32 count = 0;
        layout->HitTestTextRange(r.start, r.length, originX, originY, nullptr, 0, &count);
        if (count == 0) continue;
        std::vector<DWRITE_HIT_TEST_METRICS> metrics(count);
        if (FAILED(layout->HitTestTextRange(r.start, r.length, originX, originY, metrics.data(), count, &count))) continue;
        for (UINT32 i = 0; i < count; ++i) {
            const auto& m = metrics[i];
            if (m.width <= 0.5f) continue;
            float baseline = findBaseline(m);
            float top = baseline - fontSize * (isCjk ? 0.90f : 0.84f);
            float bot = baseline + fontSize * 0.28f;
            float left = std::max(originX - 1.5f, m.left - padX);
            float right = std::min(maxRight, m.left + m.width + padX);
            if (right <= left + 1.0f) continue;

            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(left, top, right, bot), kRadiusHighlight, kRadiusHighlight), bgBr.Get());
            float ulInset = std::min(2.0f, (right - left) * 0.12f);
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(left + ulInset, bot - 1.4f, right - ulInset, bot), 0.7f, 0.7f), ulBr.Get());
        }
    }
}

void drawSpeakerGlyph(ID2D1Factory* factory, ID2D1RenderTarget* rt, const RectF& btnRect,
                      bool hovered, bool pulsing, float pulsePhase, const UiPalette& pal) {
    if (!factory || !rt) return;
    ComPtr<ID2D1SolidColorBrush> br;
    if (hovered || pulsing) {
        rt->CreateSolidColorBrush(pulsing ? pal.accentSoft : pal.controlHover, &br);
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(btnRect.left, btnRect.top, btnRect.right, btnRect.bottom),
                                                   kRadiusControl, kRadiusControl), br.Get());
    }
    D2D1_COLOR_F iconCol = (hovered || pulsing) ? pal.accentText : pal.textMuted;
    rt->CreateSolidColorBrush(iconCol, &br);

    float cx = (btnRect.left + btnRect.right) * 0.5f, cy = (btnRect.top + btnRect.bottom) * 0.5f;
    ComPtr<ID2D1PathGeometry> cone;
    ComPtr<ID2D1GeometrySink> sink;
    if (SUCCEEDED(factory->CreatePathGeometry(&cone)) && SUCCEEDED(cone->Open(&sink))) {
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

    auto drawArc = [&](float radius, float alphaMul) {
        ComPtr<ID2D1SolidColorBrush> arcBr;
        rt->CreateSolidColorBrush(withAlpha(iconCol, alphaMul), &arcBr);
        ComPtr<ID2D1PathGeometry> arc;
        ComPtr<ID2D1GeometrySink> asink;
        if (SUCCEEDED(factory->CreatePathGeometry(&arc)) && SUCCEEDED(arc->Open(&asink))) {
            float dy = radius * 0.68f, x0 = cx + 0.9f + radius * 0.72f * 0.4f;
            asink->BeginFigure(D2D1::Point2F(x0, cy - dy), D2D1_FIGURE_BEGIN_HOLLOW);
            D2D1_ARC_SEGMENT seg{ D2D1::Point2F(x0, cy + dy), D2D1::SizeF(radius, radius),
                                  0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL };
            asink->AddArc(seg);
            asink->EndFigure(D2D1_FIGURE_END_OPEN);
            asink->Close();
            rt->DrawGeometry(arc.Get(), arcBr.Get(), 1.35f);
        }
    };
    drawArc(3.3f, pulsing ? (0.45f + 0.55f * std::sin(pulsePhase * 6.28318f)) : 0.88f);
    drawArc(5.8f, pulsing ? (0.45f + 0.55f * std::sin((pulsePhase - 0.25f) * 6.28318f)) : 0.55f);
}

void drawPinGlyph(ID2D1Factory* factory, ID2D1RenderTarget* rt, const RectF& btnRect,
                  bool pinned, bool hovered, const UiPalette& pal) {
    if (!factory || !rt || btnRect.empty()) return;

    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
        D2D1::RectF(btnRect.left, btnRect.top, btnRect.right, btnRect.bottom),
        kRadiusControl, kRadiusControl);
    if (pinned) {
        ComPtr<ID2D1SolidColorBrush> bgBr, bdBr;
        rt->CreateSolidColorBrush(hovered ? withAlpha(pal.accent, 0.22f) : pal.accentSoft, &bgBr);
        rt->CreateSolidColorBrush(pal.accentBorder, &bdBr);
        rt->FillRoundedRectangle(rr, bgBr.Get());
        rt->DrawRoundedRectangle(rr, bdBr.Get(), 0.85f);
    } else if (hovered) {
        ComPtr<ID2D1SolidColorBrush> bgBr;
        rt->CreateSolidColorBrush(pal.controlHover, &bgBr);
        rt->FillRoundedRectangle(rr, bgBr.Get());
    }

    ComPtr<ID2D1SolidColorBrush> fgBr;
    rt->CreateSolidColorBrush((pinned || hovered) ? pal.accentText : pal.textMuted, &fgBr);
    auto roundStroke = makeRoundStrokeStyle(factory);

    const float cx = (btnRect.left + btnRect.right) * 0.5f;
    const float cy = (btnRect.top + btnRect.bottom) * 0.5f;

    D2D1_MATRIX_3X2_F prevTx{};
    rt->GetTransform(&prevTx);
    rt->SetTransform(D2D1::Matrix3x2F::Rotation(pinned ? 0.0f : 38.0f, D2D1::Point2F(cx, cy)) * prevTx);

    ComPtr<ID2D1PathGeometry> body;
    ComPtr<ID2D1GeometrySink> sink;
    if (SUCCEEDED(factory->CreatePathGeometry(&body)) && SUCCEEDED(body->Open(&sink))) {
        sink->BeginFigure(D2D1::Point2F(cx - 1.9f, cy - 4.4f),
                          pinned ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(D2D1::Point2F(cx + 1.9f, cy - 4.4f));
        sink->AddLine(D2D1::Point2F(cx + 2.1f, cy - 0.5f));
        sink->AddLine(D2D1::Point2F(cx + 4.0f, cy + 1.1f));
        sink->AddLine(D2D1::Point2F(cx - 4.0f, cy + 1.1f));
        sink->AddLine(D2D1::Point2F(cx - 2.1f, cy - 0.5f));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        sink->Close();

        if (pinned) {
            rt->FillGeometry(body.Get(), fgBr.Get());
            rt->DrawGeometry(body.Get(), fgBr.Get(), 0.75f, roundStroke.Get());
        } else {
            rt->DrawGeometry(body.Get(), fgBr.Get(), 1.2f, roundStroke.Get());
        }
    }

    rt->DrawLine(D2D1::Point2F(cx - 2.9f, cy - 4.4f), D2D1::Point2F(cx + 2.9f, cy - 4.4f),
                 fgBr.Get(), pinned ? 1.55f : 1.3f, roundStroke.Get());
    rt->DrawLine(D2D1::Point2F(cx, cy + 1.1f), D2D1::Point2F(cx, cy + 5.1f),
                 fgBr.Get(), pinned ? 1.45f : 1.25f, roundStroke.Get());
    rt->SetTransform(prevTx);
}

float measureLemmaChipWidth(IDWriteTextLayout* wordLayout) {
    if (!wordLayout) return 0.0f;
    DWRITE_TEXT_METRICS tm{};
    wordLayout->GetMetrics(&tm);
    return std::ceil(kLemmaChipPadL + kLemmaArrowW + kLemmaArrowGap + tm.width + kLemmaChipPadR);
}

void drawLemmaChip(ID2D1Factory* factory, ID2D1RenderTarget* rt, IDWriteFactory* dwrite,
                   const RectF& chipRect, IDWriteTextLayout* wordLayout, const std::wstring& wordText,
                   bool isReturnArrow, bool hovered, const UiPalette& pal, bool dark, float alpha, bool isTypoStyle) {
    if (!rt || !wordLayout || chipRect.empty() || alpha <= 0.01f) return;

    const D2D1_COLOR_F baseBg = isTypoStyle ? pal.warningSoft : pal.lemmaBg;
    const D2D1_COLOR_F baseBd = isTypoStyle ? pal.warningBorder : pal.lemmaBorder;
    const D2D1_COLOR_F baseFg = isTypoStyle ? pal.warning : pal.lemmaText;

    ComPtr<ID2D1SolidColorBrush> bgBr, bdBr, fgBr;
    rt->CreateSolidColorBrush(hovered ? withAlpha(baseFg, (dark ? 0.22f : 0.16f) * alpha) : withAlpha(baseBg, alpha), &bgBr);
    rt->CreateSolidColorBrush(hovered ? withAlpha(baseFg, (dark ? 0.55f : 0.45f) * alpha) : withAlpha(baseBd, alpha), &bdBr);
    rt->CreateSolidColorBrush(withAlpha(baseFg, alpha), &fgBr);

    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(chipRect.left, chipRect.top, chipRect.right, chipRect.bottom),
                                             kRadiusPill, kRadiusPill);
    rt->FillRoundedRectangle(rr, bgBr.Get());
    rt->DrawRoundedRectangle(rr, bdBr.Get(), 0.75f);

    const float midY = (chipRect.top + chipRect.bottom) * 0.5f;
    const float ax0 = chipRect.left + kLemmaChipPadL, ax1 = ax0 + kLemmaArrowW;

    if (factory) {
        auto stroke = makeRoundStrokeStyle(factory);
        auto drawHead = [&](float tipX, float tipY, float dx, float dy, float sw) {
            ComPtr<ID2D1PathGeometry> head;
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(factory->CreatePathGeometry(&head)) && SUCCEEDED(head->Open(&sink))) {
                sink->BeginFigure(D2D1::Point2F(tipX + dx, tipY - dy), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddLine(D2D1::Point2F(tipX, tipY));
                sink->AddLine(D2D1::Point2F(tipX + dx, tipY + dy));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                rt->DrawGeometry(head.Get(), fgBr.Get(), sw, stroke.Get());
            }
        };

        if (!isReturnArrow) {
            rt->DrawLine(D2D1::Point2F(ax0 + 1.0f, midY), D2D1::Point2F(ax1 - 0.5f, midY), fgBr.Get(), 1.25f, stroke.Get());
            drawHead(ax0 + 0.7f, midY, 2.9f, 2.65f, 1.25f);
        } else {
            const float topY = midY - 1.6f, botY = midY + 2.4f;
            ComPtr<ID2D1PathGeometry> hook;
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(factory->CreatePathGeometry(&hook)) && SUCCEEDED(hook->Open(&sink))) {
                sink->BeginFigure(D2D1::Point2F(ax0 + 1.8f, botY), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddLine(D2D1::Point2F(ax1 - 2.3f, botY));
                D2D1_ARC_SEGMENT arc{ D2D1::Point2F(ax1 - 2.3f, topY), D2D1::SizeF(2.0f, (botY - topY) * 0.5f),
                                      0.0f, D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL };
                sink->AddArc(arc);
                sink->AddLine(D2D1::Point2F(ax0 + 1.0f, topY));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                rt->DrawGeometry(hook.Get(), fgBr.Get(), 1.2f, stroke.Get());
            }
            drawHead(ax0 + 0.8f, topY, 2.4f, 2.1f, 1.2f);
        }
    }

    float fontSize = wordLayout->GetFontSize();
    if (fontSize <= 1.0f) fontSize = 11.0f;
    wchar_t famBuf[128]{};
    wordLayout->GetFontFamilyName(famBuf, 128);
    FontMetricsDip fm = queryFontMetricsDip(dwrite, famBuf[0] ? famBuf : L"Segoe UI", wordLayout->GetFontWeight(), fontSize);
    const float baseline = firstLineBaseline(wordLayout, fm.baseline);

    bool hasUpperOrWide = false;
    for (wchar_t ch : wordText) {
        if (ch > 0x024F || (ch >= L'A' && ch <= L'Z') || (ch >= L'0' && ch <= L'9')) { hasUpperOrWide = true; break; }
    }
    const float opticalH = hasUpperOrWide ? fm.capHeight : fm.xHeight;
    rt->DrawTextLayout(D2D1::Point2F(ax1 + kLemmaArrowGap, midY - (baseline - opticalH * 0.5f)), wordLayout, fgBr.Get());
}

void drawRightAlignedPill(ID2D1RenderTarget* rt, IDWriteTextLayout* layout, float fontSize,
                          float rightX, float midY, float pillH, float padX,
                          const D2D1_COLOR_F& bgCol, const D2D1_COLOR_F& bdCol, ID2D1Brush* fgBr) {
    if (!rt || !layout) return;
    DWRITE_TEXT_METRICS tm{};
    layout->GetMetrics(&tm);
    float pillW = tm.width + padX * 2.0f;
    float tx = rightX - pillW, py = midY - pillH * 0.5f;
    ComPtr<ID2D1SolidColorBrush> bgBr, bdBr;
    rt->CreateSolidColorBrush(bgCol, &bgBr);
    rt->CreateSolidColorBrush(bdCol, &bdBr);
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(tx, py, tx + pillW, py + pillH), kRadiusPill, kRadiusPill);
    rt->FillRoundedRectangle(rr, bgBr.Get());
    rt->DrawRoundedRectangle(rr, bdBr.Get(), 0.75f);
    rt->DrawTextLayout(D2D1::Point2F(tx + padX, midY - getOpticalMidOffset(layout, fontSize, 0.35f)), layout, fgBr);
}

void drawStatusDotHint(ID2D1RenderTarget* rt, float x, float y, IDWriteTextLayout* layout,
                       float fontSize, float dotOffsetX, float textOffsetX,
                       const D2D1_COLOR_F& dotCol, ID2D1Brush* textBr) {
    if (!rt || !layout) return;
    ComPtr<ID2D1SolidColorBrush> dotBr;
    rt->CreateSolidColorBrush(dotCol, &dotBr);
    float dotCy = y + getOpticalMidOffset(layout, fontSize, 0.35f);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + dotOffsetX, dotCy), 3.0f, 3.0f), dotBr.Get());
    rt->DrawTextLayout(D2D1::Point2F(x + textOffsetX, y), layout, textBr);
}

void DictTextFormats::rebuild(IDWriteFactory* dwrite, UiLang uiLang, const DictFontSizes& sz) {
    if (!dwrite || (built && builtLang == uiLang)) return;
    ResolvedFontFamilies fam = resolveFontFamilies(dwrite, uiLang);
    std::wstring latin = pickLatinFontFamily(dwrite, false);
    const wchar_t* uiF = fam.ui.c_str(), *dispF = fam.display.c_str(), *cjkF = fam.cjk.c_str();
    const wchar_t* uiL = fam.uiLocale.c_str(), *cjkL = fam.cjkLocale.c_str();

    createTextFormat(dwrite, dispF, uiL, DWRITE_FONT_WEIGHT_SEMI_BOLD, sz.headword, false, 0.0f, headword);
    createTextFormat(dwrite, latin.c_str(), L"en-us", DWRITE_FONT_WEIGHT_NORMAL, sz.phonetic, false, 0.0f, phonetic);
    createTextFormat(dwrite, uiF, uiL, DWRITE_FONT_WEIGHT_SEMI_BOLD, fam.isCjkPrimary ? sz.badgeCjk : sz.badge, false, 0.0f, badge);
    createTextFormat(dwrite, uiF, uiL, DWRITE_FONT_WEIGHT_NORMAL, fam.isCjkPrimary ? sz.metaCjk : sz.meta, false, 0.0f, meta);
    createTextFormat(dwrite, cjkF, cjkL, DWRITE_FONT_WEIGHT_NORMAL, sz.def, true, sz.lineDef, def);
    createTextFormat(dwrite, uiF, uiL, DWRITE_FONT_WEIGHT_SEMI_BOLD, fam.isCjkPrimary ? sz.sectionCjk : sz.section, false, 0.0f, section);
    createTextFormat(dwrite, fam.isCjkPrimary ? uiF : latin.c_str(), uiL, DWRITE_FONT_WEIGHT_NORMAL, sz.sentEn, true, sz.lineSentEn, sentEn);
    createTextFormat(dwrite, cjkF, cjkL, DWRITE_FONT_WEIGHT_NORMAL, sz.sentZh, true, sz.lineSentZh, sentZh);

    builtLang = uiLang;
    built = true;
}

void DictTextFormats::reset() {
    headword.Reset(); phonetic.Reset(); badge.Reset(); meta.Reset();
    def.Reset(); section.Reset(); sentEn.Reset(); sentZh.Reset();
    built = false;
}

} // namespace ui
} // namespace hoverdict
