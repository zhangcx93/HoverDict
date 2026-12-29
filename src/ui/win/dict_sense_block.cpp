#include "ui/win/dict_card_primitives.h"
#include "ui/win/d2d_surface.h"
#include "ui/theme_tokens.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace hoverdict {
namespace ui {

namespace {

constexpr float kSenseNumColW = 16.5f;
constexpr float kSenseNumGap  = 5.5f;
constexpr float kSenseNumBox  = 16.0f;

void setRangeWeight(IDWriteTextLayout* lay, UINT32 len, DWRITE_FONT_WEIGHT weight) {
    if (lay && len > 0) lay->SetFontWeight(weight, DWRITE_TEXT_RANGE{ 0, len });
}

void setRangeSizeAndLine(IDWriteTextLayout* lay, UINT32 len, float fontSize, float lineH) {
    if (!lay || len == 0) return;
    lay->SetFontSize(fontSize, DWRITE_TEXT_RANGE{ 0, len });
    if (lineH > 0.0f) {
        lay->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, lineH, lineH * 0.80f);
    }
}

bool isChildSenseKind(DictLineKind k) {
    return k == DictLineKind::Example || k == DictLineKind::SubSense;
}

} // namespace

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
    const float baseDefSz = std::max(12.0f, fmtDef->GetFontSize());
    const float metaSz = metaFmt ? std::max(10.0f, metaFmt->GetFontSize()) : 11.0f;
    const float secDefSz = std::max(11.5f, baseDefSz - 0.8f);
    const float secDefLineH = std::max(17.0f, lineDef - 2.5f);
    const float exFontSz = std::max(11.5f, baseDefSz - 1.0f);
    const float exTransSz = std::max(11.2f, exFontSz - 0.3f);
    const float exLineH = std::max(16.5f, lineDef - 3.5f);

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
        bv.expanded = vb.expanded;

        const float cardTop = y;
        y += cardPadY;

        float widestPos = 0.0f;
        auto accumPosW = [&](const std::vector<DictViewLine>& list) {
            for (const auto& ln : list) {
                if (!ln.pos.empty() && fmtBadge) {
                    float w = measureTextWidth(dwrite, fmtBadge, utf8ToWide(ln.pos), 56.0f);
                    if (w > 0.0f) widestPos = std::max(widestPos, w + posPad);
                }
            }
        };
        accumPosW(vb.lines);
        accumPosW(vb.reelLines);
        bv.posColW = (widestPos > 0.0f) ? std::max(minPosW, std::min(maxPosW, widestPos)) : 0.0f;
        bv.numColW = vb.hasSenseNumbers ? kSenseNumColW : 0.0f;
        posColW = std::max(posColW, bv.posColW);

        const std::string metaCaption = formatDictBlockMeta(vb);
        const bool inlineSourceOnLastLine = !model.fullExpanded && !vb.canExpand && !metaCaption.empty();
        const bool singleLineCollapsed = !model.fullExpanded && vb.canExpand && !vb.expanded;
        const float defBaseX = cardPadX + ((bv.posColW > 0.0f) ? (bv.posColW + posGap) : 0.0f);
        const float textColX = defBaseX + ((bv.numColW > 0.0f) ? (bv.numColW + kSenseNumGap) : 0.0f);
        bool inAppendix = false;

        auto buildCollapsedRow = [&](const DictViewLine& ln, float rowRelY, SenseRowLayout& r) {
            r.kind = ln.kind;
            r.pos = ln.pos;
            r.senseNum = ln.senseNum;
            r.posX = cardPadX;
            r.numX = defBaseX;
            r.relX = textColX;
            r.relY = rowRelY;
            r.h = lineDef;

            if (!ln.pos.empty() && fmtBadge) {
                std::wstring pw = utf8ToWide(ln.pos);
                dwrite->CreateTextLayout(pw.c_str(), static_cast<UINT32>(pw.size()), fmtBadge, 56.0f, 22.0f, &r.posLay);
            }
            if (!ln.senseNum.empty() && fmtBadge) {
                std::wstring nw = utf8ToWide(ln.senseNum);
                dwrite->CreateTextLayout(nw.c_str(), static_cast<UINT32>(nw.size()), fmtBadge, 28.0f, 20.0f, &r.numLay);
            }

            const float colW = std::max(80.0f, (cardPadX + innerW) - r.relX);
            std::wstring dw = utf8ToWide(ln.text);
            dwrite->CreateTextLayout(dw.c_str(), static_cast<UINT32>(dw.size()), fmtDef, colW, lineDef, &r.defLay);
            if (r.defLay) {
                if (!ln.secondaryText.empty()) {
                    setRangeWeight(r.defLay.Get(), static_cast<UINT32>(dw.size()), DWRITE_FONT_WEIGHT_MEDIUM);
                }
                r.defLay->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                applyEllipsisTrimming(dwrite, fmtDef, r.defLay.Get());
            }

            if (!ln.secondaryText.empty() && r.defLay) {
                DWRITE_TEXT_METRICS dm{};
                r.defLay->GetMetrics(&dm);
                constexpr float kCollapsedSecGap = 8.5f;
                const float remW = colW - (std::ceil(dm.width) + kCollapsedSecGap);
                if (remW >= 36.0f) {
                    std::wstring sw = utf8ToWide(ln.secondaryText);
                    dwrite->CreateTextLayout(sw.c_str(), static_cast<UINT32>(sw.size()), fmtDef, remW, lineDef, &r.subLay);
                    if (r.subLay) {
                        setRangeSizeAndLine(r.subLay.Get(), static_cast<UINT32>(sw.size()), secDefSz, lineDef);
                        r.subLay->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                        applyEllipsisTrimming(dwrite, fmtDef, r.subLay.Get());
                        r.subRelX = r.relX + std::ceil(dm.width) + kCollapsedSecGap;
                        r.subRelY = 0.0f;
                        r.subIsMuted = true;
                    }
                }
            }
        };

        for (size_t li = 0; li < vb.lines.size(); ++li) {
            const auto& ln = vb.lines[li];
            const bool isLast = (li + 1 == vb.lines.size());
            const bool nextIsChild = !isLast && isChildSenseKind(vb.lines[li + 1].kind);
            SenseRowLayout r;
            r.kind = ln.kind;
            r.pos = ln.pos;
            r.senseNum = ln.senseNum;
            r.posX = cardPadX;
            r.numX = defBaseX;

            if (ln.kind == DictLineKind::AppendixHeading) {
                if (!inAppendix && li > 0) {
                    y += 4.5f;
                    r.drawTopRule = true;
                    y += 5.5f;
                } else if (li > 0) {
                    y += 4.5f;
                }
                inAppendix = true;
                r.relX = cardPadX;
                r.relY = y;
                std::wstring hw = utf8ToWide(ln.text);
                dwrite->CreateTextLayout(hw.c_str(), static_cast<UINT32>(hw.size()),
                                         metaFmt ? metaFmt : fmtDef, innerW, 30.0f, &r.defLay);
                if (r.defLay) setRangeWeight(r.defLay.Get(), static_cast<UINT32>(hw.size()), DWRITE_FONT_WEIGHT_SEMI_BOLD);
                DWRITE_TEXT_METRICS dm{};
                if (r.defLay) r.defLay->GetMetrics(&dm);
                r.h = std::max(14.0f, dm.height);
                y += r.h + 3.0f;
                bv.rows.push_back(std::move(r));
                continue;
            }

            if (!ln.pos.empty()) inAppendix = false;

            if (singleLineCollapsed) {
                buildCollapsedRow(ln, y, r);
                y += r.h + rowGap;
                bv.rows.push_back(std::move(r));
                continue;
            }

            // Extra section breathing room before a new POS group in expanded / full view
            if (!ln.pos.empty() && li > 0 && !inAppendix) {
                y += 3.0f;
            }

            if (!ln.pos.empty() && fmtBadge) {
                std::wstring pw = utf8ToWide(ln.pos);
                dwrite->CreateTextLayout(pw.c_str(), static_cast<UINT32>(pw.size()), fmtBadge, 56.0f, 22.0f, &r.posLay);
            }
            if (!ln.senseNum.empty() && fmtBadge && !inAppendix) {
                std::wstring nw = utf8ToWide(ln.senseNum);
                dwrite->CreateTextLayout(nw.c_str(), static_cast<UINT32>(nw.size()), fmtBadge, 28.0f, 20.0f, &r.numLay);
            }

            if (ln.kind == DictLineKind::Example) {
                const float baseX = inAppendix ? cardPadX : textColX;
                r.hasExampleBar = true;
                r.exBarX = baseX + 1.0f;
                r.relX = baseX + 9.5f;
                r.relY = y;
                const float colW = std::max(72.0f, (cardPadX + innerW) - r.relX);

                std::wstring ew = utf8ToWide(ln.text);
                dwrite->CreateTextLayout(ew.c_str(), static_cast<UINT32>(ew.size()), fmtDef, colW, 2000.0f, &r.defLay);
                DWRITE_TEXT_METRICS em1{};
                if (r.defLay) {
                    setRangeSizeAndLine(r.defLay.Get(), static_cast<UINT32>(ew.size()), exFontSz, exLineH);
                    r.defLay->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, DWRITE_TEXT_RANGE{ 0, static_cast<UINT32>(ew.size()) });
                    r.defLay->GetMetrics(&em1);
                }

                if (!ln.secondaryText.empty()) {
                    std::wstring tw = utf8ToWide(ln.secondaryText);
                    dwrite->CreateTextLayout(tw.c_str(), static_cast<UINT32>(tw.size()), fmtDef, colW, 2000.0f, &r.subLay);
                    DWRITE_TEXT_METRICS em2{};
                    if (r.subLay) {
                        setRangeSizeAndLine(r.subLay.Get(), static_cast<UINT32>(tw.size()), exTransSz, exLineH);
                        r.subLay->GetMetrics(&em2);
                    }
                    r.subIsMuted = true;
                    if (em1.lineCount <= 1 && em2.lineCount <= 1 && (em1.width + 8.0f + em2.width <= colW)) {
                        r.subRelX = r.relX + std::ceil(em1.width) + 8.0f;
                        r.subRelY = 0.0f;
                        r.h = std::max(em1.height, em2.height);
                    } else {
                        r.subRelX = r.relX;
                        r.subRelY = em1.height + 1.0f;
                        r.h = r.subRelY + em2.height;
                    }
                } else {
                    r.h = std::max(15.0f, em1.height);
                }
                y += r.h + ((nextIsChild && !inAppendix) ? 3.5f : (rowGap + 1.5f));
                bv.rows.push_back(std::move(r));
                continue;
            }

            if (ln.kind == DictLineKind::SubSense) {
                const float baseX = inAppendix ? cardPadX : (textColX + 1.0f);
                r.relY = y;
                float textStartX = baseX;
                if (!ln.metaTag.empty() && metaFmt) {
                    std::wstring mw = utf8ToWide(ln.metaTag);
                    dwrite->CreateTextLayout(mw.c_str(), static_cast<UINT32>(mw.size()), metaFmt, 90.0f, 20.0f, &r.metaLay);
                    if (r.metaLay) {
                        setRangeWeight(r.metaLay.Get(), static_cast<UINT32>(mw.size()), DWRITE_FONT_WEIGHT_SEMI_BOLD);
                        DWRITE_TEXT_METRICS mm{};
                        r.metaLay->GetMetrics(&mm);
                        r.metaRelX = baseX;
                        r.metaRelY = 1.5f;
                        textStartX = baseX + std::ceil(mm.width) + 6.5f;
                    }
                }
                r.relX = textStartX;
                const float colW = std::max(72.0f, (cardPadX + innerW) - r.relX);
                std::wstring sw = utf8ToWide(ln.text);
                dwrite->CreateTextLayout(sw.c_str(), static_cast<UINT32>(sw.size()), fmtDef, colW, 2000.0f, &r.defLay);
                DWRITE_TEXT_METRICS sm1{};
                if (r.defLay) {
                    setRangeSizeAndLine(r.defLay.Get(), static_cast<UINT32>(sw.size()), secDefSz, secDefLineH);
                    if (!ln.secondaryText.empty()) {
                        setRangeWeight(r.defLay.Get(), static_cast<UINT32>(sw.size()), DWRITE_FONT_WEIGHT_MEDIUM);
                    }
                    r.defLay->GetMetrics(&sm1);
                }

                if (!ln.secondaryText.empty()) {
                    std::wstring gw = utf8ToWide(ln.secondaryText);
                    dwrite->CreateTextLayout(gw.c_str(), static_cast<UINT32>(gw.size()), fmtDef, colW, 2000.0f, &r.subLay);
                    DWRITE_TEXT_METRICS sm2{};
                    if (r.subLay) {
                        setRangeSizeAndLine(r.subLay.Get(), static_cast<UINT32>(gw.size()), exTransSz, secDefLineH);
                        r.subLay->GetMetrics(&sm2);
                    }
                    r.subIsMuted = true;
                    if (sm1.lineCount <= 1 && sm2.lineCount <= 1 && (sm1.width + 8.0f + sm2.width <= colW)) {
                        r.subRelX = r.relX + std::ceil(sm1.width) + 8.0f;
                        r.subRelY = 0.0f;
                        r.h = std::max(sm1.height, sm2.height);
                    } else {
                        r.subRelX = r.relX;
                        r.subRelY = sm1.height + 1.0f;
                        r.h = r.subRelY + sm2.height;
                    }
                } else {
                    r.h = std::max(15.5f, sm1.height);
                }
                y += r.h + (inAppendix ? 3.5f : (nextIsChild ? 3.5f : (rowGap + 1.5f)));
                bv.rows.push_back(std::move(r));
                continue;
            }

            // DictLineKind::Definition or MetaNote (expanded / full view):
            r.relX = inAppendix ? cardPadX : textColX;
            r.relY = y;
            const float colW = std::max(80.0f, (cardPadX + innerW) - r.relX);

            std::string primTxt = ln.text;
            if (isLast && inlineSourceOnLastLine && ln.secondaryText.empty()) {
                primTxt += "  \xC2\xB7  " + metaCaption;
            }
            std::wstring dw = utf8ToWide(primTxt);
            dwrite->CreateTextLayout(dw.c_str(), static_cast<UINT32>(dw.size()), fmtDef, colW, 2000.0f, &r.defLay);
            DWRITE_TEXT_METRICS dm1{};
            if (r.defLay) {
                if (ln.kind == DictLineKind::MetaNote) {
                    setRangeSizeAndLine(r.defLay.Get(), static_cast<UINT32>(dw.size()), exTransSz, secDefLineH);
                } else if (!ln.secondaryText.empty() && ln.kind == DictLineKind::Definition) {
                    setRangeWeight(r.defLay.Get(), static_cast<UINT32>(utf8ToWide(ln.text).size()), DWRITE_FONT_WEIGHT_MEDIUM);
                }
                r.defLay->GetMetrics(&dm1);
            }
            float tier1H = std::max(lineDef - 1.0f, dm1.height);

            // Quiet trailing unbracketed grammar/register qualifier (e.g. "C", "vt.", "正式")
            if (!ln.metaTag.empty() && metaFmt && r.defLay) {
                std::wstring mw = utf8ToWide(ln.metaTag);
                dwrite->CreateTextLayout(mw.c_str(), static_cast<UINT32>(mw.size()), metaFmt, colW, 40.0f, &r.metaLay);
                if (r.metaLay) {
                    DWRITE_TEXT_METRICS mm{};
                    r.metaLay->GetMetrics(&mm);
                    FLOAT endX = dm1.width, endY = 0.0f;
                    DWRITE_HIT_TEST_METRICS htm{};
                    if (!dw.empty()) {
                        r.defLay->HitTestTextPosition(static_cast<UINT32>(dw.size() - 1), TRUE, &endX, &endY, &htm);
                    }
                    const float defBase = getOpticalMidOffset(r.defLay.Get(), baseDefSz, 0.0f);
                    const float metaBase = getOpticalMidOffset(r.metaLay.Get(), metaSz, 0.0f);
                    if (endX + 6.5f + mm.width <= colW + 1.0f) {
                        r.metaRelX = r.relX + endX + 6.5f;
                        r.metaRelY = endY + std::max(0.0f, defBase - metaBase);
                    } else {
                        r.metaRelX = r.relX;
                        r.metaRelY = tier1H + 1.0f;
                        tier1H = r.metaRelY + mm.height;
                    }
                }
            }

            // Stacked secondary defining explanation (clean calm slate sub-line, zero split dots)
            if (!ln.secondaryText.empty()) {
                std::string secTxt = ln.secondaryText;
                if (isLast && inlineSourceOnLastLine) secTxt += "  \xC2\xB7  " + metaCaption;
                std::wstring sw = utf8ToWide(secTxt);
                dwrite->CreateTextLayout(sw.c_str(), static_cast<UINT32>(sw.size()), fmtDef, colW, 2000.0f, &r.subLay);
                DWRITE_TEXT_METRICS sm{};
                if (r.subLay) {
                    setRangeSizeAndLine(r.subLay.Get(), static_cast<UINT32>(sw.size()), secDefSz, secDefLineH);
                    r.subLay->GetMetrics(&sm);
                }
                r.subRelX = r.relX;
                r.subRelY = tier1H + 1.0f;
                r.subIsMuted = false;
                r.h = std::max(!ln.pos.empty() ? lineDef : 18.0f, r.subRelY + sm.height);
            } else {
                r.h = std::max(!ln.pos.empty() ? lineDef : 18.0f, tier1H);
            }

            y += r.h + ((nextIsChild && !inAppendix) ? 3.2f : (rowGap + 1.5f));
            bv.rows.push_back(std::move(r));
        }

        // Pre-build uniform single-line collapsed sense-reel rows inside locked viewport [reelViewportTop, reelViewportBottom]
        if (!vb.expanded && vb.canExpand && vb.reelLines.size() > vb.lines.size() && !bv.rows.empty()) {
            bv.useReel = true;
            bv.reelViewportTop = bv.rows.front().relY;
            bv.reelViewportBottom = bv.rows.back().relY + bv.rows.back().h;
            float ry = 0.0f;
            for (size_t ri = 0; ri < vb.reelLines.size(); ++ri) {
                SenseRowLayout rr;
                buildCollapsedRow(vb.reelLines[ri], ry, rr);
                ry += rr.h;
                if (ri + 1 < vb.reelLines.size()) ry += rowGap;
                bv.reelRows.push_back(std::move(rr));
            }
            bv.reelTotalH = ry;
        }

        auto makeTrimmedSource = [&](float maxW) {
            if (metaCaption.empty() || !metaFmt) return;
            std::wstring srcW = utf8ToWide(metaCaption);
            dwrite->CreateTextLayout(srcW.c_str(), static_cast<UINT32>(srcW.size()), metaFmt, maxW, 18.0f, &bv.sourceLay);
            applyEllipsisTrimming(dwrite, metaFmt, bv.sourceLay.Get());
        };

        if (vb.canExpand) {
            y += 1.0f;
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
            y += 1.0f;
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
    applySenseMatches(model, /*snapImmediate=*/true);
    return !blocks.empty();
}

