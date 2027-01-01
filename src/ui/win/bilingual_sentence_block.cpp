#include "ui/win/dict_card_primitives.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace hoverdict {
namespace ui {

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

template <typename Pred>
HighlightRange16 expandUtf16TokenWhile(const std::wstring& wide, uint32_t cur, uint32_t cpLen, Pred pred) {
    uint32_t s = cur, e = cur + cpLen;
    while (s > 0) {
        uint32_t p = s - 1, pl = 1;
        if (!pred(decodeUtf16CodepointAt(wide, p, pl))) break;
        s = p;
    }
    while (e < wide.size()) {
        uint32_t p = e, pl = 1;
        if (!pred(decodeUtf16CodepointAt(wide, p, pl))) break;
        e = p + pl;
    }
    return { s, e - s };
}

HighlightRange16 extractFallbackTokenRange16(const std::wstring& wide, uint32_t pos16) {
    if (wide.empty() || pos16 >= wide.size()) return {};
    uint32_t cur = pos16, cpLen = 1;
    uint32_t cp = decodeUtf16CodepointAt(wide, cur, cpLen);
    while (isUnicodeCombiningMarkCp(cp) && cur > 0) {
        uint32_t prev = cur - 1, pl = 1;
        uint32_t pcp = decodeUtf16CodepointAt(wide, prev, pl);
        if (!isWordCoreCp(pcp)) break;
        cur = prev;
        cpLen = pl;
        cp = pcp;
    }
    if (!isWordCoreCp(cp) || isUnicodeCombiningMarkCp(cp)) return {};

    auto absorbCombiningTail = [&](uint32_t s, uint32_t e) -> HighlightRange16 {
        while (e < wide.size()) {
            uint32_t p = e, pl = 1;
            if (!isUnicodeCombiningMarkCp(decodeUtf16CodepointAt(wide, p, pl))) break;
            e = p + pl;
        }
        return { s, e - s };
    };

    if (isCjkIdeographCp(cp) || isKanaCp(cp) || cp == 0x30FC) {
        if (isKatakanaCp(cp) || cp == 0x30FC) {
            return expandUtf16TokenWhile(wide, cur, cpLen, [](uint32_t c) {
                return isKatakanaCp(c) || c == 0x30FC || isUnicodeCombiningMarkCp(c);
            });
        }
        return absorbCombiningTail(cur, cur + cpLen);
    }
    if (isHangulCp(cp)) {
        return expandUtf16TokenWhile(wide, cur, cpLen, [](uint32_t c) {
            return isHangulCp(c) || isUnicodeCombiningMarkCp(c);
        });
    }

    auto scriptBucket = [](uint32_t c) -> int {
        if (isLatinLetterCp(c)) return 1;
        if (isCyrillicCp(c)) return 2;
        if (isArabicCp(c)) return 3;
        if (isGreekCp(c)) return 4;
        if (isHebrewCp(c)) return 5;
        if (isSpacedIndicCp(c)) return 6;
        if (isUnspacedBrahmicCp(c)) return 7;
        if (c >= '0' && c <= '9') return 8;
        if (isUnicodeLetterCp(c) && !isCjkIdeographCp(c) && !isKanaCp(c) && !isHangulCp(c)) return 9;
        return 0;
    };
    const int bucket = scriptBucket(cp);
    if (bucket == 0) return {};

    auto isSameTokCp = [bucket, &scriptBucket](uint32_t c) {
        if (isUnicodeCombiningMarkCp(c)) return true;
        if (bucket == 1 && (isWordJoinerCp(c) || (c >= '0' && c <= '9'))) return true;
        return scriptBucket(c) == bucket;
    };
    HighlightRange16 r = expandUtf16TokenWhile(wide, cur, cpLen, isSameTokCp);
    uint32_t s = r.start, e = r.start + r.length;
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
    srcMemo_.invalidate();
    trMemo_.invalidate();
    alignMemo_.invalidate();
    srcIsCjk = trIsCjk = false;
    enRelY = zhRelY = enH_ = zhH_ = enOptMid_ = boxH = 0.0f;
    speakerRelRect = {};
}

bool BilingualSentenceBlock::build(IDWriteFactory* dwrite, const HighlightedText& sentence,
                                   const HighlightedText& translation,
                                   IDWriteTextFormat* fmtSentEn, IDWriteTextFormat* fmtSentZh,
                                   float fontSentEn, float lineSentEn, float lineSentZh,
                                   float boxW, float spkSize, float spkRightInset, float spkGap,
                                   const std::vector<WordAlignment>& alignments) {
    if (!dwrite || (sentence.text.empty() && translation.text.empty())) {
        clear();
        return false;
    }

    const float innerW = boxW - kSentenceBoxPadX * 2.0f;
    float innerY = kSentenceBoxPadY;
    const bool hasEn = !sentence.text.empty(), hasZh = !translation.text.empty();

    auto reconcileSide = [&](bool present, const HighlightedText& src, float maxW, float fallbackH,
                             MemoCell<SideKey>& memo, ComPtr<IDWriteTextLayout>& lay, std::wstring& wide,
                             std::vector<HighlightRange16>& hl, bool& isCjk, float& outH, float* outOptMid) {
        if (!present) {
            if (lay || memo.valid()) {
                lay.Reset(); wide.clear(); hl.clear(); memo.invalidate();
                isCjk = false; outH = 0.0f; if (outOptMid) *outOptMid = 0.0f;
            }
            return;
        }
        memo.reconcile(SideKey{ src.text, src.highlights, quantizeDipKey(maxW), fmtSentEn, fmtSentZh }, [&](uint8_t&) {
            lay.Reset();
            isCjk = isCjkDominantUtf8(src.text);
            wide = utf8ToWide(src.text);
            dwrite->CreateTextLayout(wide.c_str(), static_cast<UINT32>(wide.size()),
                                     isCjk ? fmtSentZh : fmtSentEn, maxW, 600.0f, &lay);
            hl = buildCleanHighlightRanges16(src.text, src.highlights);
            outH = fallbackH > 0.0f ? (isCjk ? lineSentZh : fallbackH) : 0.0f;
            if (lay) {
                for (const auto& r : hl) lay->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, { r.start, r.length });
                DWRITE_TEXT_METRICS m{};
                lay->GetMetrics(&m);
                outH = m.height;
            }
            if (outOptMid) *outOptMid = getOpticalMidOffset(lay.Get(), fontSentEn, 0.35f);
        });
    };

