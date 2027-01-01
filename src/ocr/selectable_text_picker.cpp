#include "ocr/selectable_text_picker.h"
#include "ocr/ocr_internal.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>

namespace hoverdict {

namespace {

using namespace ocr_detail;

bool isSelectableWordJoiner(uint32_t cp) {
    return cp == '\'' || cp == 0x2019 || cp == '-' || cp == 0x2010 || cp == 0x2011 || cp == 0x00AD;
}

bool isLineBreakHyphenCp(uint32_t cp) {
    return cp == '-' || cp == 0x00AD || cp == 0x2010 || cp == 0x2011;
}

bool isHorizontalWsCp(uint32_t cp) {
    return cp == ' ' || cp == '\t' || cp == 0x00A0;
}

bool isAnyWsCp(uint32_t cp) {
    return cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == 0x00A0 || cp == 0xFFFC;
}

bool isMathNeighborSyntaxCp(uint32_t cp) {
    return cp == '=' || cp == '+' || cp == '<' || cp == '>' || cp == '^' || cp == '_' ||
           cp == '(' || cp == ')' || isMathOperatorOrNotationCp(cp);
}

std::string encodeCpsUtf8(const std::vector<uint32_t>& cps, size_t s, size_t e) {
    std::string out;
    if (s >= e || s >= cps.size()) return out;
    e = std::min(e, cps.size());
    out.reserve((e - s) * 2);
    for (size_t i = s; i < e; ++i) {
        if (cps[i] != '\r' && cps[i] != '\n' && cps[i] != 0xFFFC && cps[i] != 0x00AD) {
            encodeUtf8Codepoint(cps[i], out);
        }
    }
    return out;
}

void trimLatinWordSpan(const std::vector<uint32_t>& cps, size_t& wStart, size_t& wEnd) {
    while (wStart < wEnd && (isSelectableWordJoiner(cps[wStart]) ||
                             (cps[wStart] < 0x80 && isAsciiDigit(static_cast<char>(cps[wStart]))))) {
        ++wStart;
    }
    while (wEnd > wStart && isSelectableWordJoiner(cps[wEnd - 1])) --wEnd;
    if (wEnd > wStart + 2 &&
        (cps[wEnd - 1] == 's' || cps[wEnd - 1] == 'S') &&
        (cps[wEnd - 2] == '\'' || cps[wEnd - 2] == 0x2019)) {
        wEnd -= 2;
    }
    // Strip trailing footnote digit on pure-lowercase prose words (e.g. "analyses2" -> "analyses")
    if (wEnd > wStart && cps[wEnd - 1] < 0x80 && isAsciiDigit(static_cast<char>(cps[wEnd - 1]))) {
        size_t dStart = wEnd;
        while (dStart > wStart && cps[dStart - 1] < 0x80 && isAsciiDigit(static_cast<char>(cps[dStart - 1]))) {
            --dStart;
        }
        bool anyUpper = false;
        for (size_t k = wStart; k < dStart; ++k) {
            if (isUnicodeUpperCp(cps[k])) { anyUpper = true; break; }
        }
        if (!anyUpper && dStart > wStart) wEnd = dStart;
    }
    while (wStart > 0 && wStart < cps.size() && isUnicodeCombiningMarkCp(cps[wStart])) --wStart;
    while (wEnd < cps.size() && isUnicodeCombiningMarkCp(cps[wEnd])) ++wEnd;
}

bool shouldKeepWrappedHyphen(const std::string& leftClean,
                             const std::string& rightClean,
                             bool hasOtherHyphen,
                             uint32_t hyphenCp,
                             const WordExistsFn& isKnownWord) {
    if (hyphenCp == 0x00AD) return false;
    const char lastStemCh = leftClean.empty() ? '\0' : leftClean.back();
    const bool isMultiPart = hasOtherHyphen || isAsciiUpper(lastStemCh) || isAsciiDigit(lastStemCh);
    bool keep = isMultiPart;
    if (!keep && isKnownWord && !leftClean.empty() && !rightClean.empty()) {
        if (isKnownWord(leftClean + rightClean)) keep = false;
        else if (isKnownWord(leftClean + "-" + rightClean) ||
                 (leftClean.size() >= 2 && rightClean.size() >= 2 &&
                  isKnownWord(leftClean) && isKnownWord(rightClean))) {
            keep = true;
        }
    }
    return keep;
}

struct SyntheticLineBreak {
    size_t cpIdx = 0;
    bool paragraphBreak = false;
};

void buildUtf8WithSpans(const std::vector<uint32_t>& cps,
                        const std::vector<SyntheticLineBreak>& breaks,
                        const std::vector<size_t>& stripped,
                        std::string& outUtf8,
                        std::vector<size_t>& outCpStart,
                        std::vector<size_t>& outCpEnd) {
    outUtf8.clear();
    outUtf8.reserve(cps.size() * 3 + breaks.size() * 2);
    outCpStart.assign(cps.size() + 1, 0);
    outCpEnd.assign(cps.size() + 1, 0);
    size_t bi = 0, si = 0;
    for (size_t i = 0; i < cps.size(); ++i) {
        while (bi < breaks.size() && breaks[bi].cpIdx < i) ++bi;
        if (bi < breaks.size() && breaks[bi].cpIdx == i) {
            outUtf8.push_back('\n');
            if (breaks[bi].paragraphBreak) outUtf8.push_back('\n');
            ++bi;
        }
        outCpStart[i] = outUtf8.size();
        while (si < stripped.size() && stripped[si] < i) ++si;
        if (si < stripped.size() && stripped[si] == i) {
            outCpEnd[i] = outUtf8.size();
            ++si;
            continue;
        }
        if (cps[i] == '\r') {
            if (i + 1 < cps.size() && cps[i + 1] == '\n') {
                outCpEnd[i] = outUtf8.size();
                continue;
            }
            outUtf8.push_back('\n');
        } else if (cps[i] == 0xFFFC) {
            outUtf8.push_back(' ');
        } else {
            encodeUtf8Codepoint(cps[i], outUtf8);
        }
        outCpEnd[i] = outUtf8.size();
    }
    outCpStart[cps.size()] = outUtf8.size();
    outCpEnd[cps.size()] = outUtf8.size();
}

} // namespace

OcrHit resolveSelectableTextHit(const std::vector<uint32_t>& cps,
                                size_t targetCpIdx,
                                int cursorX,
                                int cursorY,
                                uint32_t dpi,
                                const WordExistsFn& isKnownWord,
                                const OcrPickupOptions& opts,
                                const QueryCpSpanBoundsFn& queryBounds,
                                const QueryCpSpanRowRectsFn& queryRowRects) {
    OcrHit hit;
    auto isCancelled = [&]() -> bool {
        return opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire);
    };
    if (cps.empty() || !queryBounds || isCancelled()) return hit;

