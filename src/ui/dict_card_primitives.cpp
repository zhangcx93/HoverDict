#include "ui/dict_card_primitives.h"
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

void drawEditorialHighlights(ID2D1RenderTarget* rt, IDWriteTextLayout* layout,
                             float originX, float originY, const std::vector<HighlightRange16>& ranges,
                             const UiPalette& pal, float fontSize, bool isCjk, float alpha) {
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
    rt->CreateSolidColorBrush(withAlpha(pal.hlBg, alpha), &bgBr);
    rt->CreateSolidColorBrush(withAlpha(pal.hlUnderline, alpha), &ulBr);
    if (!bgBr || !ulBr) return;

    const float padX = isCjk ? 1.2f : 1.6f;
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

bool DictSenseBlock::build(IDWriteFactory* dwrite, const DictEntry& dict, const std::string& targetLang,
                           IDWriteTextFormat* fmtBadge, IDWriteTextFormat* fmtDef,
                           float availW, float posGap, float rowGap, float lineDef,
                           float minPosW, float maxPosW, float posPad,
                           size_t maxSenses, bool includeRawFallback) {
    clear();
    if (!dwrite || !fmtDef) return false;
    const bool preferEn = !isChineseTargetLanguage(targetLang) && !dict.enSenses.empty();
    const auto& active = preferEn ? dict.enSenses : dict.senses;

    if (!active.empty()) {
        const size_t cnt = std::min(active.size(), maxSenses);
        float widest = 0.0f;
        std::vector<ComPtr<IDWriteTextLayout>> posLays(cnt);
        for (size_t i = 0; i < cnt; ++i) {
            if (!active[i].pos.empty() && fmtBadge) {
                std::wstring pw = utf8ToWide(active[i].pos);
                dwrite->CreateTextLayout(pw.c_str(), static_cast<UINT32>(pw.size()), fmtBadge, 56.0f, 22.0f, &posLays[i]);
                if (posLays[i]) {
                    DWRITE_TEXT_METRICS pm{};
                    posLays[i]->GetMetrics(&pm);
                    widest = std::max(widest, std::ceil(pm.width) + posPad);
                }
            }
        }
        posColW = (widest > 0.0f) ? std::max(minPosW, std::min(maxPosW, widest)) : 0.0f;
        const float defColW = (posColW > 0.0f) ? (availW - posColW - posGap) : availW;

        float y = 0.0f;
        for (size_t i = 0; i < cnt; ++i) {
            SenseRowLayout r;
            r.pos = active[i].pos;
            r.posLay = posLays[i];
            r.relY = y;
            std::wstring dw = utf8ToWide(active[i].zh);
            dwrite->CreateTextLayout(dw.c_str(), static_cast<UINT32>(dw.size()), fmtDef, defColW, 600.0f, &r.defLay);
            DWRITE_TEXT_METRICS dm{};
            if (r.defLay) r.defLay->GetMetrics(&dm);
            r.h = std::max(lineDef, dm.height);
            y += r.h + rowGap;
            rows.push_back(std::move(r));
        }
        totalH = (y > rowGap) ? (y - rowGap) : 0.0f;
        return true;
    }

    if (includeRawFallback && !dict.rawFallback.empty()) {
        SenseRowLayout r;
        std::wstring rw = utf8ToWide(dict.rawFallback);
        dwrite->CreateTextLayout(rw.c_str(), static_cast<UINT32>(rw.size()), fmtDef, availW, 800.0f, &r.defLay);
        DWRITE_TEXT_METRICS dm{};
        if (r.defLay) r.defLay->GetMetrics(&dm);
        r.h = std::max(lineDef, dm.height);
        totalH = r.h;
        rows.push_back(std::move(r));
        return true;
    }
    return false;
}

void DictSenseBlock::draw(ID2D1RenderTarget* rt, float originX, float originY,
                          float posGap, float fontBadge, float fontDef, float pillH,
                          float minPosW, float posPad, bool dark, ID2D1Brush* defBr) const {
    if (!rt) return;
    const float defRailX = (posColW > 0.0f) ? (originX + posColW + posGap) : originX;
    for (const auto& r : rows) {
        float y = originY + r.relY;
        if (!r.pos.empty() && r.posLay) {
            DWRITE_TEXT_METRICS pm{};
            r.posLay->GetMetrics(&pm);
            float pw = std::min(posColW, std::max(minPosW, std::ceil(pm.width) + posPad));
            drawAlignedPosBadge(rt, r.pos, r.posLay.Get(), fontBadge, r.defLay.Get(), fontDef,
                                originX, y, pw, pillH, dark, 1.0f);
        }
        if (r.defLay) rt->DrawTextLayout(D2D1::Point2F(defRailX, y), r.defLay.Get(), defBr);
    }
}

void BilingualSentenceBlock::clear() {
    enLay.Reset(); zhLay.Reset();
    enHl.clear(); zhHl.clear();
    srcIsCjk = trIsCjk = false;
    enRelY = zhRelY = boxH = 0.0f;
    speakerRelRect = {};
}

bool BilingualSentenceBlock::build(IDWriteFactory* dwrite, const HighlightedText& sentence,
                                   const HighlightedText& translation,
                                   IDWriteTextFormat* fmtSentEn, IDWriteTextFormat* fmtSentZh,
                                   float fontSentEn, float lineSentEn, float lineSentZh,
                                   float boxW, float spkSize, float spkRightInset, float spkGap) {
    clear();
    if (!dwrite || (sentence.text.empty() && translation.text.empty())) return false;

    constexpr float kBoxPadX = 14.0f, kBoxPadY = 12.0f;
    const float innerW = boxW - kBoxPadX * 2.0f;
    float innerY = kBoxPadY;
    const bool hasEn = !sentence.text.empty(), hasZh = !translation.text.empty();

    if (hasEn) {
        enRelY = innerY;
        const float spkRight = boxW - spkRightInset;
        const float spkLeft = spkRight - spkSize;
        const float enMaxW = std::max(120.0f, (spkLeft - spkGap) - kBoxPadX);
        srcIsCjk = isCjkDominantUtf8(sentence.text);
        std::wstring enW = utf8ToWide(sentence.text);
        dwrite->CreateTextLayout(enW.c_str(), static_cast<UINT32>(enW.size()),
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
        std::wstring zhW = utf8ToWide(translation.text);
        dwrite->CreateTextLayout(zhW.c_str(), static_cast<UINT32>(zhW.size()),
                                 trIsCjk ? fmtSentZh : fmtSentEn, innerW, 600.0f, &zhLay);
        zhHl = buildCleanHighlightRanges16(translation.text, translation.highlights);
        if (zhLay) {
            for (const auto& r : zhHl) zhLay->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, { r.start, r.length });
            DWRITE_TEXT_METRICS m{};
            zhLay->GetMetrics(&m);
            innerY += m.height;
        }
    }

    boxH = innerY + kBoxPadY;
    return true;
}

void BilingualSentenceBlock::draw(ID2D1Factory* factory, ID2D1RenderTarget* rt,
                                  float boxX, float boxY, float boxW,
                                  float fontSentEn, float fontSentZh,
                                  const UiPalette& pal, float alpha,
                                  bool hoveredSpeaker, bool pulsingSpeaker, float pulsePhase,
                                  RectF* outSpeakerRect) const {
    if (!rt || boxH <= 4.0f) return;

    ComPtr<ID2D1SolidColorBrush> ibg, ibd, secBr, priBr, hlBr;
    rt->CreateSolidColorBrush(withAlpha(pal.insetBg, alpha), &ibg);
    rt->CreateSolidColorBrush(withAlpha(pal.insetBorder, alpha), &ibd);
    rt->CreateSolidColorBrush(withAlpha(pal.textSecondary, alpha), &secBr);
    rt->CreateSolidColorBrush(withAlpha(pal.textPrimary, alpha), &priBr);
    rt->CreateSolidColorBrush(withAlpha(pal.hlText, alpha), &hlBr);

    D2D1_ROUNDED_RECT srr = D2D1::RoundedRect(D2D1::RectF(boxX, boxY, boxX + boxW, boxY + boxH), kRadiusInset, kRadiusInset);
    rt->FillRoundedRectangle(srr, ibg.Get());
    rt->DrawRoundedRectangle(srr, ibd.Get(), 1.0f);

    const float tx = boxX + 14.0f;
    auto drawHighlighted = [&](IDWriteTextLayout* lay, const std::vector<HighlightRange16>& hl,
                               float y, float fontSz, bool isCjk, ID2D1Brush* baseBr) {
        if (!lay) return;
        drawEditorialHighlights(rt, lay, tx, y, hl, pal, fontSz, isCjk, alpha);
        for (const auto& r : hl) lay->SetDrawingEffect(hlBr.Get(), { r.start, r.length });
        rt->DrawTextLayout(D2D1::Point2F(tx, y), lay, baseBr);
        if (!hl.empty()) lay->SetDrawingEffect(nullptr, { 0, 0xFFFFFFFFu });
    };

    drawHighlighted(enLay.Get(), enHl, boxY + enRelY, fontSentEn, srcIsCjk, secBr.Get());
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
    drawHighlighted(zhLay.Get(), zhHl, boxY + zhRelY, fontSentZh, trIsCjk, priBr.Get());
}

} // namespace ui
} // namespace hoverdict
