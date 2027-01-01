#include "ocr/ocr_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace hoverdict {

namespace {

using namespace ocr_detail;

bool isStandaloneHyphenToken(const std::string& tok) {
    size_t hlen = trailingLineBreakHyphenLen(tok);
    return hlen > 0 && hlen == tok.size();
}

bool stripTrailingLineBreakHyphen(const std::string& tok, std::string& outStem) {
    size_t hlen = trailingLineBreakHyphenLen(tok);
    if (hlen == 0 || tok.size() <= hlen) return false;
    std::string stem = tok.substr(0, tok.size() - hlen);
    if (!isLatinLetterCp(lastCodepoint(stem))) return false;
    outStem = std::move(stem);
    return true;
}

bool linesHorizontallyCompatible(const RectI& a, const RectI& b, int avgLineH) {
    const int overlapL = std::max(a.left, b.left);
    const int overlapR = std::min(a.right, b.right);
    if (overlapR > overlapL) {
        const int minW = std::max(1, std::min(a.width(), b.width()));
        if ((overlapR - overlapL) >= minW * 0.25 || std::abs(a.left - b.left) <= avgLineH * 3) return true;
        const int cA = (a.left + a.right) / 2;
        const int cB = (b.left + b.right) / 2;
        return std::abs(cA - cB) <= std::max(a.width(), b.width()) / 2 + avgLineH;
    }
    return (overlapL - overlapR) <= static_cast<int>(std::lround(avgLineH * 1.2));
}

bool shouldInsertSpaceBetween(const std::string& prevText, const std::string& nextText,
                              bool sameLine, const RectI* prevRect, const RectI* nextRect, int lineH) {
    if (prevText.empty() || nextText.empty()) return false;
    uint32_t prevCp = lastCodepoint(prevText), nextCp = firstCodepoint(nextText);
    const bool prevUnspaced = isUnspacedScriptCp(prevCp);
    const bool nextUnspaced = isUnspacedScriptCp(nextCp);
    if (isCjkOrFullwidthPunct(prevCp) || isCjkOrFullwidthPunct(nextCp)) return false;
    if (prevUnspaced && nextUnspaced) return false;
    if (prevUnspaced != nextUnspaced) {
        return sameLine && prevRect && nextRect &&
               (nextRect->left - prevRect->right) >= std::max(4, static_cast<int>(std::round(lineH * 0.26)));
    }
    if (isHangulCp(prevCp) != isHangulCp(nextCp)) {
        if (!sameLine || !prevRect || !nextRect) return true;
        return (nextRect->left - prevRect->right) >= std::max(4, static_cast<int>(std::round(lineH * 0.26)));
    }
    if (sameLine && prevRect && nextRect && prevText.size() >= 2 && prevText.back() == '.') {
        const char beforeDot = prevText[prevText.size() - 2];
        const char nextFirst = nextText.front();
        const int tightGap = std::max(2, static_cast<int>(std::round(lineH * 0.14)));
        if ((nextRect->left - prevRect->right) <= tightGap &&
            (isAsciiAlpha(beforeDot) || isAsciiDigit(beforeDot) || beforeDot == '_') &&
            (isAsciiLower(nextFirst) || isAsciiDigit(nextFirst) || nextFirst == '_')) {
            return false;
        }
    }
    return true;
}

bool lineHasMathOrEastAsianGlyphs(const OcrLineBox& lb) {
    for (const auto& w : lb.words) {
        for (size_t pos = 0; pos < w.text.size(); ) {
            uint32_t cp = decodeUtf8Codepoint(w.text, pos);
            if (cp == '=' || cp == '+' || cp == '<' || cp == '>' || cp == '^' ||
                (cp >= 0x2200 && cp <= 0x22FF) || isGreekCp(cp) || isEastAsianWideCp(cp)) {
                return true;
            }
        }
    }
    return false;
}

bool lineIsCompactXHeightOnly(const OcrLineBox& lb) {
    bool hasLetter = false;
    for (const auto& w : lb.words) {
        for (size_t pos = 0; pos < w.text.size(); ) {
            uint32_t cp = decodeUtf8Codepoint(w.text, pos);
            if (isUnicodeLetterCp(cp)) hasLetter = true;
            if (isEastAsianWideCp(cp) || isUnicodeUpperCp(cp) ||
                (cp >= '0' && cp <= '9') || cp == '(' || cp == ')' || cp == '[' || cp == ']' ||
                cp == 'b' || cp == 'd' || cp == 'f' || cp == 'h' || cp == 'k' || cp == 'l' || cp == 't' ||
                cp == 'g' || cp == 'j' || cp == 'p' || cp == 'q' || cp == 'y') {
                return false;
            }
        }
    }
    return hasLetter;
}

bool lineHasMathGlyphs(const OcrLineBox& lb) {
    for (const auto& w : lb.words) {
        for (size_t pos = 0; pos < w.text.size(); ) {
            uint32_t cp = decodeUtf8Codepoint(w.text, pos);
            if (cp == '=' || cp == '+' || cp == '<' || cp == '>' || cp == '^' ||
                (cp >= 0x2200 && cp <= 0x22FF) || isGreekCp(cp)) return true;
        }
    }
    return false;
}

std::string joinLineWords(const OcrLineBox& lb) {
    std::string joined;
    for (size_t wi = 0; wi < lb.words.size(); ++wi) {
        if (wi > 0) joined.push_back(' ');
        joined += lb.words[wi].text;
    }
    return joined;
}

bool lineLooksLikeShortUiMenuItem(const OcrLineBox& lb) {
    if (lb.words.empty() || lb.words.size() > 3) return false;
    std::string joined = joinLineWords(lb);
    if (joined.empty()) return false;
    if (isUnspacedDominantUtf8(joined)) {
        std::string compact;
        for (const auto& w : lb.words) compact += w.text;
        if (countUtf8Codepoints(compact) > 5) return false;
        for (size_t k = 0; k < compact.size(); ++k) {
            if (sentenceTerminatorLen(compact, k) > 0) return false;
        }
        for (size_t pos = 0; pos < compact.size(); ) {
            uint32_t cp = decodeUtf8Codepoint(compact, pos);
            if (cp == 0x3001 || cp == 0xFF0C) return false;
        }
        return true;
    }
    if (joined.size() > 28 || trailingLineBreakHyphenLen(lb.words.back().text) > 0) return false;
    char lastCh = joined.back();
    if (lastCh == ',' || lastCh == ';' || lastCh == '.' || lastCh == '!' || lastCh == '?') return false;
    return isUnicodeUpperCp(firstCodepoint(lb.words.front().text)) &&
           isUnicodeUpperCp(firstCodepoint(lb.words.back().text));
}

bool lineIsStructuralCounterOrTagBar(const OcrLineBox& lb) {
    if (lb.words.empty() || lineHasMathGlyphs(lb)) return false;
    int multiLetterWords = 0;
    int numericOrSingleSym = 0;
    bool hasAtToken = false;
    bool hasMidDotOrPipe = false;
    bool hasSentenceEndPunct = false;

    for (const auto& wb : lb.words) {
        const std::string& raw = wb.text;
        if (raw.empty()) continue;
        if (raw == "\xC2\xB7" || raw == "\xE2\x80\xA2" || raw == "|" || raw == "\xE2\x80\xA7" ||
            raw.find("\xC2\xB7") != std::string::npos || raw.find("\xE2\x80\xA2") != std::string::npos) {
            hasMidDotOrPipe = true;
            continue;
        }
        if (raw.size() >= 3 && raw[0] == '@' &&
            (isAsciiAlpha(raw[1]) || isAsciiDigit(raw[1]) || raw[1] == '_')) {
            hasAtToken = true;
            continue;
        }
        if (raw.back() == '.' || raw.back() == '!' || raw.back() == '?') hasSentenceEndPunct = true;

        int letters = 0, digits = 0;
        for (size_t pos = 0; pos < raw.size(); ) {
            uint32_t cp = decodeUtf8Codepoint(raw, pos);
            if (cp < 0x80 && isAsciiDigit(static_cast<char>(cp))) ++digits;
            else if (isUnicodeLetterCp(cp) && !isUnicodeCombiningMarkCp(cp)) {
                letters += (isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp) || isUnspacedBrahmicCp(cp)) ? 2 : 1;
            }
        }
        if (digits > 0 && letters <= 1) ++numericOrSingleSym;
        else if (letters >= 2) ++multiLetterWords;
        else ++numericOrSingleSym;
    }

