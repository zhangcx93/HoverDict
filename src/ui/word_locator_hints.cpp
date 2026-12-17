#include "ui/word_locator_internal.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace hoverdict {

namespace {

uint32_t foldLatinDiacriticLowerCp(uint32_t cp, bool turkishMode) {
    cp = toLowerCodepoint(cp, turkishMode);
    if (cp == 0x0131) return 'i'; // Turkish dotless ı -> i
    if (cp >= 0x00E0 && cp <= 0x00E5) return 'a';
    if (cp == 0x00E7) return 'c';
    if (cp >= 0x00E8 && cp <= 0x00EB) return 'e';
    if (cp >= 0x00EC && cp <= 0x00EF) return 'i';
    if (cp == 0x00F1) return 'n';
    if ((cp >= 0x00F2 && cp <= 0x00F6) || cp == 0x00F8) return 'o';
    if (cp >= 0x00F9 && cp <= 0x00FC) return 'u';
    if (cp == 0x00FD || cp == 0x00FF) return 'y';
    if (cp == 0x011F) return 'g';
    if (cp == 0x015F) return 's';
    return cp;
}

bool isWhitespaceCp(uint32_t cp) {
    return cp <= 0x20 || cp == 0x00A0 || cp == 0x3000;
}

bool isCjkWideCp(uint32_t cp) {
    return isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp) || (cp >= 0xFF01 && cp <= 0xFF60);
}

bool isMatchableWordCp(uint32_t cp) {
    return isUnicodeLetterCp(cp) || (cp >= '0' && cp <= '9');
}

float emWidthOfCodepoint(uint32_t cp) {
    if (isUnspacedBrahmicCombiningCp(cp) || (cp >= 0x0300 && cp <= 0x036F)) return 0.0f;
    if (isWhitespaceCp(cp)) return 0.38f;
    if (isCjkWideCp(cp) || (cp >= 0x3001 && cp <= 0x303F)) return 1.00f;
    if (cp == 'i' || cp == 'l' || cp == 'I' || cp == '1' || cp == 'j' || cp == 't' ||
        cp == 'f' || cp == 'r' || cp == '\'' || cp == '.' || cp == ',' || cp == ':' ||
        cp == ';' || cp == '!' || cp == '|') {
        return 0.34f;
    }
    if (cp == 'm' || cp == 'w' || cp == 'M' || cp == 'W' || cp == '@' || cp == '%') {
        return 0.82f;
    }
    if (isUnicodeUpperCp(cp)) return 0.66f;
    return 0.56f;
}

std::u32string foldCompactMatchKey(const std::string& s, bool turkishMode) {
    std::u32string out;
    out.reserve(s.size());
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (cp == 'I' && pos + 1 < s.size() &&
            static_cast<unsigned char>(s[pos]) == 0xCC &&
            static_cast<unsigned char>(s[pos + 1]) == 0x87) {
            pos += 2;
            out.push_back('i');
            continue;
        }
        if (cp == 0x00AD) continue;
        if (isMatchableWordCp(cp)) {
            out.push_back(static_cast<char32_t>(foldLatinDiacriticLowerCp(cp, turkishMode)));
        }
    }
    return out;
}

float glyphRangeEm(const std::vector<locator_detail::VisualGlyph>& g, size_t a, size_t b) {
    if (a >= b || a >= g.size()) return 0.0f;
    b = std::min(b, g.size());
    return std::max(0.0f, g[b - 1].emEnd - g[a].emStart);
}

struct TrimmedOcrBox {
    std::u32string key;
    RectI rect;
    bool trimmedLeft = false;
    bool trimmedRight = false;
};

