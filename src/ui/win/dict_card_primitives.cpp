#include "ui/win/dict_card_primitives.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <cwctype>

using Microsoft::WRL::ComPtr;

namespace hoverdict {
namespace ui {

namespace {

struct PosStyle {
    D2D1_COLOR_F bg, border, fg;
};

PosStyle getPosStyle(const std::string& pos, bool dark) {
    std::string p = toLowerAscii(pos);
    if (p.rfind("n", 0) == 0) {
        return dark ? PosStyle{ rgba(51, 143, 255, 0.14f), rgba(51, 143, 255, 0.28f), rgba(122, 192, 255) }
                    : PosStyle{ rgba(26, 95, 226, 0.08f),  rgba(26, 95, 226, 0.20f),  rgba(21, 82, 199) };
    }
    if (p.rfind("v", 0) == 0) {
        return dark ? PosStyle{ rgba(45, 212, 191, 0.13f), rgba(45, 212, 191, 0.26f), rgba(94, 234, 212) }
                    : PosStyle{ rgba(13, 148, 136, 0.085f), rgba(13, 148, 136, 0.20f), rgba(15, 118, 110) };
    }
    if (p.rfind("a", 0) == 0) {
        return dark ? PosStyle{ rgba(245, 158, 11, 0.13f), rgba(251, 191, 36, 0.25f), rgba(252, 211, 77) }
                    : PosStyle{ rgba(184, 107, 9, 0.085f), rgba(184, 107, 9, 0.20f),  rgba(154, 86, 8) };
    }
    return dark ? PosStyle{ rgba(148, 163, 184, 0.13f), rgba(148, 163, 184, 0.24f), rgba(186, 200, 218) }
                : PosStyle{ rgba(100, 122, 148, 0.09f), rgba(100, 122, 148, 0.20f), rgba(59, 81, 107) };
}

constexpr float kLemmaChipPadL = 7.0f;
constexpr float kLemmaArrowW   = 8.0f;
constexpr float kLemmaArrowGap = 4.5f;
constexpr float kLemmaChipPadR = 7.5f;

} // namespace

float getOpticalMidOffset(IDWriteTextLayout* layout, float fontSize, float factor) {
    if (!layout) return fontSize * 0.55f;
    DWRITE_LINE_METRICS lm{};
    UINT32 cnt = 0;
    if (SUCCEEDED(layout->GetLineMetrics(&lm, 1, &cnt)) && cnt >= 1) return lm.baseline - fontSize * factor;
    return fontSize * 0.55f;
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

    float defBaseline = defFontSize * 1.12f;
    if (defLayout) {
        DWRITE_LINE_METRICS dl{};
        UINT32 cnt = 0;
        if (SUCCEEDED(defLayout->GetLineMetrics(&dl, 1, &cnt)) && cnt >= 1) defBaseline = dl.baseline;
    }
    float defOpticalMidY = defY + defBaseline - defFontSize * 0.35f;
    float pillTop = std::round((defOpticalMidY - pillH * 0.5f) * 2.0f) * 0.5f;

    DWRITE_TEXT_METRICS pm{};
    posLayout->GetMetrics(&pm);
    float posBaseline = posFontSize * 0.85f;
    DWRITE_LINE_METRICS pl{};
    UINT32 cnt = 0;
    if (SUCCEEDED(posLayout->GetLineMetrics(&pl, 1, &cnt)) && cnt >= 1) posBaseline = pl.baseline;

    PosStyle st = getPosStyle(pos, dark);
    ComPtr<ID2D1SolidColorBrush> bgBr, bdBr, fgBr;
    rt->CreateSolidColorBrush(withAlpha(st.bg, alpha), &bgBr);
    rt->CreateSolidColorBrush(withAlpha(st.border, alpha), &bdBr);
    rt->CreateSolidColorBrush(withAlpha(st.fg, alpha), &fgBr);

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
            float right = m.left + m.width + padX;

            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(left, top, right, bot), kRadiusHighlight, kRadiusHighlight), bgBr.Get());
            float ulInset = std::min(2.0f, (right - left) * 0.12f);
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(left + ulInset, bot - 1.4f, right - ulInset, bot), 0.7f, 0.7f), ulBr.Get());
        }
    }
}