    if (multiLetterWords == 0 && numericOrSingleSym >= 2) return true;
    if (!hasSentenceEndPunct && hasAtToken && (hasMidDotOrPipe || lb.words.size() <= 2)) return true;
    return false;
}

bool lineStartsWithListBullet(const OcrLineBox& lb) {
    if (lb.words.empty()) return false;
    const std::string& w0 = lb.words.front().text;
    if (w0.empty()) return false;
    if (w0 == "-" || w0 == "*" || w0 == "\xE2\x80\xA2" || w0 == "\xE2\x96\xAA" ||
        w0 == "\xE2\x96\xB8" || w0 == "\xE2\x97\xA6" || w0 == "\xE2\x97\x8F" ||
        w0 == "\xE2\x80\xA3" || w0 == "\xE2\x81\x83" || w0 == "\xE2\x80\x93" || w0 == "\xE2\x80\x94") {
        return lb.words.size() >= 2;
    }
    uint32_t fcp = firstCodepoint(w0);
    if (fcp == 0x2022 || fcp == 0x25AA || fcp == 0x25B8 || fcp == 0x25E6 ||
        fcp == 0x25CF || fcp == 0x2023 || fcp == 0x2043) {
        return true;
    }
    if (lb.words.size() >= 2 && w0.size() >= 2 && w0.size() <= 4) {
        if (w0.front() == '(' && w0.back() == ')' && w0.size() >= 3) {
            bool allDig = true;
            for (size_t i = 1; i + 1 < w0.size(); ++i) if (!isAsciiDigit(w0[i])) allDig = false;
            if (allDig) return true;
        }
        if ((w0.back() == '.' || w0.back() == ')') && isAsciiDigit(w0.front())) {
            bool allDig = true;
            for (size_t i = 0; i + 1 < w0.size(); ++i) if (!isAsciiDigit(w0[i])) allDig = false;
            const bool startsZeroDot = (w0.back() == '.' && w0.front() == '0');
            const bool nextStartsDigit = (!lb.words[1].text.empty() && isAsciiDigit(lb.words[1].text.front()));
            if (allDig && w0.size() <= 3 && !startsZeroDot && !(w0.back() == '.' && nextStartsDigit)) return true;
        }
    }
    return false;
}

int lowerTertileInt(std::vector<int> v) {
    if (v.empty()) return -1;
    std::sort(v.begin(), v.end());
    return v[(v.size() - 1) / 3];
}