    const float scale = std::max(1.0f, static_cast<float>(dpi) / 96.0f);
    const int padX = std::max(4, static_cast<int>(std::lround(6.0f * scale)));
    const int padY = std::max(4, static_cast<int>(std::lround(5.0f * scale)));

    size_t idx = std::min(targetCpIdx, cps.size() - 1);
    while (idx > 0 && isUnicodeCombiningMarkCp(cps[idx])) --idx;

    auto charScript = [&](size_t i) -> TokenScript {
        if (i >= cps.size()) return TokenScript::None;
        if (cps[i] == 0x30FC) return TokenScript::Kana;
        return scriptOfCodepoint(cps[i]);
    };

    // Disambiguate degenerate caret insertion indices: when the cursor is over the right half of
    // character `idx - 1`, RangeFromPoint / RangeForPosition often returns caret offset `idx`.
    if (charScript(idx) == TokenScript::None) {
        if (idx > 0 && charScript(idx - 1) != TokenScript::None) {
            idx = idx - 1;
            while (idx > 0 && isUnicodeCombiningMarkCp(cps[idx])) --idx;
        }
    } else if (idx > 0 && charScript(idx - 1) != TokenScript::None &&
               cps[idx - 1] != '\n' && cps[idx - 1] != '\r') {
        size_t curEnd = idx + 1;
        while (curEnd < cps.size() && isUnicodeCombiningMarkCp(cps[curEnd])) ++curEnd;
        RectI rCur{};
        const bool okCur = queryBounds(idx, curEnd, rCur);
        if (!okCur || !rCur.contains(cursorX, cursorY, 0, 0)) {
            size_t prevStart = idx - 1;
            while (prevStart > 0 && isUnicodeCombiningMarkCp(cps[prevStart])) --prevStart;
            RectI rPrev{};
            if (queryBounds(prevStart, idx, rPrev)) {
                const double dPrev = pointToRectDistSq(cursorX, cursorY, rPrev);
                const double dCur = okCur ? pointToRectDistSq(cursorX, cursorY, rCur)
                                          : std::numeric_limits<double>::max();
                if (dPrev < dCur) idx = prevStart;
            }
        }
    }

    const TokenScript sc = charScript(idx);
    if (sc == TokenScript::None) return hit;

    // Build initial UTF-8 representation and exact cpIndex <-> UTF-8 byte mapping
    std::string fullUtf8;
    std::vector<size_t> cpByteStart, cpByteEnd;
    buildUtf8WithSpans(cps, {}, {}, fullUtf8, cpByteStart, cpByteEnd);

    size_t wStart = idx;
    size_t wEnd = idx + 1;
    while (wEnd < cps.size() && isUnicodeCombiningMarkCp(cps[wEnd])) ++wEnd;
    bool provisionalCjk = false;

    auto isLatinBody = [&](size_t pos) -> bool {
        if (pos >= cps.size()) return false;
        const uint32_t c = cps[pos];
        if (isLatinLetterCp(c) || isUnicodeCombiningMarkCp(c)) return true;
        if (c < 0x80 && isAsciiDigit(static_cast<char>(c))) return true;
        if (isSelectableWordJoiner(c)) {
            return pos > 0 && pos + 1 < cps.size() &&
                   (isLatinLetterCp(cps[pos - 1]) || isUnicodeCombiningMarkCp(cps[pos - 1])) &&
                   isLatinLetterCp(cps[pos + 1]);
        }
        return false;
    };

    if (sc == TokenScript::Cjk || sc == TokenScript::Kana) {
        const bool windowHasKana = (countScriptsUtf8(fullUtf8).kana > 0);
        UnspacedCursorSpan uSpan;
        if (cpByteStart[idx] < fullUtf8.size() &&
            resolveUnspacedCursorSpan(fullUtf8, cpByteStart[idx], windowHasKana, isKnownWord, uSpan) &&
            uSpan.endByte > uSpan.startByte) {
            auto itS = std::lower_bound(cpByteStart.begin(), cpByteStart.end(), uSpan.startByte);
            auto itE = std::lower_bound(cpByteStart.begin(), cpByteStart.end(), uSpan.endByte);
            if (itS != cpByteStart.end() && itE != cpByteStart.end() && itE > itS) {
                wStart = static_cast<size_t>(itS - cpByteStart.begin());
                wEnd = static_cast<size_t>(itE - cpByteStart.begin());
                provisionalCjk = uSpan.isProvisionalSingleChar;
            }
        } else {
            provisionalCjk = (sc == TokenScript::Cjk || isHiraganaCp(cps[idx]));
        }
    } else if (sc == TokenScript::Latin) {
        while (wStart > 0 && isLatinBody(wStart - 1)) --wStart;
        while (wEnd < cps.size() && isLatinBody(wEnd)) ++wEnd;
        trimLatinWordSpan(cps, wStart, wEnd);
    } else {
        auto sameScriptChar = [&](size_t pos) -> bool {
            if (pos >= cps.size()) return false;
            if (isUnicodeCombiningMarkCp(cps[pos])) return true;
            return charScript(pos) == sc;
        };
        while (wStart > 0 && sameScriptChar(wStart - 1)) --wStart;
        while (wEnd < cps.size() && sameScriptChar(wEnd)) ++wEnd;
        if (sc == TokenScript::Greek && (wEnd - wStart) < 2) {
            const bool mathLeft = (wStart > 0 && isMathNeighborSyntaxCp(cps[wStart - 1]));
            const bool mathRight = (wEnd < cps.size() && isMathNeighborSyntaxCp(cps[wEnd]));
            if (mathLeft || mathRight) return hit;
        }
        if (sc == TokenScript::UnspacedBrahmic && (wEnd - wStart) > 12) {
            // Bound unspaced Thai/Lao/Khmer run cleanly on grapheme boundaries; LLM refines exact lexical word
            wStart = (idx > 3) ? std::max(wStart, idx - 3) : wStart;
            while (wStart > 0 && isUnicodeCombiningMarkCp(cps[wStart])) --wStart;
            wEnd = std::min(wEnd, idx + 4);
            while (wEnd < cps.size() && isUnicodeCombiningMarkCp(cps[wEnd])) ++wEnd;
            provisionalCjk = true;
        }
    }
    while (wStart > 0 && isUnicodeCombiningMarkCp(cps[wStart])) --wStart;
    while (wEnd < cps.size() && isUnicodeCombiningMarkCp(cps[wEnd])) ++wEnd;
    if (wStart >= wEnd) return hit;

    // Detect soft visual line-wraps glued without whitespace/newlines (e.g. PDF.js/Zotero UIA)
    // and cross-line hyphenated words ("dual-\ncolor" or glued "dual-color" spanning 2 visual rows).
    auto findFirstRowSplit = [&](size_t s, size_t e) -> size_t {
        if (!queryRowRects || e <= s + 1) return 0;
        size_t lo = 2, hi = e - s;
        while (lo < hi) {
            if (isCancelled()) return 0;
            const size_t mid = lo + (hi - lo) / 2;
            std::vector<RectI> subRows;
            if (!queryRowRects(s, s + mid, subRows) || subRows.empty()) return 0;
            if (subRows.size() >= 2) hi = mid;
            else lo = mid + 1;
        }
        const size_t split = s + lo - 1;
        return (split > s && split < e) ? split : 0;
    };