void drawEditorialHighlights(ID2D1RenderTarget* rt, IDWriteTextLayout* layout,
                             float originX, float originY, const std::vector<HighlightRange16>& ranges,
                             const UiPalette& pal, float fontSize, bool isCjk, float alpha) {
    drawEditorialHighlightsStyled(rt, layout, originX, originY, ranges, pal.hlBg, pal.hlUnderline, fontSize, isCjk, alpha);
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

    ComPtr<ID2D1StrokeStyle> roundStroke;
    factory->CreateStrokeStyle(
        D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                    D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
        nullptr, 0, &roundStroke);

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

    // Flat cap bar at top of pushpin + needle pointing down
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
                   bool isReturnArrow, bool hovered, const UiPalette& pal, bool dark, float alpha) {
    if (!rt || !wordLayout || chipRect.empty() || alpha <= 0.01f) return;

    ComPtr<ID2D1SolidColorBrush> bgBr, bdBr, fgBr;
    rt->CreateSolidColorBrush(hovered ? withAlpha(pal.lemmaText, (dark ? 0.22f : 0.16f) * alpha) : withAlpha(pal.lemmaBg, alpha), &bgBr);
    rt->CreateSolidColorBrush(hovered ? withAlpha(pal.lemmaText, (dark ? 0.55f : 0.45f) * alpha) : withAlpha(pal.lemmaBorder, alpha), &bdBr);
    rt->CreateSolidColorBrush(withAlpha(pal.lemmaText, alpha), &fgBr);

    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(chipRect.left, chipRect.top, chipRect.right, chipRect.bottom),
                                             kRadiusPill, kRadiusPill);
    rt->FillRoundedRectangle(rr, bgBr.Get());
    rt->DrawRoundedRectangle(rr, bdBr.Get(), 0.75f);

    const float midY = (chipRect.top + chipRect.bottom) * 0.5f;
    const float ax0 = chipRect.left + kLemmaChipPadL, ax1 = ax0 + kLemmaArrowW;

    if (factory) {
        ComPtr<ID2D1StrokeStyle> stroke;
        factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                               D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
                                   nullptr, 0, &stroke);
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
    float baseline = fm.baseline;
    DWRITE_LINE_METRICS lm{};
    UINT32 cnt = 0;
    if (SUCCEEDED(wordLayout->GetLineMetrics(&lm, 1, &cnt)) && cnt >= 1) baseline = lm.baseline;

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

// =============================================================================
// DictTextFormats / DictSenseBlock / BilingualSentenceBlock
// =============================================================================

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