    const float spkRight = boxW - spkRightInset, spkLeft = spkRight - spkSize;
    reconcileSide(hasEn, sentence, std::max(120.0f, (spkLeft - spkGap) - kSentenceBoxPadX), lineSentEn,
                  srcMemo_, enLay, enWide, enHl, srcIsCjk, enH_, &enOptMid_);
    if (hasEn) {
        enRelY = innerY;
        const float enMidY = enRelY + enOptMid_;
        speakerRelRect = { spkLeft, enMidY - spkSize * 0.5f, spkRight, enMidY + spkSize * 0.5f };
        innerY = std::max(enRelY + enH_, speakerRelRect.bottom) + (hasZh ? 10.0f : 0.0f);
    } else {
        enRelY = 0.0f; speakerRelRect = {};
    }

    reconcileSide(hasZh, translation, innerW, 0.0f, trMemo_, zhLay, zhWide, zhHl, trIsCjk, zhH_, nullptr);
    zhRelY = hasZh ? innerY : 0.0f;
    if (hasZh) innerY += zhH_;

    if (hasEn && hasZh && !alignments.empty()) {
        const AlignKey alignKey{ srcMemo_.version(), trMemo_.version(), alignments };
        alignMemo_.reconcile(alignKey, [&](uint8_t&) {
            alignRanges.clear();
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
        });
    } else if (!alignRanges.empty() || alignMemo_.valid()) {
        alignRanges.clear();
        alignMemo_.invalidate();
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
                bestIdx, side, {},
                (side == SentenceSide::Source) ? ar.srcSpeakText : ar.trSpeakText
            };
        }

        HighlightRange16 fb = extractFallbackTokenRange16(wide, pos);
        if (fb.length > 0 && fb.start + fb.length <= wide.size()) {
            std::string speak = trimAscii(wideToUtf8(wide.substr(fb.start, fb.length)));
            if (!speak.empty()) return SentenceWordHover{ -1, side, fb, std::move(speak) };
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
            fadedPal.accentText = withAlpha(pal.accentText, alpha);
            fadedPal.accentSoft = withAlpha(pal.accentSoft, alpha);
            fadedPal.controlHover = withAlpha(pal.controlHover, alpha);
            drawSpeakerGlyph(factory, rt, absSpk, hoveredSpeaker, pulsingSpeaker, pulsePhase, fadedPal);
        }
    }
    drawHighlighted(zhLay.Get(), zhHl, hoverZhRanges, boxY + zhRelY, fontSentZh, trIsCjk, priBr.Get());
}

} // namespace ui
} // namespace hoverdict