    std::vector<SyntheticLineBreak> syntheticBreaks;
    std::vector<size_t> strippedCpIndices;
    RectI wordRect{};
    std::vector<RectI> extraWordRects;
    std::string hoveredWordPart;
    size_t hoveredRowStart = wStart;
    size_t hoveredRowEnd = wEnd;
    std::vector<OcrWordBox> crossPrevWords;
    std::vector<OcrWordBox> crossNextWords;

    if (queryRowRects) {
        std::vector<RectI> wordRows;
        if (queryRowRects(wStart, wEnd, wordRows) && !wordRows.empty()) {
            if (wordRows.size() >= 2) {
                const size_t splitIdx = findFirstRowSplit(wStart, wEnd);
                if (splitIdx > wStart && splitIdx < wEnd) {
                    RectI rTop = wordRows.front();
                    RectI rBot = wordRows.back();
                    if (wordRows.size() > 2) {
                        queryBounds(wStart, splitIdx, rTop);
                        queryBounds(splitIdx, wEnd, rBot);
                    }
                    const int minRowH = std::max(8, std::min(rTop.height(), rBot.height()));
                    const bool paraGap = (rBot.top - rTop.bottom) >= std::max(10, (minRowH * 2) / 3);
                    const bool hyphenAtSplit =
                        (sc == TokenScript::Latin && !paraGap && splitIdx >= wStart + 2 &&
                         isLineBreakHyphenCp(cps[splitIdx - 1]) &&
                         isLatinLetterCp(cps[splitIdx - 2]) && isLatinLetterCp(cps[splitIdx]));
                    const bool pickTop = pointToRectDistSq(cursorX, cursorY, rTop) <=
                                         pointToRectDistSq(cursorX, cursorY, rBot);
                    if (!hyphenAtSplit) {
                        // Adjacent visual lines glued without whitespace ("axonalconnections"): split cleanly
                        syntheticBreaks.push_back({ splitIdx, paraGap });
                        const size_t rawS = pickTop ? wStart : splitIdx;
                        const size_t rawE = pickTop ? splitIdx : wEnd;
                        wStart = rawS;
                        wEnd = rawE;
                        if (sc == TokenScript::Latin) trimLatinWordSpan(cps, wStart, wEnd);
                        if (wStart >= wEnd) return hit;
                        if (wStart != rawS || wEnd != rawE) {
                            queryBounds(wStart, wEnd, wordRect);
                        } else {
                            wordRect = pickTop ? rTop : rBot;
                        }
                        hoveredRowStart = wStart;
                        hoveredRowEnd = wEnd;
                    } else {
                        // Genuine cross-line hyphenated word ("dual-color" / "exci-tations")
                        bool hasOtherHyphen = false;
                        for (size_t k = wStart; k < wEnd; ++k) {
                            if (k != splitIdx - 1 && isLineBreakHyphenCp(cps[k])) { hasOtherHyphen = true; break; }
                        }
                        const std::string leftClean = cleanLookupToken(encodeCpsUtf8(cps, wStart, splitIdx - 1));
                        const std::string rightClean = cleanLookupToken(encodeCpsUtf8(cps, splitIdx, wEnd));
                        const bool keepHyphen = shouldKeepWrappedHyphen(
                            leftClean, rightClean, hasOtherHyphen, cps[splitIdx - 1], isKnownWord);
                        if (!keepHyphen) strippedCpIndices.push_back(splitIdx - 1);
                        wordRect = pickTop ? rTop : rBot;
                        const RectI otherRect = pickTop ? rBot : rTop;
                        if (!otherRect.empty()) extraWordRects.push_back(otherRect);
                        hoveredRowStart = pickTop ? wStart : splitIdx;
                        hoveredRowEnd = pickTop ? splitIdx : wEnd;
                        hoveredWordPart = trimAscii(encodeCpsUtf8(cps, hoveredRowStart, hoveredRowEnd));
                        if (pickTop && !rBot.empty()) {
                            crossNextWords.push_back({ trimAscii(encodeCpsUtf8(cps, splitIdx, wEnd)), rBot });
                        } else if (!pickTop && !rTop.empty()) {
                            crossPrevWords.push_back({ trimAscii(encodeCpsUtf8(cps, wStart, splitIdx)), rTop });
                        }
                    }
                }
            } else {
                wordRect = wordRows[0];
                // Guard against off-screen / zero-rect page headers/footers concatenated into the first/last
                // prose word in PDF.js (e.g. rotated bioRxiv watermark "preprintreticulum" -> "reticulum").
                if (sc == TokenScript::Latin && wEnd - wStart >= 10 && !wordRect.empty() && isKnownWord) {
                    const std::string rawClean = cleanLookupToken(encodeCpsUtf8(cps, wStart, wEnd));
                    if (!rawClean.empty() && !isKnownWord(rawClean)) {
                        auto charOnWordRow = [&](size_t ci) -> bool {
                            RectI cr{};
                            if (!queryBounds(ci, ci + 1, cr) || cr.empty()) return false;
                            const int tol = std::max(14, wordRect.height());
                            return cr.bottom >= wordRect.top - tol && cr.top <= wordRect.bottom + tol &&
                                   cr.right >= wordRect.left - tol && cr.left <= wordRect.right + tol;
                        };
                        if (!charOnWordRow(wStart) && charOnWordRow(wEnd - 1)) {
                            size_t lo = wStart + 1, hi = wEnd - 1;
                            while (lo < hi && !isCancelled()) {
                                const size_t mid = lo + (hi - lo) / 2;
                                if (charOnWordRow(mid)) hi = mid;
                                else lo = mid + 1;
                            }
                            if (lo > wStart && lo < wEnd) {
                                syntheticBreaks.push_back({ lo, /*paragraphBreak=*/true });
                                wStart = lo;
                                trimLatinWordSpan(cps, wStart, wEnd);
                                if (wStart >= wEnd) return hit;
                                queryBounds(wStart, wEnd, wordRect);
                                hoveredRowStart = wStart;
                                hoveredRowEnd = wEnd;
                            }
                        } else if (charOnWordRow(wStart) && !charOnWordRow(wEnd - 1)) {
                            size_t lo = wStart, hi = wEnd - 1;
                            while (lo + 1 < hi && !isCancelled()) {
                                const size_t mid = lo + (hi - lo) / 2;
                                if (charOnWordRow(mid)) lo = mid;
                                else hi = mid;
                            }
                            if (hi > wStart && hi < wEnd) {
                                syntheticBreaks.push_back({ hi, /*paragraphBreak=*/true });
                                wEnd = hi;
                                trimLatinWordSpan(cps, wStart, wEnd);
                                if (wStart >= wEnd) return hit;
                                queryBounds(wStart, wEnd, wordRect);
                                hoveredRowStart = wStart;
                                hoveredRowEnd = wEnd;
                            }
                        }
                    }
                }
            }
        }
    }