bool DictSenseBlock::buildFromModel(IDWriteFactory* dwrite,
                                    const DictCardModel& model,
                                    IDWriteTextFormat* fmtBadge,
                                    IDWriteTextFormat* fmtDef,
                                    IDWriteTextFormat* fmtMeta,
                                    float availW,
                                    float posGap,
                                    float rowGap,
                                    float lineDef,
                                    float minPosW,
                                    float maxPosW,
                                    float posPad) {
    clear();
    if (!dwrite || !fmtDef || model.blocks.empty()) return false;

    IDWriteTextFormat* metaFmt = fmtMeta ? fmtMeta : fmtBadge;
    const bool multiCards = model.hasMultipleDicts;
    const float cardPadX = multiCards ? 10.0f : 0.0f;
    const float cardPadY = multiCards ? 7.5f : 0.0f;
    const float innerW = std::max(100.0f, availW - cardPadX * 2.0f);

    float y = 0.0f;
    for (size_t bi = 0; bi < model.blocks.size(); ++bi) {
        const auto& vb = model.blocks[bi];
        if (bi > 0) y += 6.0f;

        DictBlockVisual bv;
        bv.blockIndex = vb.blockIndex;
        bv.drawCardBg = multiCards;
        bv.canExpand = vb.canExpand;

        const float cardTop = y;
        y += cardPadY;

        float widestPos = 0.0f;
        for (const auto& ln : vb.lines) {
            if (!ln.pos.empty() && fmtBadge) {
                std::wstring pw = utf8ToWide(ln.pos);
                ComPtr<IDWriteTextLayout> pl;
                dwrite->CreateTextLayout(pw.c_str(), static_cast<UINT32>(pw.size()), fmtBadge, 56.0f, 22.0f, &pl);
                if (pl) {
                    DWRITE_TEXT_METRICS pm{};
                    pl->GetMetrics(&pm);
                    widestPos = std::max(widestPos, std::ceil(pm.width) + posPad);
                }
            }
        }
        bv.posColW = (widestPos > 0.0f) ? std::max(minPosW, std::min(maxPosW, widestPos)) : 0.0f;
        posColW = std::max(posColW, bv.posColW);

        const std::string metaCaption = formatDictBlockMeta(vb);
        const bool inlineSourceOnLastLine = !model.fullExpanded && !vb.canExpand && !metaCaption.empty();

        for (size_t li = 0; li < vb.lines.size(); ++li) {
            const auto& ln = vb.lines[li];
            const bool isLast = (li + 1 == vb.lines.size());
            SenseRowLayout r;
            r.kind = ln.kind;
            r.pos = ln.pos;
            r.posX = cardPadX;

            if (ln.kind == DictLineKind::AppendixHeading) {
                if (li > 0) y += 4.0f;
                r.relX = cardPadX;
                r.relY = y;
                std::wstring hw = utf8ToWide(ln.text);
                dwrite->CreateTextLayout(hw.c_str(), static_cast<UINT32>(hw.size()),
                                         metaFmt ? metaFmt : fmtDef, innerW, 30.0f, &r.defLay);
                DWRITE_TEXT_METRICS dm{};
                if (r.defLay) r.defLay->GetMetrics(&dm);
                r.h = std::max(14.0f, dm.height);
                y += r.h + 2.5f;
            } else {
                const bool isIndented = (ln.kind == DictLineKind::Example || ln.kind == DictLineKind::SubSense);
                if (!ln.pos.empty() && fmtBadge) {
                    std::wstring pw = utf8ToWide(ln.pos);
                    dwrite->CreateTextLayout(pw.c_str(), static_cast<UINT32>(pw.size()), fmtBadge, 56.0f, 22.0f, &r.posLay);
                    r.relX = cardPadX + bv.posColW + posGap;
                } else if (isIndented) {
                    r.relX = cardPadX + 8.0f;
                } else {
                    r.relX = cardPadX;
                }
                r.relY = y;
                const float colW = std::max(80.0f, (cardPadX + innerW) - r.relX);
                std::string lineTxt = ln.text;
                if (isLast && inlineSourceOnLastLine) {
                    lineTxt += "  \xC2\xB7  " + metaCaption;
                }
                std::wstring dw = utf8ToWide(lineTxt);
                dwrite->CreateTextLayout(dw.c_str(), static_cast<UINT32>(dw.size()), fmtDef, colW, 2000.0f, &r.defLay);
                DWRITE_TEXT_METRICS dm{};
                if (r.defLay) r.defLay->GetMetrics(&dm);
                r.h = std::max(!ln.pos.empty() ? lineDef : 16.0f, dm.height);
                y += r.h + (isIndented ? std::max(2.5f, rowGap * 0.6f) : rowGap);
            }
            rows.push_back(r);
            bv.rows.push_back(std::move(r));
        }

        if (vb.canExpand) {
            y += 1.5f;
            bv.hasFooter = true;
            bv.footerY = y;
            std::wstring togW = utf8ToWide(vb.toggleLabel + (vb.expanded ? " \xE2\x96\xB4" : " \xE2\x96\xBE"));
            if (metaFmt) {
                dwrite->CreateTextLayout(togW.c_str(), static_cast<UINT32>(togW.size()), metaFmt, 140.0f, 20.0f, &bv.toggleLay);
            }
            float btnW = 54.0f;
            if (bv.toggleLay) {
                DWRITE_TEXT_METRICS tm{};
                bv.toggleLay->GetMetrics(&tm);
                btnW = std::ceil(tm.width) + 12.0f;
            }
            constexpr float kToggleH = 18.0f;
            bv.toggleRect = { cardPadX + innerW - btnW, y - 1.0f, cardPadX + innerW, y - 1.0f + kToggleH };

            if (!metaCaption.empty() && metaFmt) {
                std::wstring srcW = utf8ToWide(metaCaption);
                float srcMaxW = std::max(60.0f, innerW - btnW - 8.0f);
                dwrite->CreateTextLayout(srcW.c_str(), static_cast<UINT32>(srcW.size()), metaFmt, srcMaxW, 18.0f, &bv.sourceLay);
                if (bv.sourceLay) {
                    ComPtr<IDWriteInlineObject> ellipsis;
                    if (SUCCEEDED(dwrite->CreateEllipsisTrimmingSign(metaFmt, &ellipsis)) && ellipsis) {
                        DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
                        bv.sourceLay->SetTrimming(&trim, ellipsis.Get());
                    }
                }
            }
            y += kToggleH;
        } else if (model.fullExpanded && !metaCaption.empty() && metaFmt) {
            y += 1.5f;
            bv.hasFooter = true;
            bv.footerY = y;
            std::wstring srcW = utf8ToWide(metaCaption);
            dwrite->CreateTextLayout(srcW.c_str(), static_cast<UINT32>(srcW.size()), metaFmt, innerW, 18.0f, &bv.sourceLay);
            if (bv.sourceLay) {
                ComPtr<IDWriteInlineObject> ellipsis;
                if (SUCCEEDED(dwrite->CreateEllipsisTrimmingSign(metaFmt, &ellipsis)) && ellipsis) {
                    DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
                    bv.sourceLay->SetTrimming(&trim, ellipsis.Get());
                }
            }
            y += 18.0f;
        } else if (!bv.rows.empty()) {
            y = std::max(cardTop + cardPadY, y - rowGap);
        }

        y += cardPadY;
        bv.cardRect = { 0.0f, cardTop, availW, y };
        blocks.push_back(std::move(bv));
    }

    totalH = y;
    return !blocks.empty();
}