// Position-invariant paragraph clustering: partitions lines into symmetric mutual-column chains
// and links adjacent lines by symmetric height, pitch, and vertical-gap invariants so hovering
// ANY line or character inside a paragraph produces the exact same line cluster.
std::vector<int> buildPositionInvariantParagraphCluster(const std::vector<OcrLineBox>& lines, int bestLine) {
    const std::vector<int> fullOrder = sortOcrLineIndicesByReadingOrder(lines);
    std::vector<int> order;
    order.reserve(fullOrder.size());
    int bestOrdIdx = -1;
    for (int li : fullOrder) {
        if (li != bestLine) {
            if (lines[li].words.empty() || isGarbledOcrLine(lines[li]) || isFuriganaAnnotationLine(lines, li)) {
                continue;
            }
        } else if (isGarbledOcrLine(lines[li])) {
            return { bestLine };
        }
        if (li == bestLine) bestOrdIdx = static_cast<int>(order.size());
        order.push_back(li);
    }
    if (bestOrdIdx < 0) return { bestLine };

    const int m = static_cast<int>(order.size());
    std::vector<int> nextInCol(static_cast<size_t>(m), -1);
    std::vector<int> prevInCol(static_cast<size_t>(m), -1);

    for (int pi = 0; pi < m; ++pi) {
        const RectI& ru = lines[order[static_cast<size_t>(pi)]].screenRect;
        const int hu = std::max(10, ru.height());
        for (int pj = pi + 1; pj < m; ++pj) {
            const RectI& rv = lines[order[static_cast<size_t>(pj)]].screenRect;
            const int refH = std::max(hu, std::max(10, rv.height()));
            const int vgap = rv.top - ru.bottom;
            if (vgap > refH * 3) break;
            if (!linesHorizontallyCompatible(ru, rv, refH)) continue;
            if (vgap < -static_cast<int>(refH * 0.30)) continue;
            nextInCol[static_cast<size_t>(pi)] = pj;
            break;
        }
    }
    for (int pj = m - 1; pj >= 0; --pj) {
        const RectI& rv = lines[order[static_cast<size_t>(pj)]].screenRect;
        const int hv = std::max(10, rv.height());
        for (int pi = pj - 1; pi >= 0; --pi) {
            const RectI& ru = lines[order[static_cast<size_t>(pi)]].screenRect;
            const int refH = std::max(hv, std::max(10, ru.height()));
            const int vgap = rv.top - ru.bottom;
            if (vgap > refH * 3) break;
            if (!linesHorizontallyCompatible(ru, rv, refH)) continue;
            if (vgap < -static_cast<int>(refH * 0.30)) continue;
            prevInCol[static_cast<size_t>(pj)] = pi;
            break;
        }
    }

    // Extract the maximal mutual column chain `{chain[0], ..., chain[k-1]}` containing `bestOrdIdx`
    std::vector<int> chain{ bestOrdIdx };
    for (int cur = bestOrdIdx; ;) {
        const int prv = prevInCol[static_cast<size_t>(cur)];
        if (prv < 0 || nextInCol[static_cast<size_t>(prv)] != cur) break;
        chain.insert(chain.begin(), prv);
        cur = prv;
    }
    for (int cur = bestOrdIdx; ;) {
        const int nxt = nextInCol[static_cast<size_t>(cur)];
        if (nxt < 0 || prevInCol[static_cast<size_t>(nxt)] != cur) break;
        chain.push_back(nxt);
        cur = nxt;
    }

    int bestChainPos = 0;
    for (int ci = 0; ci < static_cast<int>(chain.size()); ++ci) {
        if (chain[static_cast<size_t>(ci)] == bestOrdIdx) { bestChainPos = ci; break; }
    }

    auto pairHeightCompatible = [&](int u, int v, bool& outFlex) -> bool {
        const int hu = std::max(8, lines[u].screenRect.height());
        const int hv = std::max(8, lines[v].screenRect.height());
        const int minH = std::min(hu, hv);
        const int maxH = std::max(hu, hv);
        outFlex = lineHasMathOrEastAsianGlyphs(lines[u]) || lineHasMathOrEastAsianGlyphs(lines[v]) ||
                  lineIsCompactXHeightOnly(lines[u]) || lineIsCompactXHeightOnly(lines[v]);
        return maxH <= static_cast<int>(std::lround(minH * (outFlex ? 2.35 : 1.62)));
    };

    std::vector<int> vgaps, pitches;
    bool allShortMenu = true;
    int nonCounterCount = 0;
    for (size_t ci = 0; ci < chain.size(); ++ci) {
        const int li = order[static_cast<size_t>(chain[ci])];
        if (!lineIsStructuralCounterOrTagBar(lines[li])) {
            ++nonCounterCount;
            if (!lineLooksLikeShortUiMenuItem(lines[li])) allShortMenu = false;
        }
        if (ci + 1 < chain.size()) {
            const int u = order[static_cast<size_t>(chain[ci])];
            const int v = order[static_cast<size_t>(chain[ci + 1])];
            if (lineIsStructuralCounterOrTagBar(lines[u]) || lineIsStructuralCounterOrTagBar(lines[v])) continue;
            bool dummyFlex = false;
            if (!pairHeightCompatible(u, v, dummyFlex)) continue;
            const RectI& ru = lines[u].screenRect;
            const RectI& rv = lines[v].screenRect;
            const int refH = std::max({ 10, ru.height(), rv.height() });
            const int vg = rv.top - ru.bottom;
            if (vg >= 0 && vg <= static_cast<int>(std::lround(refH * 1.75))) {
                vgaps.push_back(vg);
                pitches.push_back(((rv.top + rv.bottom) - (ru.top + ru.bottom)) / 2);
            }
        }
    }
    if (allShortMenu && nonCounterCount >= 2) {
        return { bestLine };
    }

    const int baseVgap = lowerTertileInt(vgaps);
    const int basePitch = lowerTertileInt(pitches);

    auto canLink = [&](int u, int v) -> bool {
        if (lineIsStructuralCounterOrTagBar(lines[u]) || lineIsStructuralCounterOrTagBar(lines[v])) return false;
        if (lineStartsWithListBullet(lines[v])) return false;

        bool flex = false;
        if (!pairHeightCompatible(u, v, flex)) return false;

        const RectI& ru = lines[u].screenRect;
        const RectI& rv = lines[v].screenRect;
        const int hu = std::max(8, ru.height());
        const int hv = std::max(8, rv.height());
        const int refH = std::max(10, std::max(hu, hv));
        const int vgap = rv.top - ru.bottom;
        if (vgap > static_cast<int>(std::lround(refH * 1.75))) return false;
        if (baseVgap >= 0) {
            const bool vgapOk = vgap <= std::max(static_cast<int>(std::lround(refH * 0.52)),
                                                 static_cast<int>(std::lround(baseVgap * 1.85)) + 4);
            // Center-to-center pitch rescues mixed Kanji/Hiragana or CJK/x-height lines whose tight ink boxes
            // vary in height (`hu != hv` or `flex` unspaced scripts) while sharing a uniform baseline pitch.
            const int pitch = ((rv.top + rv.bottom) - (ru.top + ru.bottom)) / 2;
            const bool hasInkHeightJitter = flex && (std::abs(hu - hv) >= 3 || isUnspacedDominantUtf8(joinLineWords(lines[u])));
            const bool pitchOk = hasInkHeightJitter && (basePitch > 0) &&
                                 (pitch <= static_cast<int>(std::lround(basePitch * 1.28)) + 3);
            if (!vgapOk && !pitchOk) return false;
        }
        return true;
    };

    int cL = bestChainPos;
    while (cL > 0 && (bestChainPos - cL) < 12) {
        const int u = order[static_cast<size_t>(chain[static_cast<size_t>(cL - 1)])];
        const int v = order[static_cast<size_t>(chain[static_cast<size_t>(cL)])];
        if (!canLink(u, v)) break;
        --cL;
    }
    int cR = bestChainPos;
    while (cR + 1 < static_cast<int>(chain.size()) && (cR - bestChainPos) < 12) {
        const int u = order[static_cast<size_t>(chain[static_cast<size_t>(cR)])];
        const int v = order[static_cast<size_t>(chain[static_cast<size_t>(cR + 1)])];
        if (!canLink(u, v)) break;
        ++cR;
    }

    std::vector<int> cluster;
    cluster.reserve(static_cast<size_t>(cR - cL + 1));
    for (int ci = cL; ci <= cR; ++ci) {
        cluster.push_back(order[static_cast<size_t>(chain[static_cast<size_t>(ci)])]);
    }
    return cluster;
}

} // namespace