void DictSenseBlock::applySenseMatches(const DictCardModel& model, bool snapImmediate) {
    for (auto& b : blocks) {
        b.matchedRowIdx = -1;
        b.matchedReelIdx = -1;
        b.targetReelScrollY = 0.0f;
        for (const auto& vb : model.blocks) {
            if (vb.blockIndex != b.blockIndex) continue;
            if (vb.matchedLineIdx >= 0 && static_cast<size_t>(vb.matchedLineIdx) < b.rows.size()) {
                b.matchedRowIdx = vb.matchedLineIdx;
            }
            if (b.useReel && vb.matchedReelIdx >= 0 &&
                static_cast<size_t>(vb.matchedReelIdx) < b.reelRows.size()) {
                b.matchedReelIdx = vb.matchedReelIdx;
                const float vpH = std::max(1.0f, b.reelViewportBottom - b.reelViewportTop);
                const size_t mIdx = static_cast<size_t>(vb.matchedReelIdx);
                const auto& mr = b.reelRows[mIdx];
                if (mr.relY + mr.h <= vpH + 0.5f) {
                    b.targetReelScrollY = 0.0f;
                } else {
                    size_t topIdx = mIdx;
                    while (topIdx > 0) {
                        const float spanH = (mr.relY + mr.h) - b.reelRows[topIdx - 1].relY;
                        if (spanH <= vpH + 1.0f) --topIdx;
                        else break;
                    }
                    b.targetReelScrollY = b.reelRows[topIdx].relY;
                }
            }
            break;
        }
        if (snapImmediate) {
            b.reelScrollY = b.targetReelScrollY;
        }
    }
}