bool DictSenseBlock::build(IDWriteFactory* dwrite, const DictEntry& dict, const std::string& targetLang,
                           IDWriteTextFormat* fmtBadge, IDWriteTextFormat* fmtDef,
                           float availW, float posGap, float rowGap, float lineDef,
                           float minPosW, float maxPosW, float posPad,
                           size_t maxSenses, bool includeRawFallback) {
    (void)maxSenses; (void)includeRawFallback;
    DictCardModel model = buildDictCardModel(dict, targetLang, UiLang::En, {}, DictCollapsePolicy::CompactPopup);
    return buildFromModel(dwrite, model, fmtBadge, fmtDef, fmtBadge, availW, posGap, rowGap, lineDef, minPosW, maxPosW, posPad);
}

void DictSenseBlock::offsetY(float dy) {
    for (auto& b : blocks) {
        b.cardRect.top += dy;
        b.cardRect.bottom += dy;
        b.footerY += dy;
        b.toggleRect.top += dy;
        b.toggleRect.bottom += dy;
        for (auto& r : b.rows) r.relY += dy;
    }
    for (auto& r : rows) r.relY += dy;
}

int DictSenseBlock::hitTestToggle(float relX, float relY) const {
    for (const auto& b : blocks) {
        if (b.canExpand && !b.toggleRect.empty() && b.toggleRect.contains(relX, relY)) {
            return static_cast<int>(b.blockIndex);
        }
    }
    return -1;
}

void DictSenseBlock::draw(ID2D1RenderTarget* rt, float originX, float originY,
                          float posGap, float fontBadge, float fontDef, float pillH,
                          float minPosW, float posPad, bool dark,
                          const UiPalette& pal, int hoveredToggleBlock) const {
    if (!rt) return;
    (void)posGap;
    ComPtr<ID2D1SolidColorBrush> primaryBr, secBr, mutedBr, accentTxtBr, accentSoftBr, softCardBr;
    rt->CreateSolidColorBrush(pal.textPrimary, &primaryBr);
    rt->CreateSolidColorBrush(pal.textSecondary, &secBr);
    rt->CreateSolidColorBrush(pal.textMuted, &mutedBr);
    rt->CreateSolidColorBrush(pal.accentText, &accentTxtBr);
    rt->CreateSolidColorBrush(pal.accentSoft, &accentSoftBr);
    D2D1_COLOR_F cardCol = dark ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.055f) : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.032f);
    rt->CreateSolidColorBrush(cardCol, &softCardBr);

    for (const auto& b : blocks) {
        if (b.drawCardBg && !b.cardRect.empty()) {
            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                D2D1::RectF(originX + b.cardRect.left, originY + b.cardRect.top,
                            originX + b.cardRect.right, originY + b.cardRect.bottom),
                9.0f, 9.0f);
            rt->FillRoundedRectangle(rr, softCardBr.Get());
        }
        for (const auto& r : b.rows) {
            float y = originY + r.relY;
            if (!r.pos.empty() && r.posLay) {
                DWRITE_TEXT_METRICS pm{};
                r.posLay->GetMetrics(&pm);
                float pw = std::min(b.posColW, std::max(minPosW, std::ceil(pm.width) + posPad));
                drawAlignedPosBadge(rt, r.pos, r.posLay.Get(), fontBadge, r.defLay.Get(), fontDef,
                                    originX + r.posX, y, pw, pillH, dark, 1.0f);
            }
            if (r.defLay) {
                ID2D1Brush* useBr = primaryBr.Get();
                if (r.kind == DictLineKind::Example || r.kind == DictLineKind::SubSense) useBr = secBr.Get();
                else if (r.kind == DictLineKind::AppendixHeading || r.kind == DictLineKind::MetaNote) useBr = mutedBr.Get();
                rt->DrawTextLayout(D2D1::Point2F(originX + r.relX, y), r.defLay.Get(), useBr);
            }
        }
        if (b.hasFooter) {
            float fx = originX + (b.drawCardBg ? 10.0f : 0.0f);
            if (b.sourceLay) {
                rt->DrawTextLayout(D2D1::Point2F(fx, originY + b.footerY), b.sourceLay.Get(), mutedBr.Get());
            }
            if (b.canExpand && !b.toggleRect.empty()) {
                D2D1_RECT_F tr = D2D1::RectF(originX + b.toggleRect.left, originY + b.toggleRect.top,
                                             originX + b.toggleRect.right, originY + b.toggleRect.bottom);
                if (hoveredToggleBlock == static_cast<int>(b.blockIndex)) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(tr, kRadiusPill, kRadiusPill), accentSoftBr.Get());
                }
                if (b.toggleLay) {
                    DWRITE_TEXT_METRICS tm{};
                    b.toggleLay->GetMetrics(&tm);
                    float tx = tr.left + ((tr.right - tr.left) - tm.width) * 0.5f;
                    float ty = tr.top + ((tr.bottom - tr.top) - tm.height) * 0.5f;
                    rt->DrawTextLayout(D2D1::Point2F(tx, ty), b.toggleLay.Get(), accentTxtBr.Get());
                }
            }
        }
    }
}