namespace ocr_detail {

void extractParagraphAndSentence(const std::vector<OcrLineBox>& lines,
                                 int bestLine, int bestWord, int cjkSpanStart, int cjkSpanEnd,
                                 bool groupedCjk, size_t targetByteHintInStartBox,
                                 int cursorX, int cursorY,
                                 const WordExistsFn& isKnownWord, OcrHit& hit,
                                 const RectI& ocrBounds) {
    const std::vector<int> cluster = buildPositionInvariantParagraphCluster(lines, bestLine);
    const int baseH = std::max(10, lines[bestLine].screenRect.height());
    const int edgeTol = std::max(6, static_cast<int>(std::lround(baseH * 0.45)));

    RectI paraBounds = lines[bestLine].screenRect;
    for (int idx : cluster) {
        const RectI& r = lines[idx].screenRect;
        if (r.empty()) continue;
        paraBounds.left = std::min(paraBounds.left, r.left);
        paraBounds.top = std::min(paraBounds.top, r.top);
        paraBounds.right = std::max(paraBounds.right, r.right);
        paraBounds.bottom = std::max(paraBounds.bottom, r.bottom);
    }
    hit.paragraphRect = paraBounds;

    // Retain immediate boundary words on the lines above & below `bestLine` so downstream
    // LLM cross-line corrections can locate both halves cleanly.
    hit.prevLineWords.clear();
    hit.nextLineWords.clear();
    for (size_t ci = 0; ci < cluster.size(); ++ci) {
        if (cluster[ci] != bestLine) continue;
        if (ci > 0) {
            const auto& pw = lines[cluster[ci - 1]].words;
            const size_t from = (pw.size() > 3) ? (pw.size() - 3) : 0;
            hit.prevLineWords.assign(pw.begin() + static_cast<std::ptrdiff_t>(from), pw.end());
        }
        if (ci + 1 < cluster.size()) {
            const auto& nw = lines[cluster[ci + 1]].words;
            const size_t cnt = std::min<size_t>(3, nw.size());
            hit.nextLineWords.assign(nw.begin(), nw.begin() + static_cast<std::ptrdiff_t>(cnt));
        }
        break;
    }

    struct LineJoin {
        bool active = false, keepHyphen = false, isMultiPartCompound = false;
        int prevWordIdx = -1, standaloneHyphenIdx = -1;
        std::string prevStem;
    };
    std::vector<LineJoin> joins(cluster.size());
    for (size_t ci = 1; ci < cluster.size(); ++ci) {
        const auto& prevLine = lines[cluster[ci - 1]];
        const auto& curLine = lines[cluster[ci]];
        if (prevLine.words.empty() || curLine.words.empty()) continue;
        if (!ocrBounds.empty() &&
            (curLine.words.front().screenRect.left <= ocrBounds.left + edgeTol ||
             prevLine.words.back().screenRect.right >= ocrBounds.right - edgeTol)) {
            // Never dehyphenate across a horizontally clipped OCR crop boundary (e.g. `branch-` + clipped `urons`).
            continue;
        }
        const std::string& nextFirst = curLine.words.front().text;
        if (nextFirst.empty() || !isLatinLetterCp(firstCodepoint(nextFirst))) continue;

        LineJoin j;
        const int lastIdx = static_cast<int>(prevLine.words.size()) - 1;
        std::string stem;
        if (stripTrailingLineBreakHyphen(prevLine.words[lastIdx].text, stem)) {
            j.prevWordIdx = lastIdx;
            j.prevStem = std::move(stem);
        } else if (lastIdx >= 1 && isStandaloneHyphenToken(prevLine.words[lastIdx].text)) {
            const auto& pw = prevLine.words[lastIdx - 1];
            const auto& hw = prevLine.words[lastIdx];
            if (!pw.text.empty() && isLatinLetterCp(lastCodepoint(pw.text)) &&
                (hw.screenRect.left - pw.screenRect.right) <= baseH) {
                j.prevWordIdx = lastIdx - 1;
                j.standaloneHyphenIdx = lastIdx;
                j.prevStem = pw.text;
            }
        }
        if (j.prevWordIdx < 0) continue;

        std::string leftClean = cleanLookupToken(j.prevStem), rightClean = cleanLookupToken(nextFirst);
        if (leftClean.empty() || rightClean.empty()) continue;

        const char lastStemCh = j.prevStem.empty() ? '\0' : j.prevStem.back();
        const bool isMultiPart = (j.prevStem.find('-') != std::string::npos) ||
                                 (nextFirst.find('-') != std::string::npos) ||
                                 isAsciiUpper(lastStemCh) || isAsciiDigit(lastStemCh);
        bool keepHyphen = isMultiPart;
        if (!keepHyphen && isKnownWord) {
            if (isKnownWord(leftClean + rightClean)) keepHyphen = false;
            else if (isKnownWord(leftClean + "-" + rightClean) ||
                     (leftClean.size() >= 2 && rightClean.size() >= 2 && isKnownWord(leftClean) && isKnownWord(rightClean))) {
                keepHyphen = true;
            }
        }
        j.active = true; j.keepHyphen = keepHyphen; j.isMultiPartCompound = isMultiPart;
        joins[ci] = std::move(j);
    }

    std::string paragraph, lastEmittedText;
    size_t targetStart = std::string::npos, targetLen = 0, joinedTokStart = std::string::npos;
    bool joinedContainsTarget = false, lastWasDecimalDot = false;
    RectI lastEmittedRect{};
    int lastEmittedLine = -1;
    struct LineBreakMark { size_t pos; bool replacesSpace; };
    std::vector<LineBreakMark> lineBreakMarks;
    std::vector<std::pair<size_t, size_t>> clusterParaSpans(cluster.size(), { std::string::npos, 0 });

    auto setTargetSpanNearHint = [&](size_t baseOff, const std::string& container, size_t hintInContainer) {
        if (!hit.word.empty()) {
            size_t bestSub = std::string::npos;
            size_t bestDist = std::numeric_limits<size_t>::max();
            size_t pos = 0;
            while ((pos = container.find(hit.word, pos)) != std::string::npos) {
                const size_t d = (pos >= hintInContainer) ? (pos - hintInContainer) : (hintInContainer - pos);
                if (d < bestDist) {
                    bestDist = d;
                    bestSub = pos;
                }
                pos += 1;
            }
            if (bestSub != std::string::npos) {
                targetStart = baseOff + bestSub;
                targetLen = hit.word.size();
                return;
            }
        }
        targetStart = baseOff;
        targetLen = container.size();
    };

    for (size_t ci = 0; ci < cluster.size(); ++ci) {
        int li = cluster[ci];
        const auto& line = lines[li];
        if (line.words.empty()) continue;
        const size_t lineParaStart = paragraph.size();
        const int lineH = std::max(8, line.screenRect.height());
        const bool curJoinsFromPrev = joins[ci].active;
        const bool nextJoins = (ci + 1 < cluster.size() && joins[ci + 1].active);

        for (int wi = 0; wi < static_cast<int>(line.words.size()); ++wi) {
            if (nextJoins && wi == joins[ci + 1].standaloneHyphenIdx) continue;
            if (curJoinsFromPrev && wi == 0) {
                const size_t rightPartOffset = paragraph.size() -
                    (joinedTokStart != std::string::npos ? joinedTokStart : paragraph.size());
                if (joins[ci].keepHyphen) paragraph.push_back('-');
                paragraph += line.words[0].text;
                lastEmittedText = line.words[0].text; lastEmittedRect = line.words[0].screenRect;
                lastEmittedLine = li; lastWasDecimalDot = false;
                const bool targetWasOnRight = (li == bestLine && wi == bestWord);
                if (targetWasOnRight) joinedContainsTarget = true;
                if (joinedContainsTarget && joinedTokStart != std::string::npos) {
                    std::string combinedRaw = paragraph.substr(joinedTokStart);
                    const size_t hint = targetWasOnRight
                        ? (rightPartOffset + (joins[ci].keepHyphen ? 1 : 0) + targetByteHintInStartBox)
                        : targetByteHintInStartBox;
                    if (joins[ci].isMultiPartCompound && !hit.word.empty()) {
                        setTargetSpanNearHint(joinedTokStart, combinedRaw, hint);
                    } else {
                        std::string combinedClean = cleanLookupToken(combinedRaw);
                        if (!combinedClean.empty()) {
                            const auto& prevLine = lines[cluster[ci - 1]];
                            RectI leftRect = prevLine.words[joins[ci].prevWordIdx].screenRect;
                            if (joins[ci].standaloneHyphenIdx >= 0) {
                                const RectI& hr = prevLine.words[joins[ci].standaloneHyphenIdx].screenRect;
                                if (!hr.empty()) {
                                    leftRect.left = std::min(leftRect.left, hr.left);
                                    leftRect.top = std::min(leftRect.top, hr.top);
                                    leftRect.right = std::max(leftRect.right, hr.right);
                                    leftRect.bottom = std::max(leftRect.bottom, hr.bottom);
                                }
                            }
                            RectI rightRect = line.words[0].screenRect;
                            auto rightSubs = splitBoxSubTokens(line.words[0].text, rightRect, isKnownWord);
                            if (!rightSubs.empty() && !rightSubs.front().estRect.empty()) {
                                rightRect = rightSubs.front().estRect;
                            }
                            hit.rawToken = combinedRaw;
                            hit.word = combinedClean;
                            if (targetWasOnRight) {
                                hit.hoveredWordPart = !rightSubs.empty() ? rightSubs.front().text : cleanLookupToken(line.words[0].text);
                                hit.wordRect = rightRect;
                                if (!leftRect.empty()) hit.extraWordRects = { leftRect };
                            } else {
                                hit.hoveredWordPart = prevLine.words[joins[ci].prevWordIdx].text;
                                hit.wordRect = leftRect;
                                if (!rightRect.empty()) hit.extraWordRects = { rightRect };
                            }
                            setTargetSpanNearHint(joinedTokStart, combinedRaw, 0);
                        }
                    }
                    joinedContainsTarget = false;
                }
                joinedTokStart = std::string::npos;
                continue;
            }

            const std::string* nextPtr = (wi + 1 < static_cast<int>(line.words.size())) ? &line.words[wi + 1].text : nullptr;
            const bool isJoinStem = (nextJoins && wi == joins[ci + 1].prevWordIdx);
            std::string emitTok = isJoinStem ? joins[ci + 1].prevStem : line.words[wi].text;
            const bool isDecimalDot = (emitTok == "\xEF\xBC\x8E" && !lastEmittedText.empty() && nextPtr && !nextPtr->empty() &&
                                       isAsciiDigit(lastEmittedText.back()) && isAsciiDigit(nextPtr->front()));
            if (isDecimalDot) emitTok = ".";

            const bool crossedLine = (lastEmittedLine != -1 && lastEmittedLine != li);
            bool insertedSpace = false;
            size_t spacePos = std::string::npos;
            if (!paragraph.empty() && !isDecimalDot && !lastWasDecimalDot &&
                shouldInsertSpaceBetween(lastEmittedText, emitTok, lastEmittedLine == li,
                                         &lastEmittedRect, &line.words[wi].screenRect, lineH)) {
                spacePos = paragraph.size();
                paragraph.push_back(' ');
                insertedSpace = true;
            }
            const size_t tokStart = paragraph.size();
            if (crossedLine && !paragraph.empty()) {
                lineBreakMarks.push_back({ insertedSpace ? spacePos : tokStart, insertedSpace });
            }
            paragraph += emitTok;
            lastEmittedText = emitTok; lastEmittedRect = line.words[wi].screenRect;
            lastEmittedLine = li; lastWasDecimalDot = isDecimalDot;

            if (isJoinStem) {
                joinedTokStart = tokStart;
                joinedContainsTarget = (li == bestLine &&
                                        (wi == bestWord || bestWord == joins[ci + 1].standaloneHyphenIdx));
                continue;
            }
            if (li == bestLine) {
                if (groupedCjk) {
                    if (wi == cjkSpanStart) targetStart = tokStart;
                    if (wi == cjkSpanEnd && targetStart != std::string::npos) {
                        setTargetSpanNearHint(targetStart, paragraph.substr(targetStart), targetByteHintInStartBox);
                    }
                } else if (wi == bestWord) {
                    setTargetSpanNearHint(tokStart, emitTok, targetByteHintInStartBox);
                }
            }
        }
        clusterParaSpans[ci] = { lineParaStart, paragraph.size() };
    }

    if (paragraph.empty() || targetStart == std::string::npos) {
        hit.sentence = hit.rawToken; hit.wordOffsetInSentence = 0; hit.wordLenInSentence = hit.word.size();
        return;
    }

    size_t sentStart = 0, sentEnd = paragraph.size();
    findSentenceSpanAroundTarget(paragraph, targetStart, targetLen, sentStart, sentEnd);

    // Strip a leading standalone list-bullet prefix (e.g. "• ", "- ", "* ") before `targetStart`
    if (sentStart < targetStart) {
        size_t b = sentStart;
        uint32_t firstCp = decodeUtf8Codepoint(paragraph, b);
        const bool isBulletCp = (firstCp == '-' || firstCp == '*' || firstCp == 0x2022 || firstCp == 0x25AA ||
                                 firstCp == 0x25B8 || firstCp == 0x25E6 || firstCp == 0x25CF ||
                                 firstCp == 0x2023 || firstCp == 0x2043);
        if (isBulletCp && b < targetStart && paragraph[b] == ' ') {
            while (b < targetStart && paragraph[b] == ' ') ++b;
            if (b <= targetStart) sentStart = b;
        }
    }

    auto sliceWithLineBreaks = [&](size_t rStart, size_t rEnd, bool& outHadBreak, size_t* outTargetOff = nullptr) -> std::string {
        outHadBreak = false;
        if (outTargetOff) {
            *outTargetOff = (targetStart >= rStart && targetStart < rEnd) ? (targetStart - rStart) : std::string::npos;
        }
        if (rEnd <= rStart) return {};
        if (lineBreakMarks.empty()) return paragraph.substr(rStart, rEnd - rStart);
        std::string withLines;
        withLines.reserve((rEnd - rStart) + lineBreakMarks.size());
        size_t cursor = rStart;
        size_t extraBytesBeforeTarget = 0;
        for (const auto& m : lineBreakMarks) {
            if (m.pos <= rStart || m.pos >= rEnd) continue;
            if (m.replacesSpace && m.pos + 1 >= rEnd) continue;
            if (m.pos < cursor) continue;
            withLines.append(paragraph, cursor, m.pos - cursor);
            withLines.push_back('\n');
            if (!m.replacesSpace && m.pos <= targetStart) ++extraBytesBeforeTarget;
            cursor = m.replacesSpace ? (m.pos + 1) : m.pos;
            outHadBreak = true;
        }
        if (!outHadBreak) return paragraph.substr(rStart, rEnd - rStart);
        if (cursor < rEnd) withLines.append(paragraph, cursor, rEnd - cursor);
        if (outTargetOff && *outTargetOff != std::string::npos) {
            *outTargetOff += extraBytesBeforeTarget;
        }
        return withLines;
    };

    hit.sentenceTruncated = clampParagraphSpanByVisualUnits(paragraph, targetStart, targetLen, sentStart, sentEnd, 280, 115);
    if (!ocrBounds.empty() && !hit.sentenceTruncated) {
        for (size_t ci = 0; ci < cluster.size(); ++ci) {
            const auto [lS, lE] = clusterParaSpans[ci];
            if (lS == std::string::npos || lE <= sentStart || lS >= sentEnd) continue;
            const RectI& lr = lines[cluster[ci]].screenRect;
            if (lr.empty()) continue;
            if ((lr.left <= ocrBounds.left + edgeTol && lS > sentStart) ||
                (lr.right >= ocrBounds.right - edgeTol && lE < sentEnd)) {
                hit.sentenceTruncated = true;
                break;
            }
        }
    }
    hit.sentence = paragraph.substr(sentStart, sentEnd - sentStart);
    hit.paragraphContext.clear();
    hit.wordOffsetInParagraph = std::string::npos;
    hit.wordLenInParagraph = 0;
    if (paragraph.size() > hit.sentence.size() || !lineBreakMarks.empty()) {
        size_t pStart = 0, pEnd = paragraph.size();
        clampParagraphSpanByVisualUnits(paragraph, targetStart, targetLen, pStart, pEnd, 720, 300);
        bool dummyBrk = false;
        size_t paraOff = std::string::npos;
        hit.paragraphContext = sliceWithLineBreaks(pStart, pEnd, dummyBrk, &paraOff);
        if (paraOff != std::string::npos && paraOff + targetLen <= hit.paragraphContext.size()) {
            hit.wordOffsetInParagraph = paraOff;
            hit.wordLenInParagraph = targetLen;
        }
    }
    hit.sentenceLines.clear();
    if (!lineBreakMarks.empty() && sentEnd > sentStart) {
        bool hadBreak = false;
        std::string withLines = sliceWithLineBreaks(sentStart, sentEnd, hadBreak);
        if (hadBreak) hit.sentenceLines = std::move(withLines);
    }
    hit.wordOffsetInSentence = targetStart - sentStart;
    hit.wordLenInSentence = targetLen;
    hit.hasSentenceContext = textLooksLikeSentenceContext(
        !hit.paragraphContext.empty() ? hit.paragraphContext : hit.sentence, hit.word);

    auto buildCleanLineAndSpan = [&](int li, size_t* outWordOff, size_t* outWordLen) -> std::string {
        if (outWordOff) *outWordOff = std::string::npos;
        if (outWordLen) *outWordLen = 0;
        const auto& lb = lines[li];
        const int lh = std::max(8, lb.screenRect.height());
        std::string s;
        size_t anchorByte = 0;
        bool haveAnchor = false;
        for (int wi = 0; wi < static_cast<int>(lb.words.size()); ++wi) {
            if (wi > 0 && shouldInsertSpaceBetween(lb.words[wi - 1].text, lb.words[wi].text, true,
                                                   &lb.words[wi - 1].screenRect, &lb.words[wi].screenRect, lh)) {
                s.push_back(' ');
            }
            if (outWordOff && !haveAnchor && wi == (groupedCjk ? cjkSpanStart : bestWord)) {
                anchorByte = s.size() + std::min(targetByteHintInStartBox, lb.words[wi].text.size());
                haveAnchor = true;
            }
            s += lb.words[wi].text;
        }
        size_t lTrim = 0;
        while (lTrim < s.size() && (s[lTrim] == ' ' || s[lTrim] == '\t' || s[lTrim] == '\r' || s[lTrim] == '\n')) ++lTrim;
        size_t rTrim = s.size();
        while (rTrim > lTrim && (s[rTrim - 1] == ' ' || s[rTrim - 1] == '\t' || s[rTrim - 1] == '\r' || s[rTrim - 1] == '\n')) --rTrim;
        s = s.substr(lTrim, rTrim - lTrim);
        anchorByte = (anchorByte > lTrim) ? (anchorByte - lTrim) : 0;
        if (outWordOff && !hit.word.empty()) {
            size_t bestPos = std::string::npos;
            size_t bestDist = std::numeric_limits<size_t>::max();
            size_t p = 0;
            while ((p = s.find(hit.word, p)) != std::string::npos) {
                const size_t d = (p >= anchorByte) ? (p - anchorByte) : (anchorByte - p);
                if (d < bestDist) { bestDist = d; bestPos = p; }
                ++p;
            }
            if (bestPos != std::string::npos) {
                *outWordOff = bestPos;
                if (outWordLen) *outWordLen = hit.word.size();
            }
        }
        return s;
    };
    hit.hoveredLine = buildCleanLineAndSpan(bestLine, &hit.wordOffsetInLine, &hit.wordLenInLine);

    // Build uncensored spatial OCR evidence window around `bestLine` (independent of `cluster` thresholds)
    // so the LLM sees wrapped lines across unusual gaps/indents/heights, speaker headers, and UI neighbors,
    // and can authoritatively decide word boundaries, `in_sentence`, and complete sentence extraction.
    hit.spatialLinesContext.clear();
    {
        const RectI& curR = lines[bestLine].screenRect;
        const std::vector<int> fullOrder = sortOcrLineIndicesByReadingOrder(lines);
        std::vector<int> candIndices;
        candIndices.reserve(fullOrder.size());
        int curPosInCand = -1;
        for (int li : fullOrder) {
            if (li != bestLine) {
                if (lines[li].words.empty() || isGarbledOcrLine(lines[li]) ||
                    isFuriganaAnnotationLine(lines, li)) {
                    continue;
                }
                if (!curR.empty() && !lines[li].screenRect.empty()) {
                    const RectI& r = lines[li].screenRect;
                    if (r.bottom < curR.top - baseH * 5 || r.top > curR.bottom + baseH * 5) continue;
                    const bool sameRow = (std::min(r.bottom, curR.bottom) > std::max(r.top, curR.top));
                    const int maxHorizPad = sameRow ? (baseH * 7) : (baseH * 4);
                    if (r.right < curR.left - maxHorizPad || r.left > curR.right + maxHorizPad) continue;
                }
            }
            if (li == bestLine) curPosInCand = static_cast<int>(candIndices.size());
            candIndices.push_back(li);
        }

        if (curPosInCand >= 0) {
            auto crossesVisualBlockBreak = [&](int nearIdx, int farIdx, bool walkingUp) -> bool {
                const RectI& rNear = lines[candIndices[static_cast<size_t>(nearIdx)]].screenRect;
                const RectI& rFar = lines[candIndices[static_cast<size_t>(farIdx)]].screenRect;
                if (rNear.empty() || rFar.empty()) return false;
                const bool sameRow = (std::min(rNear.bottom, rFar.bottom) > std::max(rNear.top, rFar.top));
                if (sameRow) return false;
                const int vgap = walkingUp ? (rNear.top - rFar.bottom) : (rFar.top - rNear.bottom);
                if (vgap <= 0) return false;
                const int hNear = std::max(8, rNear.height());
                const int hFar = std::max(8, rFar.height());
                const int minH = std::min(hNear, hFar);
                const int maxH = std::max(hNear, hFar);
                // Stop across large blank/container gaps or sharp font-size jumps (> 2.5x with a real gap)
                // so a display graphic/banner/heading never drags distant body paragraphs into `[CUR]`.
                if (vgap > std::max(minH * 4, maxH * 2)) return true;
                if (maxH * 2 > minH * 5 && vgap > (minH * 3) / 2) return true;
                return false;
            };
            int winStart = curPosInCand;
            while (winStart > 0 && (curPosInCand - winStart) < 4) {
                if (crossesVisualBlockBreak(winStart, winStart - 1, /*walkingUp=*/true)) break;
                --winStart;
            }
            int winEnd = curPosInCand;
            while (winEnd + 1 < static_cast<int>(candIndices.size()) && (winEnd - curPosInCand) < 4) {
                if (crossesVisualBlockBreak(winEnd, winEnd + 1, /*walkingUp=*/false)) break;
                ++winEnd;
            }
            // Emit multi-line spatial layout tags when >= 2 lines exist in the neighborhood OR when
            // local heuristics marked the single line as non-sentence (so the LLM still sees `[CUR]` to judge).
            if (winEnd > winStart || !hit.hasSentenceContext) {
            auto buildLineText = [&](int li, bool markTarget) -> std::string {
                if (markTarget) {
                    std::string s = hit.hoveredLine;
                    if (hit.wordOffsetInLine != std::string::npos &&
                        hit.wordOffsetInLine + hit.wordLenInLine <= s.size()) {
                        s.insert(hit.wordOffsetInLine + hit.wordLenInLine, "]]");
                        s.insert(hit.wordOffsetInLine, "[[");
                    }
                    return s;
                }
                return buildCleanLineAndSpan(li, nullptr, nullptr);
            };

            std::string spatial;
            for (int idx = winStart; idx <= winEnd; ++idx) {
                const int li = candIndices[static_cast<size_t>(idx)];
                const std::string lineTxt = buildLineText(li, li == bestLine);
                if (lineTxt.empty()) continue;
                std::string tag;
                if (li == bestLine) {
                    tag = "[CUR] ";
                } else if (!curR.empty() && !lines[li].screenRect.empty()) {
                    const RectI& r = lines[li].screenRect;
                    const bool isAbove = (idx < curPosInCand) && (r.bottom <= curR.bottom - baseH / 3);
                    const bool isBelow = (idx > curPosInCand) && (r.top >= curR.top + baseH / 3);
                    const int neighborLi = (idx < curPosInCand)
                        ? candIndices[static_cast<size_t>(idx + 1)]
                        : candIndices[static_cast<size_t>(idx - 1)];
                    const RectI& nR = lines[neighborLi].screenRect;
                    int rawGap = 0;
                    if (isAbove) rawGap = std::max(0, nR.top - r.bottom);
                    else if (isBelow) rawGap = std::max(0, r.top - nR.bottom);
                    else rawGap = std::max(0, (r.left >= curR.right) ? (r.left - curR.right) : (curR.left - r.right));
                    const int tenthsEm = std::clamp((rawGap * 10 + baseH / 2) / baseH, 0, 99);
                    tag = "[";
                    tag += isAbove ? "above" : (isBelow ? "below" : "same-row");
                    tag += " gap=" + std::to_string(tenthsEm / 10) + "." + std::to_string(tenthsEm % 10) + "em";
                    if (isAbove || isBelow) {
                        const int colTol = static_cast<int>(std::round(baseH * 1.15));
                        if (std::abs(r.left - curR.left) <= colTol) tag += ", same-col";
                        else if (r.left > curR.left + colTol) tag += ", indented";
                        else tag += ", outdented";
                    }
                    const double hRatio = static_cast<double>(std::max(1, r.height())) / static_cast<double>(baseH);
                    if (hRatio <= 0.78) tag += ", small";
                    else if (hRatio >= 1.25) tag += ", large";
                    tag += "] ";
                } else {
                    tag = (idx < curPosInCand) ? "[above] " : "[below] ";
                }
                if (spatial.size() + tag.size() + lineTxt.size() > 960 && li != bestLine) continue;
                if (!spatial.empty()) spatial.push_back('\n');
                spatial += tag;
                spatial += lineTxt;
            }
            hit.spatialLinesContext = std::move(spatial);
            }
        }
    }

    std::set<int> clusterSet(cluster.begin(), cluster.end());
    std::set<std::string> seenLow{ toLowerUtf8(trimAscii(hit.word)) };
    size_t totalBytes = 0;
    auto pushSnippet = [&](const std::string& raw) {
        if (hit.nearbyUiTexts.size() >= 10 || totalBytes >= 260) return;
        std::string s = trimAscii(raw);
        if (s.empty() || looksLikeGarbledOcrText(s)) return;
        if (!seenLow.insert(toLowerUtf8(s)).second) return;
        totalBytes += s.size();
        hit.nearbyUiTexts.push_back(std::move(s));
    };
    if (!hit.hasSentenceContext && !hit.sentence.empty()) pushSnippet(hit.sentence);

    std::vector<std::pair<double, int>> cands;
    for (int li = 0; li < static_cast<int>(lines.size()); ++li) {
        if (clusterSet.count(li) > 0 || lines[li].words.empty() ||
            isGarbledOcrLine(lines[li]) || isFuriganaAnnotationLine(lines, li)) {
            continue;
        }
        cands.push_back({ pointToRectDistSq(cursorX, cursorY, lines[li].screenRect), li });
    }
    std::sort(cands.begin(), cands.end());
    for (const auto& [_, li] : cands) {
        const auto& lb = lines[li];
        std::string s;
        const int lh = std::max(8, lb.screenRect.height());
        for (size_t wi = 0; wi < lb.words.size(); ++wi) {
            if (wi > 0 && shouldInsertSpaceBetween(lb.words[wi - 1].text, lb.words[wi].text, true,
                                                   &lb.words[wi - 1].screenRect, &lb.words[wi].screenRect, lh)) {
                s.push_back(' ');
            }
            s += lb.words[wi].text;
        }
        pushSnippet(trimAscii(truncateUtf8Bytes(trimAscii(s), 64)));
        if (hit.nearbyUiTexts.size() >= 10 || totalBytes >= 260) break;
    }
}

} // namespace ocr_detail

} // namespace hoverdict