TrimmedOcrBox makeTrimmedOcrBox(const OcrWordBox& wb, bool trMode) {
    TrimmedOcrBox out;
    out.rect = wb.screenRect;
    if (wb.text.empty() || wb.screenRect.empty()) return out;

    struct CpInfo { uint32_t cp; float em; bool matchable; };
    std::vector<CpInfo> cps;
    float totalEm = 0.0f;
    for (size_t pos = 0; pos < wb.text.size(); ) {
        uint32_t cp = decodeUtf8Codepoint(wb.text, pos);
        if (cp == 0x00AD) continue;
        const float e = emWidthOfCodepoint(cp);
        cps.push_back({ cp, e, isMatchableWordCp(cp) });
        totalEm += e;
    }
    if (cps.empty() || totalEm <= 0.0f) return out;

    size_t first = 0;
    while (first < cps.size() && !cps[first].matchable) ++first;
    if (first >= cps.size()) return out;
    size_t last = cps.size() - 1;
    while (last > first && !cps[last].matchable) --last;

    float leadEm = 0.0f, trailEm = 0.0f;
    for (size_t i = 0; i < first; ++i) leadEm += cps[i].em;
    for (size_t i = last + 1; i < cps.size(); ++i) trailEm += cps[i].em;

    const int bw = wb.screenRect.width();
    if (leadEm > 0.0f) {
        out.rect.left += static_cast<int>(std::floor((leadEm / totalEm) * bw));
        out.trimmedLeft = true;
    }
    if (trailEm > 0.0f) {
        out.rect.right -= static_cast<int>(std::floor((trailEm / totalEm) * bw));
        out.trimmedRight = true;
    }
    if (out.rect.right <= out.rect.left) {
        out.rect = wb.screenRect;
        out.trimmedLeft = false;
        out.trimmedRight = false;
    }

    out.key.reserve(last - first + 1);
    for (size_t i = first; i <= last; ++i) {
        if (cps[i].matchable) {
            out.key.push_back(static_cast<char32_t>(foldLatinDiacriticLowerCp(cps[i].cp, trMode)));
        }
    }
    return out;
}

} // namespace

namespace locator_detail {

WordVisualMetrics measureWordVisualMetrics(const std::string& word) {
    WordVisualMetrics m;
    const bool trMode = hasTurkishSpecificChars(word);
    bool prevWasSpace = true;
    size_t pos = 0;
    while (pos < word.size()) {
        uint32_t cp = decodeUtf8Codepoint(word, pos);
        if (cp == 'I' && pos + 1 < word.size() &&
            static_cast<unsigned char>(word[pos]) == 0xCC &&
            static_cast<unsigned char>(word[pos + 1]) == 0x87) {
            pos += 2;
            cp = 0x0130;
        }
        if (cp == 0x00AD) continue;
        if (isWhitespaceCp(cp)) {
            if (!prevWasSpace) {
                ++m.spaceCount;
                const float s0 = m.visualEmWidth;
                m.visualEmWidth += 0.38f;
                m.glyphs.push_back({ ' ', ' ', true, false, s0, m.visualEmWidth });
                prevWasSpace = true;
            }
            continue;
        }
        prevWasSpace = false;
        ++m.totalCps;
        const bool cjk = isCjkWideCp(cp);
        if (cjk) ++m.cjkCps;
        const float w = emWidthOfCodepoint(cp);
        const float s0 = m.visualEmWidth;
        m.visualEmWidth += w;
        m.glyphs.push_back({ cp, static_cast<char32_t>(foldLatinDiacriticLowerCp(cp, trMode)), false, cjk, s0, m.visualEmWidth });
    }
    if (prevWasSpace && m.spaceCount > 0 && !m.glyphs.empty() && m.glyphs.back().isSpace) {
        --m.spaceCount;
        m.glyphs.pop_back();
        m.visualEmWidth = m.glyphs.empty() ? 0.0f : m.glyphs.back().emEnd;
    }
    return m;
}

int computeMedianInt(std::vector<int>& v) {
    if (v.empty()) return 128;
    const size_t mid = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + static_cast<ptrdiff_t>(mid), v.end());
    return v[mid];
}