void DictSenseBlock::draw(ID2D1RenderTarget* rt, float originX, float originY,
                          float posGap, float fontBadge, float fontDef, float pillH,
                          float minPosW, float posPad, bool dark, ID2D1Brush* defBr) const {
    (void)defBr;
    draw(rt, originX, originY, posGap, fontBadge, fontDef, pillH, minPosW, posPad, dark, getPalette(dark), -1);
}

namespace {

constexpr float kSentenceBoxPadX = 14.0f;
constexpr float kSentenceBoxPadY = 12.0f;

std::string extractCleanSpeakText(const std::string& fullUtf8, const std::vector<TextSpan>& spans, bool isCjk) {
    std::string out;
    for (const auto& sp : spans) {
        if (sp.start >= fullUtf8.size() || sp.length == 0) continue;
        std::string piece = trimAscii(fullUtf8.substr(sp.start, std::min(sp.length, fullUtf8.size() - sp.start)));
        if (piece.empty()) continue;
        if (!out.empty() && !isCjk) out.push_back(' ');
        out += piece;
    }
    return out;
}

uint32_t decodeUtf16CodepointAt(const std::wstring& w, uint32_t& idx, uint32_t& outLen) {
    outLen = 1;
    if (idx >= w.size()) return 0;
    wchar_t c = w[idx];
    if (c >= 0xD800 && c <= 0xDBFF && idx + 1 < w.size() && w[idx + 1] >= 0xDC00 && w[idx + 1] <= 0xDFFF) {
        outLen = 2;
        return 0x10000u + ((static_cast<uint32_t>(c - 0xD800) << 10) | static_cast<uint32_t>(w[idx + 1] - 0xDC00));
    }
    if (c >= 0xDC00 && c <= 0xDFFF && idx > 0 && w[idx - 1] >= 0xD800 && w[idx - 1] <= 0xDBFF) {
        --idx;
        outLen = 2;
        return 0x10000u + ((static_cast<uint32_t>(w[idx] - 0xD800) << 10) | static_cast<uint32_t>(c - 0xDC00));
    }
    return static_cast<uint32_t>(c);
}

bool isWordCoreCp(uint32_t cp) {
    return isUnicodeLetterCp(cp) || (cp >= '0' && cp <= '9');
}

bool isWordJoinerCp(uint32_t cp) {
    return cp == '-' || cp == '\'' || cp == 0x2019 || cp == '_';
}

HighlightRange16 extractFallbackTokenRange16(const std::wstring& wide, uint32_t pos16) {
    if (wide.empty() || pos16 >= wide.size()) return {};
    uint32_t cur = pos16, cpLen = 1;
    uint32_t cp = decodeUtf16CodepointAt(wide, cur, cpLen);
    if (!isWordCoreCp(cp)) return {};

    if (isCjkIdeographCp(cp)) {
        return { cur, cpLen };
    }
    if (isKanaCp(cp)) {
        uint32_t s = cur, e = cur + cpLen;
        while (s > 0) {
            uint32_t p = s - 1, pl = 1;
            uint32_t c = decodeUtf16CodepointAt(wide, p, pl);
            if (!isKanaCp(c)) break;
            s = p;
        }
        while (e < wide.size()) {
            uint32_t p = e, pl = 1;
            uint32_t c = decodeUtf16CodepointAt(wide, p, pl);
            if (!isKanaCp(c)) break;
            e = p + pl;
        }
        return { s, e - s };
    }
    if (isHangulCp(cp)) {
        uint32_t s = cur, e = cur + cpLen;
        while (s > 0) {
            uint32_t p = s - 1, pl = 1;
            uint32_t c = decodeUtf16CodepointAt(wide, p, pl);
            if (!isHangulCp(c)) break;
            s = p;
        }
        while (e < wide.size()) {
            uint32_t p = e, pl = 1;
            uint32_t c = decodeUtf16CodepointAt(wide, p, pl);
            if (!isHangulCp(c)) break;
            e = p + pl;
        }
        return { s, e - s };
    }

    auto isLatinTokCp = [](uint32_t c) {
        return (isWordCoreCp(c) && !isCjkIdeographCp(c) && !isKanaCp(c) && !isHangulCp(c)) || isWordJoinerCp(c);
    };
    uint32_t s = cur, e = cur + cpLen;
    while (s > 0) {
        uint32_t p = s - 1, pl = 1;
        uint32_t c = decodeUtf16CodepointAt(wide, p, pl);
        if (!isLatinTokCp(c)) break;
        s = p;
    }
    while (e < wide.size()) {
        uint32_t p = e, pl = 1;
        uint32_t c = decodeUtf16CodepointAt(wide, p, pl);
        if (!isLatinTokCp(c)) break;
        e = p + pl;
    }
    while (s < e) {
        uint32_t p = s, pl = 1;
        if (!isWordJoinerCp(decodeUtf16CodepointAt(wide, p, pl))) break;
        s = p + pl;
    }
    while (e > s) {
        uint32_t p = e - 1, pl = 1;
        if (!isWordJoinerCp(decodeUtf16CodepointAt(wide, p, pl))) break;
        e = p;
    }
    return (e > s) ? HighlightRange16{ s, e - s } : HighlightRange16{};
}

std::vector<HighlightRange16> subtractRanges16(const std::vector<HighlightRange16>& base,
                                               const std::vector<HighlightRange16>& cut) {
    if (base.empty() || cut.empty()) return base;
    std::vector<HighlightRange16> cur = base;
    for (const auto& c : cut) {
        if (c.length == 0) continue;
        const uint32_t cs = c.start, ce = c.start + c.length;
        std::vector<HighlightRange16> next;
        next.reserve(cur.size() + 1);
        for (const auto& b : cur) {
            if (b.length == 0) continue;
            const uint32_t bs = b.start, be = b.start + b.length;
            if (ce <= bs || cs >= be) {
                next.push_back(b);
            } else {
                if (cs > bs) next.push_back({ bs, cs - bs });
                if (ce < be) next.push_back({ ce, be - ce });
            }
        }
        cur = std::move(next);
        if (cur.empty()) break;
    }
    return cur;
}

} // namespace