    if (wordRect.empty() && (!queryBounds(wStart, wEnd, wordRect) || wordRect.empty())) return hit;

    // Also handle explicit newline hyphenated wraps ("dual-\ncolor") when cursor landed on either half
    if (sc == TokenScript::Latin && extraWordRects.empty() && !isCancelled()) {
        // Case A: hovered left half followed by hyphen + newline + next-line Latin word
        if (wEnd < cps.size() && isLineBreakHyphenCp(cps[wEnd])) {
            const size_t hyIdx = wEnd;
            size_t p = hyIdx + 1;
            bool sawNl = false;
            while (p < cps.size() && (isHorizontalWsCp(cps[p]) || cps[p] == '\r' || cps[p] == '\n')) {
                if (cps[p] == '\r' || cps[p] == '\n') sawNl = true;
                ++p;
            }
            if (sawNl && p < cps.size() && isLatinLetterCp(cps[p])) {
                size_t nStart = p, nEnd = p + 1;
                while (nEnd < cps.size() && isLatinBody(nEnd)) ++nEnd;
                trimLatinWordSpan(cps, nStart, nEnd);
                RectI rightRect{};
                if (nStart == p && nEnd > nStart && queryBounds(nStart, nEnd, rightRect) && !rightRect.empty() &&
                    rightRect.top > wordRect.top + std::max(4, std::min(wordRect.height(), rightRect.height()) / 3)) {
                    RectI leftRect = wordRect;
                    RectI withHy{};
                    if (queryBounds(wStart, hyIdx + 1, withHy) && !withHy.empty() &&
                        std::abs(((withHy.top + withHy.bottom) / 2) - ((wordRect.top + wordRect.bottom) / 2)) <=
                            std::max(6, wordRect.height() / 2)) {
                        leftRect = withHy;
                    }
                    bool hasOtherHyphen = false;
                    for (size_t k = wStart; k < hyIdx; ++k) if (isLineBreakHyphenCp(cps[k])) hasOtherHyphen = true;
                    for (size_t k = nStart; k < nEnd; ++k) if (isLineBreakHyphenCp(cps[k])) hasOtherHyphen = true;
                    const std::string leftClean = cleanLookupToken(encodeCpsUtf8(cps, wStart, hyIdx));
                    const std::string rightClean = cleanLookupToken(encodeCpsUtf8(cps, nStart, nEnd));
                    const bool keepHyphen = shouldKeepWrappedHyphen(
                        leftClean, rightClean, hasOtherHyphen, cps[hyIdx], isKnownWord);
                    for (size_t k = hyIdx + (keepHyphen ? 1u : 0u); k < nStart; ++k) strippedCpIndices.push_back(k);
                    hoveredRowStart = wStart;
                    hoveredRowEnd = hyIdx + 1;
                    hoveredWordPart = trimAscii(encodeCpsUtf8(cps, wStart, hyIdx + 1));
                    wEnd = nEnd;
                    wordRect = leftRect;
                    extraWordRects.push_back(rightRect);
                    crossNextWords.push_back({ trimAscii(encodeCpsUtf8(cps, nStart, nEnd)), rightRect });
                }
            }
        }
        // Case B: hovered right half preceded by prev-line Latin word + hyphen + newline
        if (extraWordRects.empty() && wStart >= 3) {
            size_t p = wStart;
            bool sawNl = false;
            while (p > 0 && (isHorizontalWsCp(cps[p - 1]) || cps[p - 1] == '\r' || cps[p - 1] == '\n')) {
                if (cps[p - 1] == '\r' || cps[p - 1] == '\n') sawNl = true;
                --p;
            }
            if (sawNl && p >= 2 && isLineBreakHyphenCp(cps[p - 1]) && isLatinLetterCp(cps[p - 2])) {
                const size_t hyIdx = p - 1;
                size_t pStart = hyIdx - 1;
                while (pStart > 0 && isLatinBody(pStart - 1)) --pStart;
                size_t pEnd = hyIdx;
                trimLatinWordSpan(cps, pStart, pEnd);
                RectI leftRect{};
                if (pEnd == hyIdx && pStart < hyIdx &&
                    queryBounds(pStart, hyIdx + 1, leftRect) && !leftRect.empty() &&
                    wordRect.top > leftRect.top + std::max(4, std::min(wordRect.height(), leftRect.height()) / 3)) {
                    bool hasOtherHyphen = false;
                    for (size_t k = pStart; k < hyIdx; ++k) if (isLineBreakHyphenCp(cps[k])) hasOtherHyphen = true;
                    for (size_t k = wStart; k < wEnd; ++k) if (isLineBreakHyphenCp(cps[k])) hasOtherHyphen = true;
                    const std::string leftClean = cleanLookupToken(encodeCpsUtf8(cps, pStart, hyIdx));
                    const std::string rightClean = cleanLookupToken(encodeCpsUtf8(cps, wStart, wEnd));
                    const bool keepHyphen = shouldKeepWrappedHyphen(
                        leftClean, rightClean, hasOtherHyphen, cps[hyIdx], isKnownWord);
                    for (size_t k = hyIdx + (keepHyphen ? 1u : 0u); k < wStart; ++k) strippedCpIndices.push_back(k);
                    hoveredRowStart = wStart;
                    hoveredRowEnd = wEnd;
                    hoveredWordPart = trimAscii(encodeCpsUtf8(cps, wStart, wEnd));
                    wStart = pStart;
                    extraWordRects.push_back(leftRect);
                    crossPrevWords.push_back({ trimAscii(encodeCpsUtf8(cps, pStart, hyIdx + 1)), leftRect });
                }
            }
        }
    }

    const int maxW = static_cast<int>(std::lround(720.0f * scale));
    const int maxH = static_cast<int>(std::lround(160.0f * scale));
    if (wordRect.width() < 2 || wordRect.width() > maxW ||
        wordRect.height() < 5 || wordRect.height() > maxH) {
        return hit;
    }
    if (!wordRect.contains(cursorX, cursorY, padX, padY)) {
        return hit;
    }

