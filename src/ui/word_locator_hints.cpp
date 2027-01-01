#include "ui/word_locator_internal.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace hoverdict {

namespace {

uint32_t foldLatinDiacriticLowerCp(uint32_t cp, bool turkishMode) {
    cp = toLowerCodepoint(cp, turkishMode);
    if (cp == 0x0451) return 0x0435; // Cyrillic ё -> е
    if (cp == 0x0131) return 'i'; // Turkish dotless ı -> i
    if ((cp >= 0x00E0 && cp <= 0x00E5) || cp == 0x0101 || cp == 0x0103 || cp == 0x0105) return 'a';
    if (cp == 0x00E7 || cp == 0x0107 || cp == 0x010D) return 'c';
    if (cp == 0x010F || cp == 0x0111) return 'd';
    if ((cp >= 0x00E8 && cp <= 0x00EB) || cp == 0x0113 || cp == 0x0119 || cp == 0x011B) return 'e';
    if ((cp >= 0x00EC && cp <= 0x00EF) || cp == 0x012B) return 'i';
    if (cp == 0x013A || cp == 0x013C || cp == 0x0142) return 'l';
    if (cp == 0x00F1 || cp == 0x0144 || cp == 0x0148) return 'n';
    if ((cp >= 0x00F2 && cp <= 0x00F6) || cp == 0x00F8 || cp == 0x014D || cp == 0x0151 || cp == 0x01A1) return 'o';
    if (cp == 0x0155 || cp == 0x0159) return 'r';
    if (cp == 0x015B || cp == 0x015F || cp == 0x0161 || cp == 0x0219) return 's';
    if (cp == 0x0163 || cp == 0x0165 || cp == 0x021B) return 't';
    if ((cp >= 0x00F9 && cp <= 0x00FC) || cp == 0x016B || cp == 0x016F || cp == 0x0171 || cp == 0x01B0) return 'u';
    if (cp == 0x00FD || cp == 0x00FF) return 'y';
    if (cp == 0x011F) return 'g';
    if (cp == 0x017A || cp == 0x017C || cp == 0x017E) return 'z';
    return cp;
}

bool isWhitespaceCp(uint32_t cp) {
    return cp <= 0x20 || cp == 0x00A0 || cp == 0x3000;
}

bool isUnspacedCjkWideCp(uint32_t cp) {
    return isCjkIdeographCp(cp) || isKanaCp(cp) || (cp >= 0xFF01 && cp <= 0xFF60);
}

bool isConnectedTopBarBrahmicCp(uint32_t cp) {
    return (cp >= 0x0900 && cp <= 0x0A7F); // Devanagari, Bengali, Gurmukhi (shirorekha/matra bar)
}

bool isTallOrDescenderCp(uint32_t cp) {
    if (isUnicodeUpperCp(cp) || isUnspacedCjkWideCp(cp) || isHangulCp(cp) ||
        isArabicCp(cp) || isUnspacedBrahmicCp(cp) || isConnectedTopBarBrahmicCp(cp)) {
        return true;
    }
    if (cp == 'b' || cp == 'd' || cp == 'f' || cp == 'g' || cp == 'h' || cp == 'i' ||
        cp == 'j' || cp == 'k' || cp == 'l' || cp == 'p' || cp == 'q' || cp == 't' || cp == 'y' ||
        (cp >= '0' && cp <= '9')) {
        return true;
    }
    if (isLatinExtendedLetterCp(cp)) return true; // Diacritics above/below extend vertical extent
    // Cyrillic ascenders/descenders: б, д, ё, й, р, у, ф, ц, щ, і, ї, ґ, ј
    if (cp == 0x0431 || cp == 0x0434 || cp == 0x0451 || cp == 0x0439 || cp == 0x0440 ||
        cp == 0x0443 || cp == 0x0444 || cp == 0x0446 || cp == 0x0449 || cp == 0x0456 ||
        cp == 0x0457 || cp == 0x0491 || cp == 0x0458) {
        return true;
    }
    // Hebrew ascender (ל) and final descenders (ך ן ף ץ)
    if (cp == 0x05DC || cp == 0x05DA || cp == 0x05DF || cp == 0x05E3 || cp == 0x05E5) return true;
    // Greek ascenders/descenders
    if (cp == 0x03B2 || cp == 0x03B3 || cp == 0x03B4 || cp == 0x03B6 || cp == 0x03B7 ||
        cp == 0x03B8 || cp == 0x03BB || cp == 0x03BC || cp == 0x03BE || cp == 0x03C1 ||
        cp == 0x03C2 || cp == 0x03C6 || cp == 0x03C7 || cp == 0x03C8) {
        return true;
    }
    return false;
}

bool isMatchableWordCp(uint32_t cp) {
    return isUnicodeLetterCp(cp) || (cp >= '0' && cp <= '9');
}

enum class ScriptBucket : uint8_t {
    None = 0,
    Latin,
    Cyrillic,
    Greek,
    Arabic,
    Hebrew,
    Hangul,
    CjkOrKana,
    Brahmic,
    Other
};

ScriptBucket dominantWordScriptBucket(const std::string& s) {
    int counts[10] = {};
    for (size_t pos = 0; pos < s.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (isUnicodeCombiningMarkCp(cp) || isUnspacedBrahmicCombiningCp(cp)) continue;
        if (isLatinLetterCp(cp)) ++counts[static_cast<int>(ScriptBucket::Latin)];
        else if (isCyrillicCp(cp)) ++counts[static_cast<int>(ScriptBucket::Cyrillic)];
        else if (isGreekCp(cp)) ++counts[static_cast<int>(ScriptBucket::Greek)];
        else if (isArabicCp(cp)) ++counts[static_cast<int>(ScriptBucket::Arabic)];
        else if (isHebrewCp(cp)) ++counts[static_cast<int>(ScriptBucket::Hebrew)];
        else if (isHangulCp(cp)) ++counts[static_cast<int>(ScriptBucket::Hangul)];
        else if (isCjkIdeographCp(cp) || isKanaCp(cp)) ++counts[static_cast<int>(ScriptBucket::CjkOrKana)];
        else if (isUnspacedBrahmicCp(cp) || (cp >= 0x0900 && cp <= 0x0D7F)) ++counts[static_cast<int>(ScriptBucket::Brahmic)];
        else if (isUnicodeLetterCp(cp)) ++counts[static_cast<int>(ScriptBucket::Other)];
    }
    ScriptBucket best = ScriptBucket::None;
    int bestCnt = 0;
    for (int i = 1; i < 10; ++i) {
        if (counts[i] > bestCnt) {
            bestCnt = counts[i];
            best = static_cast<ScriptBucket>(i);
        }
    }
    return best;
}

float emWidthOfCodepoint(uint32_t cp) {
    return visualEmWidthOfCp(cp);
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
    std::string rawText;
    RectI rect;
    bool trimmedLeft = false;
    bool trimmedRight = false;
};

TrimmedOcrBox makeTrimmedOcrBox(const OcrWordBox& wb, bool trMode) {
    TrimmedOcrBox out;
    out.rawText = wb.text;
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
    bool prevWasHangul = false;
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
            prevWasHangul = false;
            continue;
        }
        prevWasSpace = false;
        const bool isCombining = isUnicodeCombiningMarkCp(cp) || isUnspacedBrahmicCombiningCp(cp);
        if (isCombining) continue;
        ++m.totalCps;
        const bool cjk = isUnspacedCjkWideCp(cp);
        const bool hangul = !cjk && isHangulCp(cp);
        if (cjk) ++m.cjkCps;
        else if (hangul) ++m.hangulCps;
        else if (isArabicCp(cp)) ++m.arabicCps;
        else if (isUnspacedBrahmicCp(cp)) ++m.unspacedBrahmicCps;
        else if (isConnectedTopBarBrahmicCp(cp)) ++m.connectedBrahmicCps;
        if (isTallOrDescenderCp(cp)) m.hasTallOrDescenderGlyph = true;
        if (prevWasHangul && hangul) m.visualEmWidth += 0.18f;
        prevWasHangul = hangul;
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

bool isAnchorCompatibleForScale(const std::string& targetWord, const std::string& anchorText) {
    if (targetWord.empty() || anchorText.empty()) return false;
    const ScriptBucket sTgt = dominantWordScriptBucket(targetWord);
    const ScriptBucket sAnc = dominantWordScriptBucket(anchorText);
    if (sTgt != ScriptBucket::None && sAnc != ScriptBucket::None && sTgt != sAnc) return false;

    const bool trMode = hasTurkishSpecificChars(targetWord) || hasTurkishSpecificChars(anchorText);
    const std::u32string kTgt = foldCompactMatchKey(targetWord, trMode);
    const std::u32string kAnc = foldCompactMatchKey(anchorText, trMode);
    if (kTgt.empty() || kAnc.empty()) return false;
    if (kTgt == kAnc || kTgt.find(kAnc) != std::u32string::npos || kAnc.find(kTgt) != std::u32string::npos) {
        return true;
    }
    const size_t minLen = std::min(kTgt.size(), kAnc.size());
    size_t pref = 0;
    while (pref < minLen && kTgt[pref] == kAnc[pref]) ++pref;
    if (pref >= 2) return true;
    size_t suf = 0;
    while (suf < minLen && kTgt[kTgt.size() - 1 - suf] == kAnc[kAnc.size() - 1 - suf]) ++suf;
    return suf >= 2;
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
            while (vl > minX && colSum[static_cast<size_t>(vl - 1)] <= valleyThresh && (x - vl) < 5) --vl;
            while (vr < maxX && colSum[static_cast<size_t>(vr + 1)] <= valleyThresh && (vr - x) < 5) ++vr;
            valleyW = std::min(7, vr - vl + 1);
        }
        const float distPen = static_cast<float>(std::abs(x - targetX)) * 0.08f;
        const float gapBonus = (valleyW >= 2) ? (static_cast<float>(valleyW - 1) * 0.22f) : 0.0f;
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
        int bestLeftIdx = -1;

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
                bestLeftIdx = i;
            }
        }
        if (g.hasHardLeft) {
            // Advance past standalone separator/punctuation boxes (e.g. "/", "—", "«", "(") between
            // the matched left neighbor and the hovered word so they are never swallowed into the highlight.
            if (bestLeftIdx >= 0) {
                size_t lastWordEnd = 0;
                for (size_t p = 0; p < hint.leftContext.size(); ) {
                    uint32_t cp = decodeUtf8Codepoint(hint.leftContext, p);
                    if (isMatchableWordCp(cp)) lastWordEnd = p;
                }
                const std::string trailPunct = hint.leftContext.substr(lastWordEnd);
                if (!trailPunct.empty()) {
                    for (int k = bestLeftIdx + 1; k < n; ++k) {
                        if (!boxes[static_cast<size_t>(k)].key.empty()) break;
                        const int gap = boxes[static_cast<size_t>(k)].rect.left - bestBoundX;
                        if (gap > maxIntraLineGap || boxes[static_cast<size_t>(k)].rect.right > leftLimitX) break;
                        const std::string tok = trimAscii(boxes[static_cast<size_t>(k)].rawText);
                        if (!tok.empty() && trailPunct.find(tok) != std::string::npos) {
                            bestBoundX = boxes[static_cast<size_t>(k)].rect.right;
                            bestTrimmed = false;
                        }
                    }
                }
            }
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
        int bestRightIdx = -1;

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
                bestRightIdx = j;
            }
        }
        if (g.hasHardRight) {
            if (bestRightIdx >= 0) {
                size_t firstWordStart = hint.rightContext.size();
                for (size_t p = 0; p < hint.rightContext.size(); ) {
                    const size_t b0 = p;
                    uint32_t cp = decodeUtf8Codepoint(hint.rightContext, p);
                    if (isMatchableWordCp(cp)) { firstWordStart = b0; break; }
                }
                const std::string leadPunct = hint.rightContext.substr(0, firstWordStart);
                if (!leadPunct.empty()) {
                    for (int k = bestRightIdx - 1; k >= 0; --k) {
                        if (!boxes[static_cast<size_t>(k)].key.empty()) break;
                        const int gap = bestBoundX - boxes[static_cast<size_t>(k)].rect.right;
                        if (gap > maxIntraLineGap || boxes[static_cast<size_t>(k)].rect.left < rightLimitX) break;
                        const std::string tok = trimAscii(boxes[static_cast<size_t>(k)].rawText);
                        if (!tok.empty() && leadPunct.find(tok) != std::string::npos) {
                            bestBoundX = boxes[static_cast<size_t>(k)].rect.left;
                            bestTrimmed = false;
                        }
                    }
                }
            }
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

void checkAttachedContextNeighbors(const WordLocateHint& hint,
                                   bool& outAttachedLeftWord,
                                   bool& outAttachedRightWord,
                                   int* outAttachedLeftHangulCps,
                                   int* outAttachedRightHangulCps) {
    outAttachedLeftWord = false;
    outAttachedRightWord = false;
    int leftHangul = 0, rightHangul = 0;
    if (!hint.leftContext.empty()) {
        uint32_t lastCp = 0;
        for (size_t pos = 0; pos < hint.leftContext.size(); ) {
            const uint32_t cp = decodeUtf8Codepoint(hint.leftContext, pos);
            if (isUnicodeCombiningMarkCp(cp) || isUnspacedBrahmicCombiningCp(cp)) continue;
            lastCp = cp;
            if (isHangulCp(cp)) ++leftHangul;
            else leftHangul = 0;
        }
        outAttachedLeftWord = isMatchableWordCp(lastCp);
    }
    if (!hint.rightContext.empty()) {
        size_t pos = 0;
        const uint32_t firstCp = decodeUtf8Codepoint(hint.rightContext, pos);
        outAttachedRightWord = isMatchableWordCp(firstCp);
        if (isHangulCp(firstCp)) {
            rightHangul = 1;
            while (pos < hint.rightContext.size() && rightHangul < 6) {
                const uint32_t cp = decodeUtf8Codepoint(hint.rightContext, pos);
                if (isHangulCp(cp)) ++rightHangul;
                else break;
            }
        }
    }
    if (outAttachedLeftHangulCps) *outAttachedLeftHangulCps = std::min(6, leftHangul);
    if (outAttachedRightHangulCps) *outAttachedRightHangulCps = std::min(6, rightHangul);
}

} // namespace locator_detail