void BilingualSentenceBlock::clear() {
    enLay.Reset(); zhLay.Reset();
    enWide.clear(); zhWide.clear();
    enHl.clear(); zhHl.clear();
    alignRanges.clear();
    srcIsCjk = trIsCjk = false;
    enRelY = zhRelY = boxH = 0.0f;
    speakerRelRect = {};
}

bool BilingualSentenceBlock::build(IDWriteFactory* dwrite, const HighlightedText& sentence,
                                   const HighlightedText& translation,
                                   IDWriteTextFormat* fmtSentEn, IDWriteTextFormat* fmtSentZh,
                                   float fontSentEn, float lineSentEn, float lineSentZh,
                                   float boxW, float spkSize, float spkRightInset, float spkGap,
                                   const std::vector<WordAlignment>& alignments) {
    clear();
    if (!dwrite || (sentence.text.empty() && translation.text.empty())) return false;

    const float innerW = boxW - kSentenceBoxPadX * 2.0f;
    float innerY = kSentenceBoxPadY;
    const bool hasEn = !sentence.text.empty(), hasZh = !translation.text.empty();

    if (hasEn) {
        enRelY = innerY;
        const float spkRight = boxW - spkRightInset;
        const float spkLeft = spkRight - spkSize;
        const float enMaxW = std::max(120.0f, (spkLeft - spkGap) - kSentenceBoxPadX);
        srcIsCjk = isCjkDominantUtf8(sentence.text);
        enWide = utf8ToWide(sentence.text);
        dwrite->CreateTextLayout(enWide.c_str(), static_cast<UINT32>(enWide.size()),
                                 srcIsCjk ? fmtSentZh : fmtSentEn, enMaxW, 600.0f, &enLay);
        enHl = buildCleanHighlightRanges16(sentence.text, sentence.highlights);
        float enH = srcIsCjk ? lineSentZh : lineSentEn;
        if (enLay) {
            for (const auto& r : enHl) enLay->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, { r.start, r.length });
            DWRITE_TEXT_METRICS m{};
            enLay->GetMetrics(&m);
            enH = m.height;
        }
        float enMidY = enRelY + getOpticalMidOffset(enLay.Get(), fontSentEn, 0.35f);
        speakerRelRect = { spkLeft, enMidY - spkSize * 0.5f, spkRight, enMidY + spkSize * 0.5f };
        innerY = std::max(enRelY + enH, speakerRelRect.bottom);
        if (hasZh) innerY += 10.0f;
    }

    if (hasZh) {
        zhRelY = innerY;
        trIsCjk = isCjkDominantUtf8(translation.text);
        zhWide = utf8ToWide(translation.text);
        dwrite->CreateTextLayout(zhWide.c_str(), static_cast<UINT32>(zhWide.size()),
                                 trIsCjk ? fmtSentZh : fmtSentEn, innerW, 600.0f, &zhLay);
        zhHl = buildCleanHighlightRanges16(translation.text, translation.highlights);
        if (zhLay) {
            for (const auto& r : zhHl) zhLay->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, { r.start, r.length });
            DWRITE_TEXT_METRICS m{};
            zhLay->GetMetrics(&m);
            innerY += m.height;
        }
    }

    if (hasEn && hasZh && !alignments.empty()) {
        alignRanges.reserve(alignments.size());
        for (const auto& a : alignments) {
            AlignmentRange16 ar;
            ar.srcRanges = buildCleanHighlightRanges16(sentence.text, a.sourceSpans);
            ar.trRanges = buildCleanHighlightRanges16(translation.text, a.translationSpans);
            if (ar.srcRanges.empty() || ar.trRanges.empty()) continue;
            ar.srcSpeakText = extractCleanSpeakText(sentence.text, a.sourceSpans, srcIsCjk);
            ar.trSpeakText = extractCleanSpeakText(translation.text, a.translationSpans, trIsCjk);
            if (!ar.srcSpeakText.empty() || !ar.trSpeakText.empty()) {
                alignRanges.push_back(std::move(ar));
            }
        }
    }

    boxH = innerY + kSentenceBoxPadY;
    return true;
}