bool DictSenseBlock::advanceReelScroll(float dt, float epsDip) {
    bool moving = false;
    const float factor = 1.0f - std::exp(-13.5f * dt);
    for (auto& b : blocks) {
        if (!b.useReel) continue;
        if (std::fabs(b.targetReelScrollY - b.reelScrollY) > epsDip) {
            b.reelScrollY += (b.targetReelScrollY - b.reelScrollY) * factor;
            if (std::fabs(b.targetReelScrollY - b.reelScrollY) <= epsDip) {
                b.reelScrollY = b.targetReelScrollY;
            } else {
                moving = true;
            }
        } else {
            b.reelScrollY = b.targetReelScrollY;
        }
    }
    return moving;
}

bool DictSenseBlock::isReelAnimating(float epsDip) const {
    for (const auto& b : blocks) {
        if (b.useReel && std::fabs(b.targetReelScrollY - b.reelScrollY) > epsDip) return true;
    }
    return false;
}

void DictSenseBlock::snapReelScrollToTarget() {
    for (auto& b : blocks) {
        b.reelScrollY = b.targetReelScrollY;
    }
}

void DictSenseBlock::offsetY(float dy) {
    for (auto& b : blocks) {
        b.cardRect.top += dy;
        b.cardRect.bottom += dy;
        b.footerY += dy;
        b.toggleRect.top += dy;
        b.toggleRect.bottom += dy;
        b.reelViewportTop += dy;
        b.reelViewportBottom += dy;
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
                          const UiPalette& pal, int hoveredToggleBlock,
                          float matchHighlightAlpha) const {
    if (!rt) return;
    float dpiX = 96.0f, dpiY = 96.0f;
    rt->GetDpi(&dpiX, &dpiY);
    const float scale = std::max(1.0f, dpiX / 96.0f);
    const auto snapPx = [scale](float dip) { return std::round(dip * scale) / scale; };

    const float hlA = std::clamp(matchHighlightAlpha, 0.0f, 1.0f);
    const float reelDimMul = 1.0f - (dark ? 0.42f : 0.40f) * hlA;
    const float expDimMul  = 1.0f - (dark ? 0.26f : 0.24f) * hlA;

    ComPtr<ID2D1SolidColorBrush> primaryBr, secBr, mutedBr, accentTxtBr, accentSoftBr, softCardBr, divBr;
    ComPtr<ID2D1SolidColorBrush> exBarBr, exBarMatchBr, matchBarBr, matchNumBgBr, matchNumBdBr;
    rt->CreateSolidColorBrush(pal.textPrimary, &primaryBr);
    rt->CreateSolidColorBrush(pal.textSecondary, &secBr);
    rt->CreateSolidColorBrush(pal.textMuted, &mutedBr);
    rt->CreateSolidColorBrush(pal.accentText, &accentTxtBr);
    rt->CreateSolidColorBrush(pal.accentSoft, &accentSoftBr);
    rt->CreateSolidColorBrush(pal.divider, &divBr);
    rt->CreateSolidColorBrush(dark ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.055f) : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.032f), &softCardBr);
    rt->CreateSolidColorBrush(dark ? D2D1::ColorF(0.62f, 0.70f, 0.82f, 0.28f) : D2D1::ColorF(0.35f, 0.44f, 0.56f, 0.24f), &exBarBr);
    if (hlA > 0.01f) {
        rt->CreateSolidColorBrush(withAlpha(pal.senseMatchBar, hlA), &matchBarBr);
        rt->CreateSolidColorBrush(withAlpha(pal.senseMatchBar, 0.72f * hlA), &exBarMatchBr);
        rt->CreateSolidColorBrush(withAlpha(pal.accentSoft, std::min(1.0f, 1.25f * hlA)), &matchNumBgBr);
        rt->CreateSolidColorBrush(withAlpha(pal.senseMatchBar, 0.55f * hlA), &matchNumBdBr);
    }

    auto isInMatchedSenseGroup = [](const std::vector<SenseRowLayout>& list, size_t idx, int matchedIdx) -> bool {
        if (matchedIdx < 0 || static_cast<size_t>(matchedIdx) >= list.size()) return false;
        const size_t m = static_cast<size_t>(matchedIdx);
        if (idx == m) return true;
        if (idx < m) return false;
        for (size_t k = m + 1; k <= idx; ++k) {
            if (!isChildSenseKind(list[k].kind)) return false;
        }
        return true;
    };

    auto drawRowItem = [&](const DictBlockVisual& b, const SenseRowLayout& r, float y,
                           float posAlpha, float dimMul, bool dimmedText, bool keepPosBright,
                           bool isExactMatch, bool isMatchedGroup) {
        if (r.drawTopRule && divBr) {
            const float padX = b.drawCardBg ? 10.0f : 0.0f;
            const float ruleY = snapPx(y - 5.5f);
            rt->DrawLine(D2D1::Point2F(originX + padX, ruleY),
                         D2D1::Point2F(originX + b.cardRect.right - padX, ruleY),
                         divBr.Get(), 0.75f);
        }

        const float textMul = dimmedText ? dimMul : 1.0f;
        const float effPosAlpha = (dimmedText && !keepPosBright) ? (posAlpha * dimMul) : posAlpha;
        if (!r.pos.empty() && r.posLay && effPosAlpha > 0.02f) {
            DWRITE_TEXT_METRICS pm{};
            r.posLay->GetMetrics(&pm);
            float pw = std::min(b.posColW, std::max(minPosW, std::ceil(pm.width) + posPad));
            drawAlignedPosBadge(rt, r.pos, r.posLay.Get(), fontBadge, r.defLay.Get(), fontDef,
                                originX + r.posX, y, pw, pillH, dark, effPosAlpha);
            // If this block has no sense numbers (e.g. concise 1-line-per-POS dict), ring the matched row's POS pill
            if (isExactMatch && !r.numLay && matchBarBr && hlA > 0.01f) {
                const float midY = y + getOpticalMidOffset(r.defLay.Get(), fontDef, 0.35f);
                const float pillTop = std::round((midY - pillH * 0.5f) * 2.0f) * 0.5f;
                const float px = originX + r.posX;
                rt->DrawRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(px, pillTop, px + pw, pillTop + pillH), kRadiusPill, kRadiusPill),
                    matchBarBr.Get(), 1.15f);
            }
        } else if (isExactMatch && !r.numLay && b.posColW > 0.0f && matchBarBr && hlA > 0.01f) {
            // Fallback for unnumbered sub-senses: subtle sapphire dot inside open POS column
            const float midY = y + getOpticalMidOffset(r.defLay.Get(), fontDef, 0.35f);
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(originX + r.posX + minPosW * 0.5f, midY), 2.2f, 2.2f),
                            matchBarBr.Get());
        }

        // Tabular sense number ("1", "2", "3") — turns into a soft-sapphire jewel badge on the matched sense
        if (r.numLay) {
            DWRITE_TEXT_METRICS nm{};
            r.numLay->GetMetrics(&nm);
            const float midY = y + getOpticalMidOffset(r.defLay.Get(), fontDef, 0.35f);
            const float bx = originX + r.numX;
            const float by = std::round((midY - kSenseNumBox * 0.5f) * 2.0f) * 0.5f;
            const float numTx = bx + (kSenseNumBox - nm.width) * 0.5f;
            const float numTy = midY - getOpticalMidOffset(r.numLay.Get(), fontBadge, 0.32f);
            if (isExactMatch && hlA > 0.01f && matchNumBgBr && matchNumBdBr) {
                D2D1_ROUNDED_RECT nrr = D2D1::RoundedRect(
                    D2D1::RectF(bx, by, bx + kSenseNumBox, by + kSenseNumBox), 4.5f, 4.5f);
                rt->FillRoundedRectangle(nrr, matchNumBgBr.Get());
                rt->DrawRoundedRectangle(nrr, matchNumBdBr.Get(), 0.85f);
                accentTxtBr->SetOpacity(1.0f);
                rt->DrawTextLayout(D2D1::Point2F(numTx, numTy), r.numLay.Get(), accentTxtBr.Get());
            } else {
                mutedBr->SetOpacity(textMul);
                rt->DrawTextLayout(D2D1::Point2F(numTx, numTy), r.numLay.Get(), mutedBr.Get());
            }
        }

        // Delicate 1.6px vertical example guide bar (soft sapphire when under the active sense)
        if (r.hasExampleBar) {
            const float bx = originX + r.exBarX;
            const float bt = y + 2.2f;
            const float bb = std::max(bt + 8.0f, y + r.h - 2.0f);
            ID2D1SolidColorBrush* barBr = (isMatchedGroup && exBarMatchBr && hlA > 0.01f) ? exBarMatchBr.Get() : exBarBr.Get();
            if (barBr) {
                const float prevOp = barBr->GetOpacity();
                if (barBr == exBarBr.Get()) barBr->SetOpacity(textMul);
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx, bt, bx + 1.6f, bb), 0.8f, 0.8f), barBr);
                barBr->SetOpacity(prevOp);
            }
        }

        if (r.defLay) {
            ID2D1SolidColorBrush* useBr = primaryBr.Get();
            if (r.kind == DictLineKind::Example || r.kind == DictLineKind::SubSense) {
                useBr = secBr.Get();
            } else if (r.kind == DictLineKind::AppendixHeading || r.kind == DictLineKind::MetaNote) {
                useBr = mutedBr.Get();
            }
            useBr->SetOpacity(textMul);
            rt->DrawTextLayout(D2D1::Point2F(originX + r.relX, y), r.defLay.Get(), useBr);
        }

        if (r.metaLay) {
            mutedBr->SetOpacity(textMul * 0.88f);
            rt->DrawTextLayout(D2D1::Point2F(originX + r.metaRelX, y + r.metaRelY), r.metaLay.Get(), mutedBr.Get());
        }

        if (r.subLay) {
            ID2D1SolidColorBrush* subBr = r.subIsMuted ? mutedBr.Get() : secBr.Get();
            subBr->SetOpacity(textMul);
            rt->DrawTextLayout(D2D1::Point2F(originX + r.subRelX, y + r.subRelY), r.subLay.Get(), subBr);
        }
    };

    for (const auto& b : blocks) {
        if (b.drawCardBg && !b.cardRect.empty()) {
            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                D2D1::RectF(originX + b.cardRect.left, originY + b.cardRect.top,
                            originX + b.cardRect.right, originY + b.cardRect.bottom),
                9.0f, 9.0f);
            rt->FillRoundedRectangle(rr, softCardBr.Get());
        }

        if (b.useReel && !b.reelRows.empty() && (b.reelScrollY > 0.05f || b.matchedReelIdx >= 0)) {
            const float vpTop = originY + b.reelViewportTop;
            const float vpBot = originY + b.reelViewportBottom;
            const float vpH = std::max(1.0f, vpBot - vpTop);
            const float effScroll = snapPx(b.reelScrollY);
            const D2D1_RECT_F clipR = D2D1::RectF(
                originX - 2.0f, vpTop - 2.0f, originX + b.cardRect.right + 4.0f, vpBot + 2.0f);

            const bool midGlide = std::fabs(b.targetReelScrollY - b.reelScrollY) > 0.5f;
            ComPtr<ID2D1Layer> maskLayer;
            ComPtr<ID2D1LinearGradientBrush> maskBrush;
            if (midGlide && vpH > 20.0f) {
                const float fade = std::min(0.20f, 10.0f / (vpH + 4.0f));
                D2D1_GRADIENT_STOP stops[4] = {
                    { 0.0f,        D2D1::ColorF(1, 1, 1, 0.0f) },
                    { fade,        D2D1::ColorF(1, 1, 1, 1.0f) },
                    { 1.0f - fade, D2D1::ColorF(1, 1, 1, 1.0f) },
                    { 1.0f,        D2D1::ColorF(1, 1, 1, 0.0f) }
                };
                maskBrush = makeLinearGradientBrush(
                    rt, D2D1::Point2F(0.0f, clipR.top), D2D1::Point2F(0.0f, clipR.bottom), stops, 4);
                if (maskBrush) rt->CreateLayer(&maskLayer);
            }

            if (maskLayer && maskBrush) {
                rt->PushLayer(D2D1::LayerParameters(clipR, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                    D2D1::IdentityMatrix(), 1.0f, maskBrush.Get()),
                              maskLayer.Get());
            } else {
                rt->PushAxisAlignedClip(clipR, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            }

            const bool hasReelMatch = (b.matchedReelIdx >= 0 && hlA > 0.01f);
            const std::string matchedPos = (hasReelMatch && static_cast<size_t>(b.matchedReelIdx) < b.reelRows.size())
                ? b.reelRows[static_cast<size_t>(b.matchedReelIdx)].pos : std::string{};
            for (size_t ri = 0; ri < b.reelRows.size(); ++ri) {
                const auto& r = b.reelRows[ri];
                const float y = vpTop + r.relY - effScroll;
                if (y + r.h < vpTop - 3.0f || y > vpBot + 3.0f) continue;
                float posAlpha = 1.0f;
                if (ri > 0 && !r.pos.empty() && r.pos == b.reelRows[ri - 1].pos) {
                    posAlpha = std::clamp((b.reelScrollY - b.reelRows[ri - 1].relY) / 10.0f, 0.0f, 1.0f);
                }
                const bool isMatch = hasReelMatch && (static_cast<int>(ri) == b.matchedReelIdx);
                const bool isHeaderForMatch = hasReelMatch && !isMatch && !r.pos.empty() && r.pos == matchedPos &&
                                              static_cast<int>(ri) < b.matchedReelIdx;
                drawRowItem(b, r, y, posAlpha, reelDimMul, hasReelMatch && !isMatch,
                            isHeaderForMatch, isMatch, isMatch);
            }

            if (maskLayer && maskBrush) rt->PopLayer();
            else rt->PopAxisAlignedClip();
        } else {
            const bool hasRowMatch = (b.matchedRowIdx >= 0 && hlA > 0.01f);
            int owningPosRowIdx = -1;
            if (hasRowMatch && static_cast<size_t>(b.matchedRowIdx) < b.rows.size()) {
                for (int k = b.matchedRowIdx; k >= 0; --k) {
                    if (b.rows[static_cast<size_t>(k)].kind == DictLineKind::AppendixHeading) break;
                    if (!b.rows[static_cast<size_t>(k)].pos.empty()) { owningPosRowIdx = k; break; }
                }
            }
            for (size_t ri = 0; ri < b.rows.size(); ++ri) {
                const auto& r = b.rows[ri];
                const float y = originY + r.relY;
                const bool isExact = hasRowMatch && (static_cast<int>(ri) == b.matchedRowIdx);
                const bool inGroup = hasRowMatch && isInMatchedSenseGroup(b.rows, ri, b.matchedRowIdx);
                const bool inFocus = !hasRowMatch || inGroup;
                const bool keepPosBright = (static_cast<int>(ri) == owningPosRowIdx);
                drawRowItem(b, r, y, 1.0f, expDimMul, !inFocus, keepPosBright, isExact, inGroup);
            }
        }

        primaryBr->SetOpacity(1.0f);
        secBr->SetOpacity(1.0f);
        mutedBr->SetOpacity(1.0f);
        accentTxtBr->SetOpacity(1.0f);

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