int snapToColValley(const std::vector<float>& colSum,
                    float colThresh,
                    int targetX,
                    int minX,
                    int maxX,
                    int searchRadius) {
    const int lo = std::max(minX, targetX - searchRadius);
    const int hi = std::min(maxX, targetX + searchRadius);
    if (lo > hi) return std::clamp(targetX, minX, maxX);

    const float valleyThresh = std::min(colThresh, 0.45f);
    int bestX = std::clamp(targetX, lo, hi);
    float bestScore = 1e18f;
    for (int x = lo; x <= hi; ++x) {
        const float v = colSum[static_cast<size_t>(x)];
        int valleyW = 0;
        if (v <= valleyThresh) {
            int vl = x, vr = x;
            while (vl > minX && colSum[static_cast<size_t>(vl - 1)] <= valleyThresh && (x - vl) < 4) --vl;
            while (vr < maxX && colSum[static_cast<size_t>(vr + 1)] <= valleyThresh && (vr - x) < 4) ++vr;
            valleyW = std::min(6, vr - vl + 1);
        }
        const float distPen = static_cast<float>(std::abs(x - targetX)) * 0.08f;
        const float gapBonus = (valleyW >= 2) ? (static_cast<float>(valleyW - 1) * 0.14f) : 0.0f;
        const float sc = v + distPen - gapBonus;
        if (sc < bestScore) {
            bestScore = sc;
            bestX = x;
        }
    }
    return bestX;
}

void trimEdgeInk(const std::vector<float>& colSum, float thr, int& bx0, int& bx1) {
    while (bx0 < bx1 && colSum[static_cast<size_t>(bx0)] <= thr) ++bx0;
    while (bx1 > bx0 && colSum[static_cast<size_t>(bx1)] <= thr) --bx1;
}