SentenceWordHover BilingualSentenceBlock::hitTest(float relX, float relY) const {
    if (boxH <= 4.0f || relX < 0.0f || relY < 0.0f || relY > boxH) return {};
    if (!speakerRelRect.empty() && speakerRelRect.contains(relX, relY)) return {};

    auto testSide = [&](IDWriteTextLayout* lay, const std::wstring& wide, float textY, SentenceSide side) -> SentenceWordHover {
        if (!lay || wide.empty()) return {};
        const float lx = relX - kSentenceBoxPadX;
        const float ly = relY - textY;
        if (lx < -2.0f || ly < -2.0f) return {};

        BOOL isTrailing = FALSE, isInside = FALSE;
        DWRITE_HIT_TEST_METRICS htm{};
        if (FAILED(lay->HitTestPoint(lx, ly, &isTrailing, &isInside, &htm)) || !isInside) return {};
        if (htm.textPosition >= wide.size()) return {};
        if (ly < htm.top - 1.5f || ly > htm.top + htm.height + 1.5f ||
            lx < htm.left - 1.5f || lx > htm.left + htm.width + 1.5f) {
            return {};
        }

        const uint32_t pos = htm.textPosition;
        int bestIdx = -1;
        uint32_t bestSpanLen = 0xFFFFFFFFu;
        for (size_t i = 0; i < alignRanges.size(); ++i) {
            const auto& ranges = (side == SentenceSide::Source) ? alignRanges[i].srcRanges : alignRanges[i].trRanges;
            bool hit = false;
            uint32_t totalLen = 0;
            for (const auto& r : ranges) {
                totalLen += r.length;
                if (pos >= r.start && pos < r.start + r.length) hit = true;
            }
            if (hit && totalLen < bestSpanLen) {
                bestSpanLen = totalLen;
                bestIdx = static_cast<int>(i);
            }
        }
        if (bestIdx >= 0) {
            const auto& ar = alignRanges[static_cast<size_t>(bestIdx)];
            return SentenceWordHover{
                bestIdx,
                side,
                {},
                (side == SentenceSide::Source) ? ar.srcSpeakText : ar.trSpeakText
            };
        }

        HighlightRange16 fb = extractFallbackTokenRange16(wide, pos);
        if (fb.length > 0 && fb.start + fb.length <= wide.size()) {
            std::string speak = trimAscii(wideToUtf8(wide.substr(fb.start, fb.length)));
            if (!speak.empty()) {
                return SentenceWordHover{ -1, side, fb, std::move(speak) };
            }
        }
        return {};
    };

    if (auto h = testSide(enLay.Get(), enWide, enRelY, SentenceSide::Source); h.active()) return h;
    if (auto h = testSide(zhLay.Get(), zhWide, zhRelY, SentenceSide::Translation); h.active()) return h;
    return {};
}

bool BilingualSentenceBlock::getAlignmentCenterRel(size_t alignIdx, SentenceSide side,
                                                   float& outRelX, float& outRelY) const {
    if (alignIdx >= alignRanges.size()) return false;
    IDWriteTextLayout* lay = (side == SentenceSide::Source) ? enLay.Get() : zhLay.Get();
    const float textY = (side == SentenceSide::Source) ? enRelY : zhRelY;
    const auto& ranges = (side == SentenceSide::Source) ? alignRanges[alignIdx].srcRanges : alignRanges[alignIdx].trRanges;
    if (!lay || ranges.empty() || ranges[0].length == 0) return false;

    UINT32 count = 0;
    lay->HitTestTextRange(ranges[0].start, ranges[0].length, 0.0f, 0.0f, nullptr, 0, &count);
    if (count == 0) return false;
    std::vector<DWRITE_HIT_TEST_METRICS> metrics(count);
    if (FAILED(lay->HitTestTextRange(ranges[0].start, ranges[0].length, 0.0f, 0.0f, metrics.data(), count, &count)) || count == 0) {
        return false;
    }
    outRelX = kSentenceBoxPadX + metrics[0].left + metrics[0].width * 0.5f;
    outRelY = textY + metrics[0].top + metrics[0].height * 0.5f;
    return true;
}

