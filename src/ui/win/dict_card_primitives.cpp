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
                float w = measureTextWidth(dwrite, fmtBadge, utf8ToWide(ln.pos), 56.0f);
                if (w > 0.0f) widestPos = std::max(widestPos, w + posPad);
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
                if (isLast && inlineSourceOnLastLine) lineTxt += "  \xC2\xB7  " + metaCaption;
                std::wstring dw = utf8ToWide(lineTxt);
                dwrite->CreateTextLayout(dw.c_str(), static_cast<UINT32>(dw.size()), fmtDef, colW, 2000.0f, &r.defLay);
                DWRITE_TEXT_METRICS dm{};
                if (r.defLay) r.defLay->GetMetrics(&dm);
                r.h = std::max(!ln.pos.empty() ? lineDef : 16.0f, dm.height);
                y += r.h + (isIndented ? std::max(2.5f, rowGap * 0.6f) : rowGap);
            }
            bv.rows.push_back(std::move(r));
        }

        auto makeTrimmedSource = [&](float maxW) {
            if (metaCaption.empty() || !metaFmt) return;
            std::wstring srcW = utf8ToWide(metaCaption);
            dwrite->CreateTextLayout(srcW.c_str(), static_cast<UINT32>(srcW.size()), metaFmt, maxW, 18.0f, &bv.sourceLay);
            applyEllipsisTrimming(dwrite, metaFmt, bv.sourceLay.Get());
        };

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
            makeTrimmedSource(std::max(60.0f, innerW - btnW - 8.0f));
            y += kToggleH;
        } else if (model.fullExpanded && !metaCaption.empty() && metaFmt) {
            y += 1.5f;
            bv.hasFooter = true;
            bv.footerY = y;
            makeTrimmedSource(innerW);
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

void DictSenseBlock::offsetY(float dy) {
    for (auto& b : blocks) {
        b.cardRect.top += dy;
        b.cardRect.bottom += dy;
        b.footerY += dy;
        b.toggleRect.top += dy;
        b.toggleRect.bottom += dy;
        for (auto& r : b.rows) r.relY += dy;
    }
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
                          float fontBadge, float fontDef, float pillH,
                          float minPosW, float posPad, bool dark,
                          const UiPalette& pal, int hoveredToggleBlock) const {
    if (!rt) return;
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

} // namespace ui
} // namespace hoverdict