float estimateWordVisualEmWidth(const std::string& word) {
    return locator_detail::measureWordVisualMetrics(word).visualEmWidth;
}

bool shouldRefineHighlightRectForCorrection(const std::string& ocrWord,
                                            const std::string& correctedWord,
                                            const RectI& ocrWordRect,
                                            bool isProvisionalCjkChar,
                                            bool hadExtraWordRects) {
    if (correctedWord.empty()) return false;
    if (ocrWordRect.empty() || ocrWord.empty()) return true;

    const bool trMode = hasTurkishSpecificChars(ocrWord) || hasTurkishSpecificChars(correctedWord);
    if (toLowerUtf8(ocrWord, trMode) == toLowerUtf8(correctedWord, trMode)) return false;

    // Cross-line picks (`extraWordRects` non-empty) must always re-resolve when the LLM alters the word
    // so stale second-line highlights are cleared or updated to the true wrapped half.
    if (hadExtraWordRects) return true;

    // Cross-script OCR corrections (e.g. Latin misread "YKpaiH1" -> Cyrillic "України") frequently
    // originate from truncated or mis-segmented OCR sub-boxes; always refine highlight bounds.
    const ScriptBucket sOld = dominantWordScriptBucket(ocrWord);
    const ScriptBucket sNew = dominantWordScriptBucket(correctedWord);
    if (sOld != ScriptBucket::None && sNew != ScriptBucket::None && sOld != sNew) return true;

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

        // Distinct word replacements of similar width (e.g. neighbor mispick "dual"->"color" or
        // corrupted cross-line join "branch-urons"->"branch-specific") have edit distance >= 2;
        // single-character OCR typos on the same box ("reader"->"render", "闫"->"闻") have dist <= 1.
        const size_t maxLen = std::max(fOld.size(), fNew.size());
        if (maxLen >= 2 && maxLen <= 48) {
            std::vector<size_t> dp(fNew.size() + 1);
            for (size_t j = 0; j <= fNew.size(); ++j) dp[j] = j;
            for (size_t i = 1; i <= fOld.size(); ++i) {
                size_t prev = dp[0];
                dp[0] = i;
                for (size_t j = 1; j <= fNew.size(); ++j) {
                    const size_t cur = dp[j];
                    const size_t cost = (fOld[i - 1] == fNew[j - 1]) ? 0u : 1u;
                    dp[j] = std::min({ dp[j] + 1, dp[j - 1] + 1, prev + cost });
                    prev = cur;
                }
            }
            if (dp[fNew.size()] >= 2) return true;
        }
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
    size_t ctxStart = sp.start;
    size_t ctxEnd = sp.start + sp.length;
    if (!targetWord.empty()) {
        const std::string hl = sentence.text.substr(sp.start, sp.length);
        const bool trMode = hasTurkishSpecificChars(hl) || hasTurkishSpecificChars(targetWord);
        const std::u32string kHl = foldCompactMatchKey(hl, trMode);
        const std::u32string kW = foldCompactMatchKey(targetWord, trMode);
        if (!kHl.empty() && !kW.empty() && kHl != kW &&
            kHl.find(kW) == std::u32string::npos && kW.find(kHl) == std::u32string::npos) {
            return;
        }
        if (hl.size() > targetWord.size()) {
            const size_t subPos = hl.find(targetWord);
            if (subPos != std::string::npos) {
                ctxStart = sp.start + subPos;
                ctxEnd = ctxStart + targetWord.size();
            }
        }
    }
    hint.leftContext = sentence.text.substr(0, ctxStart);
    hint.rightContext = sentence.text.substr(ctxEnd);
}

} // namespace hoverdict