OcrLineGuidance analyzeOcrLineHints(const std::string& word,
                                    const WordLocateHint& hint,
                                    int cursorX,
                                    int cursorY,
                                    float estWordWScreen,
                                    int lineHScreen) {
    OcrLineGuidance g;
    if (hint.lineWords.empty()) return g;

    const bool trMode = hasTurkishSpecificChars(word) || hasTurkishSpecificChars(hint.knownText) ||
                        hasTurkishSpecificChars(hint.leftContext) || hasTurkishSpecificChars(hint.rightContext);
    const std::u32string targetKey = foldCompactMatchKey(word, trMode);
    if (targetKey.empty()) return g;

    std::vector<TrimmedOcrBox> boxes;
    boxes.reserve(hint.lineWords.size());
    for (const auto& wb : hint.lineWords) {
        if (wb.screenRect.empty() || wb.text.empty()) continue;
        boxes.push_back(makeTrimmedOcrBox(wb, trMode));
    }
    if (boxes.empty()) return g;
    std::sort(boxes.begin(), boxes.end(), [](const TrimmedOcrBox& a, const TrimmedOcrBox& b) {
        return a.rect.left < b.rect.left;
    });

    const int n = static_cast<int>(boxes.size());
    const int maxIntraLineGap = std::max(24, static_cast<int>(std::lround(lineHScreen * 1.8f)));
    const int proxTol = std::max(12, lineHScreen);
    const bool hasKnownRect = !hint.knownCharRect.empty();

    // 1) Exact contiguous OCR word-box match (e.g. CJK compound "神"+"经"+"网"+"络",
    //    split Latin "facil"+"itating", or multi-word phrase "machine"+"learning").
    {
        bool found = false;
        RectI bestRect{};
        double bestScore = 1e18;
        for (int a = 0; a < n; ++a) {
            if (boxes[static_cast<size_t>(a)].key.empty()) continue;
            std::u32string acc;
            RectI u = boxes[static_cast<size_t>(a)].rect;
            for (int b = a; b < n && (b - a) < 12; ++b) {
                if (b > a) {
                    const int gap = boxes[static_cast<size_t>(b)].rect.left - boxes[static_cast<size_t>(b - 1)].rect.right;
                    if (gap > maxIntraLineGap || gap < -lineHScreen) break;
                }
                const auto& cur = boxes[static_cast<size_t>(b)];
                if (cur.key.empty()) continue;
                acc += cur.key;
                u.left   = std::min(u.left,   cur.rect.left);
                u.top    = std::min(u.top,    cur.rect.top);
                u.right  = std::max(u.right,  cur.rect.right);
                u.bottom = std::max(u.bottom, cur.rect.bottom);

                if (acc.size() > targetKey.size()) break;
                if (acc == targetKey) {
                    const bool containsCur = u.contains(cursorX, cursorY, proxTol, proxTol);
                    const bool overlapsKnown = hasKnownRect &&
                        u.right >= hint.knownCharRect.left - proxTol &&
                        u.left <= hint.knownCharRect.right + proxTol;
                    if (containsCur || overlapsKnown) {
                        const double mid = (u.left + u.right) * 0.5;
                        const double dist = std::fabs(mid - static_cast<double>(cursorX));
                        const double bonus = u.contains(cursorX, cursorY, 2, 4) ? -500.0 : 0.0;
                        const double sc = dist + bonus;
                        if (!found || sc < bestScore) {
                            found = true;
                            bestScore = sc;
                            bestRect = u;
                        }
                    }
                    break;
                }
                if (targetKey.compare(0, acc.size(), acc) != 0) break;
            }
        }
        if (found) {
            g.hasExactRect = true;
            g.exactScreenRect = bestRect;
            return g;
        }
    }

    // 2) Hard left / right neighbor brackets from cleaned sentence context.
    const std::u32string leftKey = foldCompactMatchKey(hint.leftContext, trMode);
    const std::u32string rightKey = foldCompactMatchKey(hint.rightContext, trMode);
    const std::string& anchorStr = !hint.knownText.empty() ? hint.knownText : hint.anchoredSubChar;
    const std::u32string anchorKey = foldCompactMatchKey(anchorStr, trMode);

    const bool knownIsPrefix = !anchorKey.empty() && targetKey.size() > anchorKey.size() &&
                               targetKey.compare(0, anchorKey.size(), anchorKey) == 0;
    const bool knownIsSuffix = !anchorKey.empty() && targetKey.size() > anchorKey.size() &&
                               targetKey.compare(targetKey.size() - anchorKey.size(), anchorKey.size(), anchorKey) == 0;
    const bool knownIsOver = !anchorKey.empty() && anchorKey.size() > targetKey.size() &&
                             anchorKey.find(targetKey) != std::u32string::npos;

    const int refL = hasKnownRect ? hint.knownCharRect.left : cursorX;
    const int refR = hasKnownRect ? hint.knownCharRect.right : cursorX;
    const float maxNeighborSpan = std::max(estWordWScreen * 1.60f, static_cast<float>(lineHScreen) * 3.2f);
    const float estPrefL = knownIsPrefix ? static_cast<float>(refL)
                                         : (knownIsSuffix ? (static_cast<float>(refR) - estWordWScreen)
                                                          : (static_cast<float>(cursorX) - estWordWScreen * 0.5f));
    const float estPrefR = knownIsSuffix ? static_cast<float>(refR)
                                         : (knownIsPrefix ? (static_cast<float>(refL) + estWordWScreen)
                                                          : (static_cast<float>(cursorX) + estWordWScreen * 0.5f));

    if (!leftKey.empty()) {
        const int leftLimitX = knownIsPrefix ? (refL + 4) : (knownIsOver ? refR : (cursorX + 2));
        bool bestStrong = false;
        int bestCps = 0;
        float bestDist = 1e18f;
        int bestBoundX = 0;
        bool bestTrimmed = false;

        for (int i = n - 1; i >= 0; --i) {
            const auto& bk = boxes[static_cast<size_t>(i)].key;
            if (bk.empty()) continue;
            const int rx = boxes[static_cast<size_t>(i)].rect.right;
            if (rx > leftLimitX) continue;
            if (static_cast<float>(refR - rx) > maxNeighborSpan) break;
            if (bk.size() > leftKey.size() ||
                leftKey.compare(leftKey.size() - bk.size(), bk.size(), bk) != 0) {
                continue;
            }

            size_t matched = bk.size();
            int prevIdx = i;
            for (int k = i - 1; k >= 0 && matched < leftKey.size(); --k) {
                if (boxes[static_cast<size_t>(k)].key.empty()) continue;
                const int gap = boxes[static_cast<size_t>(prevIdx)].rect.left - boxes[static_cast<size_t>(k)].rect.right;
                if (gap > maxIntraLineGap) break;
                const auto& pk = boxes[static_cast<size_t>(k)].key;
                if (matched + pk.size() > leftKey.size()) break;
                if (leftKey.compare(leftKey.size() - matched - pk.size(), pk.size(), pk) != 0) break;
                matched += pk.size();
                prevIdx = k;
            }

            const bool strong = (matched >= 2) || (matched == leftKey.size()) || (i == 0);
            const float dist = std::fabs(static_cast<float>(rx) - estPrefL);
            if (!strong && dist > std::max(estWordWScreen * 0.40f, static_cast<float>(lineHScreen) * 0.70f)) {
                continue;
            }
            const bool better = (!g.hasHardLeft) ||
                                (strong && !bestStrong) ||
                                (strong == bestStrong && static_cast<int>(matched) > bestCps) ||
                                (strong == bestStrong && static_cast<int>(matched) == bestCps && dist < bestDist);
            if (better) {
                g.hasHardLeft = true;
                bestStrong = strong;
                bestCps = static_cast<int>(matched);
                bestDist = dist;
                bestBoundX = rx;
                bestTrimmed = boxes[static_cast<size_t>(i)].trimmedRight;
            }
        }
        if (g.hasHardLeft) {
            g.hardLeftScreen = bestBoundX;
            g.leftFromTrimmedPunct = bestTrimmed;
        }
    }

    if (!rightKey.empty()) {
        const int rightLimitX = (knownIsSuffix || knownIsPrefix) ? (refR - 4)
                                                                 : (knownIsOver ? refL : (cursorX - 2));
        bool bestStrong = false;
        int bestCps = 0;
        float bestDist = 1e18f;
        int bestBoundX = 0;
        bool bestTrimmed = false;

        for (int j = 0; j < n; ++j) {
            const auto& bk = boxes[static_cast<size_t>(j)].key;
            if (bk.empty()) continue;
            const int lx = boxes[static_cast<size_t>(j)].rect.left;
            if (lx < rightLimitX) continue;
            if (static_cast<float>(lx - refL) > maxNeighborSpan) break;
            if (bk.size() > rightKey.size() || rightKey.compare(0, bk.size(), bk) != 0) {
                continue;
            }

            size_t matched = bk.size();
            int prevIdx = j;
            for (int k = j + 1; k < n && matched < rightKey.size(); ++k) {
                if (boxes[static_cast<size_t>(k)].key.empty()) continue;
                const int gap = boxes[static_cast<size_t>(k)].rect.left - boxes[static_cast<size_t>(prevIdx)].rect.right;
                if (gap > maxIntraLineGap) break;
                const auto& nk = boxes[static_cast<size_t>(k)].key;
                if (matched + nk.size() > rightKey.size()) break;
                if (rightKey.compare(matched, nk.size(), nk) != 0) break;
                matched += nk.size();
                prevIdx = k;
            }

            const bool strong = (matched >= 2) || (matched == rightKey.size()) || (j == n - 1);
            const float dist = std::fabs(static_cast<float>(lx) - estPrefR);
            if (!strong && dist > std::max(estWordWScreen * 0.40f, static_cast<float>(lineHScreen) * 0.70f)) {
                continue;
            }
            const bool better = (!g.hasHardRight) ||
                                (strong && !bestStrong) ||
                                (strong == bestStrong && static_cast<int>(matched) > bestCps) ||
                                (strong == bestStrong && static_cast<int>(matched) == bestCps && dist < bestDist);
            if (better) {
                g.hasHardRight = true;
                bestStrong = strong;
                bestCps = static_cast<int>(matched);
                bestDist = dist;
                bestBoundX = lx;
                bestTrimmed = boxes[static_cast<size_t>(j)].trimmedLeft;
            }
        }
        if (g.hasHardRight) {
            g.hardRightScreen = bestBoundX;
            g.rightFromTrimmedPunct = bestTrimmed;
        }
    }

    if (g.hasHardLeft && g.hasHardRight) {
        const int bw = g.hardRightScreen - g.hardLeftScreen;
        const float minW = std::max(4.0f, estWordWScreen * 0.35f);
        const float maxW = std::max(estWordWScreen * 1.85f, static_cast<float>(lineHScreen) * 3.0f);
        if (bw < static_cast<int>(minW) || bw > static_cast<int>(maxW)) {
            const float errL = std::fabs(static_cast<float>(g.hardLeftScreen) - estPrefL);
            const float errR = std::fabs(static_cast<float>(g.hardRightScreen) - estPrefR);
            if (errL > errR) g.hasHardLeft = false;
            else g.hasHardRight = false;
        }
    }
    const int curTol = std::max(8, lineHScreen / 2);
    if (g.hasHardLeft && g.hardLeftScreen > cursorX + curTol && (!hasKnownRect || g.hardLeftScreen > refR)) {
        g.hasHardLeft = false;
    }
    if (g.hasHardRight && g.hardRightScreen < cursorX - curTol && (!hasKnownRect || g.hardRightScreen < refL)) {
        g.hasHardRight = false;
    }
    return g;
}