    // Scan local sentence neighborhood for other line-wrap glued tokens (e.g. "prismimplantation",
    // "simultaneouslymapped", "AbstractThe", "dendrites20.During") so sentence extraction & LLM context
    // preserve exact spaces and paragraph breaks without walking every line in the document.
    if (queryRowRects && !isCancelled()) {
        const size_t scanLo = (wStart > 220) ? (wStart - 220) : 0;
        const size_t scanHi = std::min(cps.size(), wEnd + 220);
        struct SuspectTok { size_t s, e, dist; };
        std::vector<SuspectTok> suspects;
        auto isGluePunctBeforeLetter = [](uint32_t c) {
            return c == '.' || c == ',' || c == ';' || c == ':' || c == '!' || c == '?' ||
                   c == ')' || c == ']' || c == '+' || c == '%' || c == 0x201D || c == 0x2019;
        };
        auto isGlueOpenAfterLetter = [](uint32_t c) {
            return c == '(' || c == '[' || c == 0x201C;
        };

        for (size_t p = scanLo; p < scanHi; ) {
            while (p < scanHi && isAnyWsCp(cps[p])) ++p;
            if (p >= scanHi) break;
            const size_t tStart = p;
            while (p < scanHi && !isAnyWsCp(cps[p])) ++p;
            const size_t tEnd = p;
            if (tEnd <= tStart + 1) continue;
            if (tStart >= wStart && tEnd <= wEnd) continue;

            bool suspect = false;
            bool hasLatin = false;
            for (size_t k = tStart; k < tEnd; ++k) {
                const uint32_t c = cps[k];
                if (isLatinLetterCp(c)) hasLatin = true;
                if (k + 1 < tEnd) {
                    const uint32_t nxt = cps[k + 1];
                    if (isGluePunctBeforeLetter(c) && isUnicodeLetterCp(nxt)) { suspect = true; break; }
                    if (isUnicodeLetterCp(c) && isGlueOpenAfterLetter(nxt)) { suspect = true; break; }
                    if (((isUnicodeLetterCp(c) && !isUnicodeUpperCp(c)) || (c >= '0' && c <= '9')) && isUnicodeUpperCp(nxt)) {
                        suspect = true; break;
                    }
                    if ((c >= '0' && c <= '9') && isUnicodeLetterCp(nxt)) {
                        suspect = true; break;
                    }
                    if (k > tStart && isLineBreakHyphenCp(c) &&
                        isLatinLetterCp(cps[k - 1]) && isLatinLetterCp(nxt)) {
                        suspect = true; break;
                    }
                }
            }
            if (!suspect && hasLatin && isKnownWord) {
                std::string cleanTok = cleanLookupToken(encodeCpsUtf8(cps, tStart, tEnd));
                // Strip trailing footnote digits before dictionary check ("neurons47" is valid, not glued)
                while (!cleanTok.empty() && isAsciiDigit(cleanTok.back())) cleanTok.pop_back();
                if (cleanTok.size() >= 3 && !isKnownWord(cleanTok)) {
                    suspect = true;
                }
            }
            if (suspect) {
                const size_t mid = (tStart + tEnd) / 2;
                const size_t dist = (mid >= wStart) ? (mid - wStart) : (wStart - mid);
                suspects.push_back({ tStart, tEnd, dist });
            }
        }

        std::sort(suspects.begin(), suspects.end(), [](const SuspectTok& a, const SuspectTok& b) {
            return a.dist < b.dist;
        });
        constexpr size_t kMaxSuspectQueries = 24;
        if (suspects.size() > kMaxSuspectQueries) suspects.resize(kMaxSuspectQueries);

        for (const auto& st : suspects) {
            if (isCancelled()) break;
            size_t curS = st.s;
            for (int splits = 0; splits < 2 && curS + 1 < st.e && !isCancelled(); ++splits) {
                std::vector<RectI> rows;
                if (!queryRowRects(curS, st.e, rows)) break;
                if (rows.size() < 2) {
                    // Only check for off-screen/zero-rect page headers/footers glued onto a prose boundary
                    // (e.g. "the.CC-BY-NC-ND") when `rows[0]` is physically way too narrow for `st.e - curS`
                    // characters — costs 0 UIA IPCs on normal prose words!
                    if (rows.size() == 1 && (st.e - curS) >= 8 &&
                        rows[0].width() < static_cast<int>((st.e - curS) * std::max(4, rows[0].height() / 5))) {
                        const RectI& rr = rows[0];
                        auto onRow = [&](size_t ci) -> bool {
                            RectI cr{};
                            if (!queryBounds(ci, ci + 1, cr) || cr.empty()) return false;
                            const int tol = std::max(14, rr.height());
                            return cr.bottom >= rr.top - tol && cr.top <= rr.bottom + tol;
                        };
                        const bool firstVis = onRow(curS);
                        const bool lastVis = onRow(st.e - 1);
                        if (firstVis != lastVis) {
                            size_t lo = curS, hi = st.e - 1;
                            while (lo + 1 < hi && !isCancelled()) {
                                const size_t mid = lo + (hi - lo) / 2;
                                if (onRow(mid) == firstVis) lo = mid;
                                else hi = mid;
                            }
                            if (hi > curS && hi < st.e && !(hi > wStart && hi < wEnd)) {
                                syntheticBreaks.push_back({ hi, /*paragraphBreak=*/true });
                            }
                        }
                    }
                    break;
                }
                const size_t splitIdx = findFirstRowSplit(curS, st.e);
                if (splitIdx <= curS || splitIdx >= st.e) break;
                if (splitIdx > wStart && splitIdx < wEnd) {
                    curS = splitIdx;
                    continue;
                }
                const int minRowH = std::max(8, std::min(rows[0].height(), rows[1].height()));
                const bool paraGap = (rows[1].top - rows[0].bottom) >= std::max(10, (minRowH * 2) / 3);
                const bool hyphenAtSplit =
                    (!paraGap && splitIdx >= curS + 2 && isLineBreakHyphenCp(cps[splitIdx - 1]) &&
                     isLatinLetterCp(cps[splitIdx - 2]) && isLatinLetterCp(cps[splitIdx]));
                if (hyphenAtSplit) {
                    bool hasOtherHyphen = false;
                    for (size_t k = curS; k < st.e; ++k) {
                        if (k != splitIdx - 1 && isLineBreakHyphenCp(cps[k])) { hasOtherHyphen = true; break; }
                    }
                    const std::string leftClean = cleanLookupToken(encodeCpsUtf8(cps, curS, splitIdx - 1));
                    const std::string rightClean = cleanLookupToken(encodeCpsUtf8(cps, splitIdx, st.e));
                    if (!shouldKeepWrappedHyphen(leftClean, rightClean, hasOtherHyphen, cps[splitIdx - 1], isKnownWord)) {
                        strippedCpIndices.push_back(splitIdx - 1);
                    }
                } else {
                    syntheticBreaks.push_back({ splitIdx, paraGap });
                }
                curS = splitIdx;
            }
        }
    }