void BilingualSentenceBlock::draw(ID2D1Factory* factory, ID2D1RenderTarget* rt,
                                  float boxX, float boxY, float boxW,
                                  float fontSentEn, float fontSentZh,
                                  const UiPalette& pal, float alpha,
                                  bool hoveredSpeaker, bool pulsingSpeaker, float pulsePhase,
                                  RectF* outSpeakerRect,
                                  const SentenceWordHover* hover) const {
    if (!rt || boxH <= 4.0f) return;

    ComPtr<ID2D1SolidColorBrush> ibg, ibd, secBr, priBr, hlBr, hoverHlBr;
    rt->CreateSolidColorBrush(withAlpha(pal.insetBg, alpha), &ibg);
    rt->CreateSolidColorBrush(withAlpha(pal.insetBorder, alpha), &ibd);
    rt->CreateSolidColorBrush(withAlpha(pal.textSecondary, alpha), &secBr);
    rt->CreateSolidColorBrush(withAlpha(pal.textPrimary, alpha), &priBr);
    rt->CreateSolidColorBrush(withAlpha(pal.hlText, alpha), &hlBr);
    rt->CreateSolidColorBrush(withAlpha(pal.hlHoverText, alpha), &hoverHlBr);

    D2D1_ROUNDED_RECT srr = D2D1::RoundedRect(D2D1::RectF(boxX, boxY, boxX + boxW, boxY + boxH), kRadiusInset, kRadiusInset);
    rt->FillRoundedRectangle(srr, ibg.Get());
    rt->DrawRoundedRectangle(srr, ibd.Get(), 1.0f);

    std::vector<HighlightRange16> hoverEnRanges, hoverZhRanges;
    bool hoverIsAligned = false;
    if (hover && hover->alignIdx >= 0 && static_cast<size_t>(hover->alignIdx) < alignRanges.size()) {
        hoverEnRanges = alignRanges[static_cast<size_t>(hover->alignIdx)].srcRanges;
        hoverZhRanges = alignRanges[static_cast<size_t>(hover->alignIdx)].trRanges;
        hoverIsAligned = true;
    } else if (hover && hover->fallbackRange.length > 0) {
        if (hover->side == SentenceSide::Source) hoverEnRanges.push_back(hover->fallbackRange);
        else if (hover->side == SentenceSide::Translation) hoverZhRanges.push_back(hover->fallbackRange);
    }

    const float tx = boxX + kSentenceBoxPadX;
    auto drawHighlighted = [&](IDWriteTextLayout* lay,
                               const std::vector<HighlightRange16>& baseHl,
                               const std::vector<HighlightRange16>& hoverHl,
                               float y, float fontSz, bool isCjk, ID2D1Brush* baseBr) {
        if (!lay) return;
        std::vector<HighlightRange16> visibleBase = subtractRanges16(baseHl, hoverHl);
        if (!visibleBase.empty()) {
            drawEditorialHighlightsStyled(rt, lay, tx, y, visibleBase, pal.hlBg, pal.hlUnderline, fontSz, isCjk, alpha);
        }
        if (!hoverHl.empty()) {
            const float hoverBgMul = hoverIsAligned ? 1.0f : 0.65f;
            const float hoverUlMul = hoverIsAligned ? 1.0f : 0.55f;
            drawEditorialHighlightsStyled(rt, lay, tx, y, hoverHl,
                                          withAlpha(pal.hlHoverBg, hoverBgMul),
                                          withAlpha(pal.hlHoverUnderline, hoverUlMul),
                                          fontSz, isCjk, alpha);
        }
        for (const auto& r : visibleBase) lay->SetDrawingEffect(hlBr.Get(), { r.start, r.length });
        for (const auto& r : hoverHl) lay->SetDrawingEffect(hoverHlBr.Get(), { r.start, r.length });
        rt->DrawTextLayout(D2D1::Point2F(tx, y), lay, baseBr);
        if (!visibleBase.empty() || !hoverHl.empty()) lay->SetDrawingEffect(nullptr, { 0, 0xFFFFFFFFu });
    };

    drawHighlighted(enLay.Get(), enHl, hoverEnRanges, boxY + enRelY, fontSentEn, srcIsCjk, secBr.Get());
    if (!speakerRelRect.empty()) {
        RectF absSpk{ boxX + speakerRelRect.left, boxY + speakerRelRect.top,
                      boxX + speakerRelRect.right, boxY + speakerRelRect.bottom };
        if (outSpeakerRect) *outSpeakerRect = absSpk;
        if (alpha > 0.15f) {
            UiPalette fadedPal = pal;
            fadedPal.textMuted = withAlpha(pal.textMuted, alpha);
            fadedPal.accent = withAlpha(pal.accent, alpha);
            fadedPal.controlHover = withAlpha(pal.controlHover, alpha);
            drawSpeakerGlyph(factory, rt, absSpk, hoveredSpeaker, pulsingSpeaker, pulsePhase, fadedPal);
        }
    }
    drawHighlighted(zhLay.Get(), zhHl, hoverZhRanges, boxY + zhRelY, fontSentZh, trIsCjk, priBr.Get());
}

} // namespace ui
} // namespace hoverdict