AnchorProjection computeAnchorProjection(const WordVisualMetrics& wordMetrics,
                                         const std::string& anchorText,
                                         int kL,
                                         int kR,
                                         int lcx,
                                         float fontEmPx,
                                         int boundL,
                                         int boundR,
                                         const std::vector<float>& colSum,
                                         float colThresh) {
    AnchorProjection proj;
    if (anchorText.empty() || kR <= kL || wordMetrics.glyphs.empty()) return proj;

    const WordVisualMetrics anchorMetrics = measureWordVisualMetrics(anchorText);
    if (anchorMetrics.glyphs.empty()) return proj;

    auto extractNonSpace = [](const std::vector<VisualGlyph>& gs, std::u32string& outKey, std::vector<size_t>& outIdx) {
        outKey.clear();
        outIdx.clear();
        for (size_t i = 0; i < gs.size(); ++i) {
            if (!gs[i].isSpace) {
                outKey.push_back(gs[i].folded);
                outIdx.push_back(i);
            }
        }
    };

    std::u32string wKey, aKey;
    std::vector<size_t> wMap, aMap;
    extractNonSpace(wordMetrics.glyphs, wKey, wMap);
    extractNonSpace(anchorMetrics.glyphs, aKey, aMap);
    if (wKey.empty() || aKey.empty()) return proj;

    const float kW = static_cast<float>(kR - kL + 1);
    const int maxX = static_cast<int>(colSum.size()) - 1;

    auto scoreCandidateBounds = [&](int cL, int cR) -> float {
        float pen = 0.0f;
        if (cL < boundL) pen += static_cast<float>(boundL - cL) * 4.0f;
        if (cR > boundR) pen += static_cast<float>(cR - boundR) * 4.0f;
        if (cL >= 0 && cL <= maxX) {
            int vl = snapToColValley(colSum, colThresh, cL, std::max(0, cL - 4), std::min(maxX, cL + 4), 4);
            pen += colSum[static_cast<size_t>(vl)] * 2.0f;
        }
        if (cR >= 0 && cR <= maxX) {
            int vr = snapToColValley(colSum, colThresh, cR, std::max(0, cR - 4), std::min(maxX, cR + 4), 4);
            pen += colSum[static_cast<size_t>(vr)] * 2.0f;
        }
        return pen;
    };

    // Mode 1: anchorText is a substring of word ("Autogef" -> "Autogefühl", "经"/"神经" -> "神经网络")
    if (aKey.size() <= wKey.size()) {
        float bestPen = 1e18f;
        size_t pos = 0;
        while ((pos = wKey.find(aKey, pos)) != std::u32string::npos) {
            const size_t gStart = wMap[pos];
            const size_t gEnd = wMap[pos + aKey.size() - 1] + 1;
            const float knownEm = glyphRangeEm(wordMetrics.glyphs, gStart, gEnd);
            const float prefEm = glyphRangeEm(wordMetrics.glyphs, 0, gStart);
            const float sufEm = glyphRangeEm(wordMetrics.glyphs, gEnd, wordMetrics.glyphs.size());

            float pxPerEm = fontEmPx;
            if (wordMetrics.isCjkDominant() && anchorMetrics.isCjkDominant() && anchorMetrics.totalCps >= 1) {
                const float charW = std::clamp(kW / static_cast<float>(anchorMetrics.totalCps),
                                               fontEmPx * 0.65f, fontEmPx * 1.32f);
                pxPerEm = charW * 1.05f;
            } else if (knownEm >= 1.35f) {
                pxPerEm = std::clamp(kW / knownEm, fontEmPx * 0.55f, fontEmPx * 1.55f);
            }

            const bool lockL = (gStart == 0);
            const bool lockR = (gEnd == wordMetrics.glyphs.size());
            const int cL = lockL ? kL : (kL - static_cast<int>(std::lround(prefEm * pxPerEm)));
            const int cR = lockR ? kR : (kR + static_cast<int>(std::lround(sufEm * pxPerEm)));
            const float pen = scoreCandidateBounds(cL, cR);
            if (!proj.valid || pen < bestPen) {
                bestPen = pen;
                proj.valid = true;
                proj.lockLeft = lockL;
                proj.lockRight = lockR;
                proj.isShrink = false;
                proj.predL = cL;
                proj.predR = cR;
                proj.pxPerEm = pxPerEm;
            }
            ++pos;
        }
        if (proj.valid) return proj;
    }

    // Mode 2: word is a substring of anchorText ("神经网络建模" -> "神经网络")
    if (wKey.size() < aKey.size()) {
        float bestPen = 1e18f;
        size_t pos = 0;
        const float totalAnchorEm = std::max(0.30f, anchorMetrics.visualEmWidth);
        const float pxPerEm = std::clamp(kW / totalAnchorEm, fontEmPx * 0.50f, fontEmPx * 1.65f);
        while ((pos = aKey.find(wKey, pos)) != std::u32string::npos) {
            const size_t gStart = aMap[pos];
            const size_t gEnd = aMap[pos + wKey.size() - 1] + 1;
            const float prefEm = glyphRangeEm(anchorMetrics.glyphs, 0, gStart);
            const float sufEm = glyphRangeEm(anchorMetrics.glyphs, gEnd, anchorMetrics.glyphs.size());
            const bool lockL = (gStart == 0);
            const bool lockR = (gEnd == anchorMetrics.glyphs.size());
            const int cL = lockL ? kL : (kL + static_cast<int>(std::lround(prefEm * pxPerEm)));
            const int cR = lockR ? kR : (kR - static_cast<int>(std::lround(sufEm * pxPerEm)));
            float pen = scoreCandidateBounds(cL, cR);
            if (lcx < cL) pen += static_cast<float>(cL - lcx) * 3.0f;
            if (lcx > cR) pen += static_cast<float>(lcx - cR) * 3.0f;
            if (!proj.valid || pen < bestPen) {
                bestPen = pen;
                proj.valid = true;
                proj.lockLeft = lockL;
                proj.lockRight = lockR;
                proj.isShrink = true;
                proj.predL = std::clamp(cL, kL, kR);
                proj.predR = std::clamp(cR, proj.predL, kR);
                proj.pxPerEm = pxPerEm;
            }
            ++pos;
        }
        if (proj.valid) return proj;
    }

    // Mode 3: Significant shared prefix or suffix (>= 3 codepoints, e.g. "Autogef訃" -> "Autogefühl")
    const size_t minLen = std::min(wKey.size(), aKey.size());
    size_t pref = 0;
    while (pref < minLen && wKey[pref] == aKey[pref]) ++pref;
    if (pref >= 3) {
        const float pxPerEm = std::clamp(kW / std::max(0.50f, anchorMetrics.visualEmWidth),
                                         fontEmPx * 0.65f, fontEmPx * 1.45f);
        proj.valid = true;
        proj.lockLeft = true;
        proj.lockRight = false;
        proj.predL = kL;
        proj.predR = kL + static_cast<int>(std::lround(wordMetrics.visualEmWidth * pxPerEm)) - 1;
        proj.pxPerEm = pxPerEm;
        return proj;
    }
    size_t suf = 0;
    while (suf < minLen && wKey[wKey.size() - 1 - suf] == aKey[aKey.size() - 1 - suf]) ++suf;
    if (suf >= 3) {
        const float pxPerEm = std::clamp(kW / std::max(0.50f, anchorMetrics.visualEmWidth),
                                         fontEmPx * 0.65f, fontEmPx * 1.45f);
        proj.valid = true;
        proj.lockLeft = false;
        proj.lockRight = true;
        proj.predR = kR;
        proj.predL = kR - static_cast<int>(std::lround(wordMetrics.visualEmWidth * pxPerEm)) + 1;
        proj.pxPerEm = pxPerEm;
        return proj;
    }
    return proj;
}

} // namespace locator_detail