    if (!syntheticBreaks.empty() || !strippedCpIndices.empty()) {
        std::sort(syntheticBreaks.begin(), syntheticBreaks.end(),
                  [](const SyntheticLineBreak& a, const SyntheticLineBreak& b) { return a.cpIdx < b.cpIdx; });
        syntheticBreaks.erase(
            std::unique(syntheticBreaks.begin(), syntheticBreaks.end(),
                        [](const SyntheticLineBreak& a, const SyntheticLineBreak& b) { return a.cpIdx == b.cpIdx; }),
            syntheticBreaks.end());
        std::sort(strippedCpIndices.begin(), strippedCpIndices.end());
        strippedCpIndices.erase(std::unique(strippedCpIndices.begin(), strippedCpIndices.end()),
                                strippedCpIndices.end());
        buildUtf8WithSpans(cps, syntheticBreaks, strippedCpIndices, fullUtf8, cpByteStart, cpByteEnd);
    }

    auto hasSyntheticBreakAt = [&](size_t cpIdx) -> bool {
        return std::binary_search(syntheticBreaks.begin(), syntheticBreaks.end(),
                                  SyntheticLineBreak{ cpIdx, false },
                                  [](const SyntheticLineBreak& a, const SyntheticLineBreak& b) {
                                      return a.cpIdx < b.cpIdx;
                                  });
    };

    if (wStart >= wEnd || cpByteEnd[wEnd - 1] <= cpByteStart[wStart]) return hit;
    const size_t wordByteStart = cpByteStart[wStart];
    const size_t wordByteEnd = cpByteEnd[wEnd - 1];
    const std::string word = trimAscii(fullUtf8.substr(wordByteStart, wordByteEnd - wordByteStart));
    if (word.empty() || word.size() > 96) return hit;

    // Populate exact per-grapheme `lineWords` boxes in a local neighborhood around `[hoveredRowStart, hoveredRowEnd)`
    // on the hovered visual row so LLM compound expansion (`医` -> `お医者`, Thai compounds) or
    // affix/clitic stripping (`한국말을` -> `한국말`, `L'intelligence` -> `intelligence`) snaps to
    // 100% exact OS bounds across every script.
    const bool populateCharBoxes =
        (sc == TokenScript::Cjk || sc == TokenScript::Kana ||
         sc == TokenScript::Hangul || sc == TokenScript::UnspacedBrahmic);
    if (populateCharBoxes) {
        const int maxNeighbors = (sc == TokenScript::UnspacedBrahmic) ? 16 : 10;
        const int rowTolY = std::max(6, wordRect.height() * 3 / 4);
        const int wordMidY = (wordRect.top + wordRect.bottom) / 2;

        // Collect graphemes inside `[hoveredRowStart, hoveredRowEnd)` first (reusing `wordRect` when single-grapheme).
        std::vector<OcrWordBox> midBoxes;
        {
            size_t firstNext = hoveredRowStart + 1;
            while (firstNext < hoveredRowEnd && isUnicodeCombiningMarkCp(cps[firstNext])) ++firstNext;
            if (firstNext == hoveredRowEnd) {
                midBoxes.push_back({ !hoveredWordPart.empty() ? hoveredWordPart : word, wordRect });
            } else {
                for (size_t c = hoveredRowStart; c < hoveredRowEnd && !isCancelled(); ) {
                    size_t cNext = c + 1;
                    while (cNext < hoveredRowEnd && isUnicodeCombiningMarkCp(cps[cNext])) ++cNext;
                    if (cpByteEnd[cNext - 1] > cpByteStart[c]) {
                        std::string chUtf8 = fullUtf8.substr(cpByteStart[c], cpByteEnd[cNext - 1] - cpByteStart[c]);
                        if (!trimAscii(chUtf8).empty()) {
                            RectI chRect{};
                            if (queryBounds(c, cNext, chRect) && !chRect.empty()) {
                                const int chMidY = (chRect.top + chRect.bottom) / 2;
                                if (std::abs(chMidY - wordMidY) <= rowTolY) {
                                    midBoxes.push_back({ std::move(chUtf8), chRect });
                                }
                            }
                        }
                    }
                    c = cNext;
                }
            }
        }

        // Walk outward from `[hoveredRowStart, hoveredRowEnd)` and stop on the first wrapped row transition so we
        // never burn synchronous OS AX/UIA IPC calls on characters from adjacent wrapped lines.
        std::vector<OcrWordBox> leftBoxes;
        size_t posL = hoveredRowStart;
        for (int back = 0; back < maxNeighbors && posL > 0 && !isCancelled(); ++back) {
            if (cps[posL - 1] == '\n' || cps[posL - 1] == '\r' || hasSyntheticBreakAt(posL)) break;
            const size_t cEnd = posL;
            size_t cStart = posL - 1;
            while (cStart > 0 && isUnicodeCombiningMarkCp(cps[cStart])) --cStart;
            posL = cStart;
            if (cpByteEnd[cEnd - 1] <= cpByteStart[cStart]) continue;
            std::string chUtf8 = fullUtf8.substr(cpByteStart[cStart], cpByteEnd[cEnd - 1] - cpByteStart[cStart]);
            if (trimAscii(chUtf8).empty()) continue;
            RectI chRect{};
            if (!queryBounds(cStart, cEnd, chRect) || chRect.empty()) break;
            const int chMidY = (chRect.top + chRect.bottom) / 2;
            if (std::abs(chMidY - wordMidY) > rowTolY) break;
            leftBoxes.push_back({ std::move(chUtf8), chRect });
        }

        std::vector<OcrWordBox> rightBoxes;
        size_t posR = hoveredRowEnd;
        for (int fwd = 0; fwd < maxNeighbors && posR < cps.size() && !isCancelled(); ++fwd) {
            if (cps[posR] == '\n' || cps[posR] == '\r' || hasSyntheticBreakAt(posR)) break;
            const size_t cStart = posR;
            size_t cEnd = posR + 1;
            while (cEnd < cps.size() && isUnicodeCombiningMarkCp(cps[cEnd])) ++cEnd;
            posR = cEnd;
            if (cpByteEnd[cEnd - 1] <= cpByteStart[cStart]) continue;
            std::string chUtf8 = fullUtf8.substr(cpByteStart[cStart], cpByteEnd[cEnd - 1] - cpByteStart[cStart]);
            if (trimAscii(chUtf8).empty()) continue;
            RectI chRect{};
            if (!queryBounds(cStart, cEnd, chRect) || chRect.empty()) break;
            const int chMidY = (chRect.top + chRect.bottom) / 2;
            if (std::abs(chMidY - wordMidY) > rowTolY) break;
            rightBoxes.push_back({ std::move(chUtf8), chRect });
        }

        hit.lineWords.reserve(leftBoxes.size() + midBoxes.size() + rightBoxes.size());
        for (size_t i = leftBoxes.size(); i > 0; --i) {
            hit.lineWords.push_back(std::move(leftBoxes[i - 1]));
        }
        for (auto& b : midBoxes) hit.lineWords.push_back(std::move(b));
        for (auto& b : rightBoxes) hit.lineWords.push_back(std::move(b));
    } else {
        // Populate up to 2 neighboring spaced words on each side on the same visual row, AND split
        // elided/hyphenated tokens (e.g. `L'intelligence`, `non-interactive`) into exact sub-parts so
        // both sub-token stripping and multi-word LLM expansions get exact OS bounds.
        auto isWordMember = [&](size_t pos, TokenScript targetSc) -> bool {
            if (pos >= cps.size()) return false;
            const uint32_t c = cps[pos];
            if (isUnicodeCombiningMarkCp(c)) return true;
            if (charScript(pos) == targetSc) return true;
            if (targetSc == TokenScript::Latin && isSelectableWordJoiner(c) &&
                pos > 0 && pos + 1 < cps.size() &&
                charScript(pos - 1) == TokenScript::Latin && charScript(pos + 1) == TokenScript::Latin) {
                return true;
            }
            return false;
        };
        struct WordSpanIdx { size_t s, e; };
        std::vector<WordSpanIdx> leftSpans;
        size_t curL = hoveredRowStart;
        for (int cnt = 0; cnt < 2 && curL > 0; ++cnt) {
            if (hasSyntheticBreakAt(curL)) break;
            while (curL > 0 && cps[curL - 1] != '\n' && cps[curL - 1] != '\r' && !hasSyntheticBreakAt(curL) &&
                   charScript(curL - 1) == TokenScript::None && !isUnicodeCombiningMarkCp(cps[curL - 1])) {
                --curL;
            }
            if (curL == 0 || cps[curL - 1] == '\n' || cps[curL - 1] == '\r' || hasSyntheticBreakAt(curL)) break;
            const size_t e = curL;
            size_t basePos = e - 1;
            while (basePos > 0 && isUnicodeCombiningMarkCp(cps[basePos])) --basePos;
            const TokenScript lSc = charScript(basePos);
            if (lSc == TokenScript::None) break;
            size_t s = basePos;
            while (s > 0 && !hasSyntheticBreakAt(s) && isWordMember(s - 1, lSc)) --s;
            leftSpans.push_back({ s, e });
            curL = s;
        }
        std::vector<WordSpanIdx> rightSpans;
        size_t curR = hoveredRowEnd;
        for (int cnt = 0; cnt < 2 && curR < cps.size(); ++cnt) {
            if (hasSyntheticBreakAt(curR)) break;
            while (curR < cps.size() && cps[curR] != '\n' && cps[curR] != '\r' && !hasSyntheticBreakAt(curR) &&
                   charScript(curR) == TokenScript::None) {
                ++curR;
            }
            if (curR >= cps.size() || cps[curR] == '\n' || cps[curR] == '\r' || hasSyntheticBreakAt(curR)) break;
            const size_t s = curR;
            const TokenScript rSc = charScript(s);
            size_t e = s + 1;
            while (e < cps.size() && !hasSyntheticBreakAt(e) && isWordMember(e, rSc)) ++e;
            rightSpans.push_back({ s, e });
            curR = e;
        }

        const int rowTolY = std::max(6, wordRect.height() * 3 / 4);
        const int wordMidY = (wordRect.top + wordRect.bottom) / 2;
        auto pushSpanBoxInto = [&](std::vector<OcrWordBox>& dst, size_t s, size_t e) -> bool {
            if (isCancelled() || s >= e || cpByteEnd[e - 1] <= cpByteStart[s]) return false;
            std::string wTxt = trimAscii(fullUtf8.substr(cpByteStart[s], cpByteEnd[e - 1] - cpByteStart[s]));
            if (wTxt.empty()) return false;
            RectI r{};
            if (queryBounds(s, e, r) && !r.empty()) {
                if (std::abs(((r.top + r.bottom) / 2) - wordMidY) <= rowTolY) {
                    dst.push_back({ std::move(wTxt), r });
                    return true;
                }
            }
            return false;
        };
        std::vector<OcrWordBox> leftWordBoxes;
        for (size_t i = 0; i < leftSpans.size() && !isCancelled(); ++i) {
            if (!pushSpanBoxInto(leftWordBoxes, leftSpans[i].s, leftSpans[i].e)) break;
        }
        for (size_t i = leftWordBoxes.size(); i > 0; --i) {
            hit.lineWords.push_back(std::move(leftWordBoxes[i - 1]));
        }
        const std::string& rowWordText = !hoveredWordPart.empty() ? hoveredWordPart : word;
        bool hasJoiner = false;
        for (size_t k = hoveredRowStart; k < hoveredRowEnd; ++k) {
            if (isSelectableWordJoiner(cps[k])) { hasJoiner = true; break; }
        }
        if (hasJoiner) {
            size_t segStart = hoveredRowStart;
            size_t pushedParts = 0;
            for (size_t k = hoveredRowStart; k <= hoveredRowEnd && !isCancelled(); ++k) {
                if (k == hoveredRowEnd || isSelectableWordJoiner(cps[k])) {
                    if (k > segStart && pushSpanBoxInto(hit.lineWords, segStart, k)) ++pushedParts;
                    if (k < hoveredRowEnd && pushSpanBoxInto(hit.lineWords, k, k + 1)) ++pushedParts;
                    segStart = k + 1;
                }
            }
            if (pushedParts == 0) hit.lineWords.push_back({ rowWordText, wordRect });
        } else {
            hit.lineWords.push_back({ rowWordText, wordRect });
        }
        for (const auto& sp : rightSpans) {
            if (isCancelled() || !pushSpanBoxInto(hit.lineWords, sp.s, sp.e)) break;
        }
    }

    RectI paraRect = wordRect;
    for (const auto& lw : hit.lineWords) {
        paraRect.left = std::min(paraRect.left, lw.screenRect.left);
        paraRect.top = std::min(paraRect.top, lw.screenRect.top);
        paraRect.right = std::max(paraRect.right, lw.screenRect.right);
        paraRect.bottom = std::max(paraRect.bottom, lw.screenRect.bottom);
    }

    std::string sentence;
    size_t wordOffsetInSentence = 0;
    bool sentTruncated = false;
    extractSentenceAroundSpan(fullUtf8, wordByteStart, word.size(),
                              sentence, wordOffsetInSentence, &sentTruncated);

    // Build bounded multi-line paragraphContext, structured hoveredLine offsets, and spatialLinesContext
    size_t pStart = 0, pEnd = fullUtf8.size();
    clampParagraphSpanByVisualUnits(fullUtf8, wordByteStart, word.size(), pStart, pEnd, 720, 300);
    auto isTrimWs = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (pStart < wordByteStart && isTrimWs(fullUtf8[pStart])) ++pStart;
    while (pEnd > wordByteEnd && isTrimWs(fullUtf8[pEnd - 1])) --pEnd;
    std::string paraCtx = (pEnd > pStart) ? fullUtf8.substr(pStart, pEnd - pStart) : std::string{};
    const size_t wordOffsetInParagraph =
        (wordByteStart >= pStart && wordByteEnd <= pEnd) ? (wordByteStart - pStart) : std::string::npos;
    const size_t wordLenInParagraph =
        (wordOffsetInParagraph != std::string::npos) ? (wordByteEnd - wordByteStart) : 0;