float estimateWordVisualEmWidth(const std::string& word) {
    return locator_detail::measureWordVisualMetrics(word).visualEmWidth;
}

bool shouldRefineHighlightRectForCorrection(const std::string& ocrWord,
                                            const std::string& correctedWord,
                                            const RectI& ocrWordRect,
                                            bool isProvisionalCjkChar) {
    if (correctedWord.empty()) return false;
    if (ocrWordRect.empty() || ocrWord.empty()) return true;

    const bool trMode = hasTurkishSpecificChars(ocrWord) || hasTurkishSpecificChars(correctedWord);
    if (toLowerUtf8(ocrWord, trMode) == toLowerUtf8(correctedWord, trMode)) return false;

    const size_t oldCps = countUtf8Codepoints(ocrWord);
    const size_t newCps = countUtf8Codepoints(correctedWord);
    if (isProvisionalCjkChar && newCps > oldCps) return true;

    const float oldEm = estimateWordVisualEmWidth(ocrWord);
    const float newEm = estimateWordVisualEmWidth(correctedWord);
    const float absDiff = std::fabs(newEm - oldEm);

    const std::u32string fOld = foldCompactMatchKey(ocrWord, trMode);
    const std::u32string fNew = foldCompactMatchKey(correctedWord, trMode);
    if (!fOld.empty() && !fNew.empty() && fOld != fNew) {
        if (fNew.find(fOld) != std::u32string::npos || fOld.find(fNew) != std::u32string::npos) {
            return absDiff >= 0.30f;
        }
        const size_t minLen = std::min(fOld.size(), fNew.size());
        size_t pref = 0;
        while (pref < minLen && fOld[pref] == fNew[pref]) ++pref;
        size_t suf = 0;
        while (suf < minLen && fOld[fOld.size() - 1 - suf] == fNew[fNew.size() - 1 - suf]) ++suf;
        if ((pref >= 3 || suf >= 3) && absDiff >= 0.45f) return true;
    }

    if (absDiff < 0.65f) return false;
    return oldEm < 0.25f || newEm / oldEm < 0.80f || newEm / oldEm > 1.22f;
}

void attachSentenceContextToLocateHint(const HighlightedText& sentence,
                                       const std::string& targetWord,
                                       WordLocateHint& hint) {
    if (sentence.text.empty() || sentence.highlights.empty()) return;
    const auto& sp = sentence.highlights[0];
    if (sp.start >= sentence.text.size() || sp.start + sp.length > sentence.text.size()) return;
    if (!targetWord.empty()) {
        const std::string hl = sentence.text.substr(sp.start, sp.length);
        const bool trMode = hasTurkishSpecificChars(hl) || hasTurkishSpecificChars(targetWord);
        const std::u32string kHl = foldCompactMatchKey(hl, trMode);
        const std::u32string kW = foldCompactMatchKey(targetWord, trMode);
        if (!kHl.empty() && !kW.empty() && kHl != kW &&
            kHl.find(kW) == std::u32string::npos && kW.find(kHl) == std::u32string::npos) {
            return;
        }
    }
    hint.leftContext = sentence.text.substr(0, sp.start);
    hint.rightContext = sentence.text.substr(sp.start + sp.length);
}

} // namespace hoverdict