    std::string hoveredLine;
    size_t wordOffsetInLine = std::string::npos;
    size_t wordLenInLine = 0;
    std::string spatial;
    {
        struct LineSpan { size_t b0, b1; bool blank; };
        std::vector<LineSpan> rawLines;
        int curLineIdx = -1;
        size_t lStart = pStart;
        for (size_t pos = pStart; pos <= pEnd; ++pos) {
            if (pos == pEnd || fullUtf8[pos] == '\n') {
                const std::string trimmedLine = trimAscii(fullUtf8.substr(lStart, pos - lStart));
                const bool isCur = (curLineIdx < 0 && wordByteStart >= lStart && wordByteStart <= pos);
                if (isCur) curLineIdx = static_cast<int>(rawLines.size());
                rawLines.push_back({ lStart, pos, trimmedLine.empty() && !isCur });
                lStart = pos + 1;
            }
        }
        if (curLineIdx >= 0) {
            const auto& curLs = rawLines[static_cast<size_t>(curLineIdx)];
            size_t lb0 = curLs.b0, lb1 = curLs.b1;
            while (lb0 < wordByteStart && isTrimWs(fullUtf8[lb0])) ++lb0;
            while (lb1 > wordByteEnd && isTrimWs(fullUtf8[lb1 - 1])) --lb1;
            if (lb1 > lb0 && wordByteStart >= lb0 && wordByteEnd <= lb1) {
                hoveredLine = fullUtf8.substr(lb0, lb1 - lb0);
                wordOffsetInLine = wordByteStart - lb0;
                wordLenInLine = wordByteEnd - wordByteStart;
            }

            int w0 = curLineIdx;
            while (w0 > 0 && (curLineIdx - w0) < 4 && !rawLines[static_cast<size_t>(w0 - 1)].blank) {
                --w0;
            }
            int w1 = curLineIdx;
            while (w1 + 1 < static_cast<int>(rawLines.size()) && (w1 - curLineIdx) < 4 &&
                   !rawLines[static_cast<size_t>(w1 + 1)].blank) {
                ++w1;
            }
            for (int li = w0; li <= w1; ++li) {
                const auto& ls = rawLines[static_cast<size_t>(li)];
                if (ls.blank) continue;
                std::string lineTxt = fullUtf8.substr(ls.b0, ls.b1 - ls.b0);
                if (li == curLineIdx && wordByteStart >= ls.b0 && wordByteEnd <= ls.b1) {
                    const size_t rel0 = wordByteStart - ls.b0;
                    const size_t rel1 = wordByteEnd - ls.b0;
                    lineTxt.insert(rel1, "]]");
                    lineTxt.insert(rel0, "[[");
                }
                lineTxt = trimAscii(lineTxt);
                if (lineTxt.empty()) continue;
                if (!spatial.empty()) spatial.push_back('\n');
                spatial += lineTxt;
            }
        }
    }

    hit.found = true;
    hit.fromDirectText = true;
    hit.word = word;
    hit.rawToken = word;
    hit.hoveredWordPart = std::move(hoveredWordPart);
    hit.wordRect = wordRect;
    hit.extraWordRects = std::move(extraWordRects);
    hit.prevLineWords = std::move(crossPrevWords);
    hit.nextLineWords = std::move(crossNextWords);
    hit.paragraphRect = paraRect;
    hit.sentence = std::move(sentence);
    hit.paragraphContext = std::move(paraCtx);
    hit.hoveredLine = std::move(hoveredLine);
    hit.spatialLinesContext = std::move(spatial);
    hit.wordOffsetInSentence = wordOffsetInSentence;
    hit.wordLenInSentence = word.size();
    hit.wordOffsetInParagraph = wordOffsetInParagraph;
    hit.wordLenInParagraph = wordLenInParagraph;
    hit.wordOffsetInLine = wordOffsetInLine;
    hit.wordLenInLine = wordLenInLine;
    hit.isProvisionalCjkChar = provisionalCjk;
    hit.hasSentenceContext = textLooksLikeSentenceContext(
        !hit.paragraphContext.empty() ? hit.paragraphContext : hit.sentence,
        hit.word,
        /*checkOcrGarbled=*/false);
    hit.sentenceTruncated = sentTruncated;
    return hit;
}

RectI resolveDirectTextWordRect(const std::vector<OcrWordBox>& lineWords,
                                const std::string& targetWord,
                                int cursorX) {
    const std::string want = trimAscii(targetWord);
    if (want.empty() || lineWords.empty()) return {};
    const bool trMode = hasTurkishSpecificChars(want);
    const std::string wantLow = toLowerUtf8(want, trMode);

    RectI bestRect{};
    int bestDist = 1000000;
    for (size_t i = 0; i < lineWords.size(); ++i) {
        if (lineWords[i].screenRect.empty() || lineWords[i].text.empty()) continue;
        std::string accNoSpace;
        std::string accVisual;
        std::string accSpaced;
        RectI u = lineWords[i].screenRect;
        for (size_t j = i; j < lineWords.size(); ++j) {
            const auto& wb = lineWords[j];
            if (wb.screenRect.empty() || wb.text.empty()) break;
            if (j > i) {
                const auto& prev = lineWords[j - 1];
                if (std::abs(wb.screenRect.top - prev.screenRect.top) >
                    std::max(12, prev.screenRect.height())) {
                    break;
                }
                const int gapX = std::max(wb.screenRect.left - prev.screenRect.right,
                                          prev.screenRect.left - wb.screenRect.right);
                if (gapX >= std::max(2, prev.screenRect.height() / 5)) {
                    accVisual.push_back(' ');
                }
                accSpaced.push_back(' ');
            }
            accNoSpace += wb.text;
            accVisual += wb.text;
            accSpaced += wb.text;
            u.left = std::min(u.left, wb.screenRect.left);
            u.top = std::min(u.top, wb.screenRect.top);
            u.right = std::max(u.right, wb.screenRect.right);
            u.bottom = std::max(u.bottom, wb.screenRect.bottom);

            const std::string lowNoSpace = toLowerUtf8(accNoSpace, trMode);
            const std::string lowVisual = toLowerUtf8(accVisual, trMode);
            const std::string lowSpaced = toLowerUtf8(accSpaced, trMode);
            if (lowNoSpace == wantLow || lowVisual == wantLow || lowSpaced == wantLow) {
                const int d = (cursorX < u.left) ? (u.left - cursorX)
                            : ((cursorX > u.right) ? (cursorX - u.right) : 0);
                if (bestRect.empty() || d < bestDist) {
                    bestDist = d;
                    bestRect = u;
                }
                break;
            }
            if (lowNoSpace.size() > wantLow.size() && lowVisual.size() > wantLow.size() &&
                lowSpaced.size() > wantLow.size()) {
                break;
            }
        }
    }
    return bestRect;
}

} // namespace hoverdict
