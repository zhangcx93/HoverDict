#pragma once

#include "ocr/sentence_extractor.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict::ocr_detail {

inline bool isAsciiUpper(char c) { return c >= 'A' && c <= 'Z'; }
inline bool isAsciiLower(char c) { return c >= 'a' && c <= 'z'; }
inline bool isAsciiDigit(char c) { return c >= '0' && c <= '9'; }

inline uint32_t firstCodepoint(const std::string& s) {
    size_t pos = 0;
    return decodeUtf8Codepoint(s, pos);
}

inline uint32_t lastCodepoint(const std::string& s) {
    if (s.empty()) return 0;
    size_t pos = s.size() - 1;
    while (pos > 0 && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80) --pos;
    return decodeUtf8Codepoint(s, pos);
}

inline bool isCjkOrFullwidthPunct(uint32_t cp) {
    if ((cp >= 0x3005 && cp <= 0x3007) || cp == 0x303B) return false; // 々 〆 〇 〻
    if (cp >= 0x3000 && cp <= 0x303F) return true;
    if (cp == 0x30A0 || cp == 0x30FB) return true; // ゠ ・
    return (cp >= 0xFF01 && cp <= 0xFF0F) || (cp >= 0xFF1A && cp <= 0xFF20) ||
           (cp >= 0xFF3B && cp <= 0xFF40) || (cp >= 0xFF5B && cp <= 0xFF65) ||
           (cp >= 0xFFE0 && cp <= 0xFFEE);
}

inline bool isMathOperatorOrNotationCp(uint32_t cp) {
    return (cp >= 0x2190 && cp <= 0x22FF) || (cp >= 0x2100 && cp <= 0x214F) ||
           (cp >= 0x2070 && cp <= 0x209F) || (cp >= 0x27C0 && cp <= 0x27EF) ||
           (cp >= 0x2980 && cp <= 0x2AFF) ||
           cp == 0x00B1 || cp == 0x00B2 || cp == 0x00B3 || cp == 0x00B9 ||
           cp == 0x00D7 || cp == 0x00F7 || cp == 0x00AC || cp == 0x00B7;
}

inline bool isNonAsciiMiscSymbol(uint32_t cp) {
    if (cp == 0x00A1 || cp == 0x00BF || cp == 0x00AB || cp == 0x00BB ||
        cp == 0x00B0 || cp == 0x00A7 || cp == 0x00B6) {
        return false;
    }
    return !isMathOperatorOrNotationCp(cp) &&
           ((cp >= 0x00A1 && cp <= 0x00BF) || (cp >= 0x2300 && cp <= 0x27BF));
}

inline bool isOuterWrapperCodepoint(uint32_t cp) {
    if (cp <= 0x20) return true;
    switch (cp) {
        case '.': case ',': case ';': case ':': case '!': case '?':
        case '"': case '\'': case '(': case ')': case '[': case ']':
        case '-': case 0x00AD:
        case 0x00A1: case 0x00BF:
        case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014:
        case 0x2018: case 0x2019: case 0x201C: case 0x201D:
        case 0x00AB: case 0x00BB:
        case 0x05BE: case 0x05C0: case 0x05C3: case 0x05F3: case 0x05F4:
        case 0x060C: case 0x061B: case 0x061F: case 0x06D4:
        case 0x0964: case 0x0965:
            return true;
        default: return isCjkOrFullwidthPunct(cp);
    }
}

inline bool isWeirdAsciiSymbol(uint32_t cp) {
    switch (cp) {
        case '+': case '=': case '{': case '}': case '|': case '\\':
        case '~': case '^': case '*': case '%': case '$': case '#':
        case '<': case '>': return true;
        default: return false;
    }
}

inline bool isMathOperatorToken(const std::string& tok) {
    if (tok.empty()) return false;
    if (tok.size() == 1) {
        char c = tok[0];
        return c == '+' || c == '-' || c == '=' || c == '*' || c == '/' ||
               c == '<' || c == '>' || c == '|' || c == '^' || c == '~';
    }
    if (tok == "<=" || tok == ">=" || tok == "==" || tok == "!=" || tok == "->" || tok == "::") return true;
    size_t pos = 0;
    uint32_t cp = decodeUtf8Codepoint(tok, pos);
    return pos == tok.size() && (isMathOperatorOrNotationCp(cp) || isGreekCp(cp));
}

enum class TokenScript : uint8_t {
    None = 0, Latin, Cjk, Kana, Hangul, Cyrillic, Arabic, Greek, Hebrew, Indic, UnspacedBrahmic, OtherLetter
};

inline TokenScript scriptOfCodepoint(uint32_t cp) {
    if (isLatinLetterCp(cp)) return TokenScript::Latin;
    if (isCjkIdeographCp(cp)) return TokenScript::Cjk;
    if (isKanaCp(cp)) return TokenScript::Kana;
    if (isHangulCp(cp)) return TokenScript::Hangul;
    if (isCyrillicCp(cp)) return TokenScript::Cyrillic;
    if (isArabicCp(cp)) return TokenScript::Arabic;
    if (isGreekCp(cp)) return TokenScript::Greek;
    if (isHebrewCp(cp)) return TokenScript::Hebrew;
    if (isSpacedIndicCp(cp)) return TokenScript::Indic;
    if (isUnspacedBrahmicCp(cp)) return TokenScript::UnspacedBrahmic;
    if (isUnicodeLetterCp(cp) && !isUnicodeCombiningMarkCp(cp)) return TokenScript::OtherLetter;
    return TokenScript::None;
}

struct ScriptPrefs {
    bool any = false, latin = false, cjk = false, kana = false, hangul = false;
    bool cyrillic = false, arabic = false, greek = false, hebrew = false;
    bool indic = false, unspacedBrahmic = false, otherLetter = false;
    static ScriptPrefs fromOptions(const OcrPickupOptions& opts);
    bool accepts(TokenScript sc) const;
};

inline bool isSubstantiveNonLookupToken(const std::string& rawToken) {
    size_t pos = 0;
    while (pos < rawToken.size()) {
        uint32_t cp = decodeUtf8Codepoint(rawToken, pos);
        if (isUnicodeLetterCp(cp) || isNonAsciiMiscSymbol(cp) || isMathOperatorOrNotationCp(cp) ||
            (cp < 0x80 && isAsciiDigit(static_cast<char>(cp)))) return true;
    }
    return false;
}

inline bool isPureLatinWordToken(const std::string& tok) {
    bool hasLetter = false;
    size_t pos = 0;
    while (pos < tok.size()) {
        uint32_t cp = decodeUtf8Codepoint(tok, pos);
        if (isLatinLetterCp(cp)) hasLetter = true;
        else if (cp != '\'' && cp != '-') return false;
    }
    return hasLetter;
}

inline bool isPureCjkToken(const std::string& tok) {
    bool hasCjk = false;
    size_t pos = 0;
    while (pos < tok.size()) {
        if (isCjkIdeographCp(decodeUtf8Codepoint(tok, pos))) hasCjk = true;
        else return false;
    }
    return hasCjk;
}

inline size_t trailingLineBreakHyphenLen(const std::string& s) {
    if (s.empty()) return 0;
    if (s.back() == '-') return 1;
    if (s.size() >= 2 && static_cast<unsigned char>(s[s.size() - 2]) == 0xC2 &&
        static_cast<unsigned char>(s[s.size() - 1]) == 0xAD) return 2;
    if (s.size() >= 3 && static_cast<unsigned char>(s[s.size() - 3]) == 0xE2 &&
        static_cast<unsigned char>(s[s.size() - 2]) == 0x80) {
        unsigned char b2 = static_cast<unsigned char>(s[s.size() - 1]);
        if (b2 == 0x90 || b2 == 0x91 || b2 == 0x93) return 3;
    }
    return 0;
}

inline double pointToRectDistSq(int px, int py, const RectI& r) {
    int dx = (px < r.left) ? (r.left - px) : (px > r.right ? (px - r.right) : 0);
    int dy = (py < r.top) ? (r.top - py) : (py > r.bottom ? (py - r.bottom) : 0);
    return static_cast<double>(dx) * dx + static_cast<double>(dy) * dy;
}

inline uint8_t bgrLumU8(uint8_t b, uint8_t g, uint8_t r) {
    return static_cast<uint8_t>((static_cast<uint32_t>(r) * 77u +
                                 static_cast<uint32_t>(g) * 150u +
                                 static_cast<uint32_t>(b) * 29u) >> 8);
}

inline uint8_t medianOfU8(std::vector<uint8_t>& v) {
    if (v.empty()) return 128;
    const size_t mid = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + static_cast<ptrdiff_t>(mid), v.end());
    return v[mid];
}

// Fast (<0.02ms) check for any plausible glyph contrast near the cursor (scaling DIP radii by
// (dpi / 96) * max(1, pixelScale)) so modifier taps or hovers over blank dark/light margins and
// solid UI chrome exit immediately without running multi-pass neural pixel OCR.
inline bool hasPlausibleGlyphContrastNearCursor(const CapturedImage& img) {
    if (!img.valid()) return false;
    const float pxScale = std::max(1.0f, img.pixelScale);
    const float dipToPx = (static_cast<float>(img.dpi > 0 ? img.dpi : 96u) / 96.0f) * pxScale;
    const int cx = static_cast<int>(std::lround((img.cursorX - img.screenX) * pxScale));
    const int cy = static_cast<int>(std::lround((img.cursorY - img.screenY) * pxScale));
    const int rx = std::max(16, static_cast<int>(std::lround(38.0f * dipToPx)));
    const int ry = std::max(12, static_cast<int>(std::lround(20.0f * dipToPx)));
    const int x0 = std::clamp(cx - rx, 0, img.width - 1);
    const int x1 = std::clamp(cx + rx, x0 + 1, img.width);
    const int y0 = std::clamp(cy - ry, 0, img.height - 1);
    const int y1 = std::clamp(cy + ry, y0 + 1, img.height);
    if (x1 - x0 < 6 || y1 - y0 < 4) return false;

    int minL = 255, maxL = 0;
    int edgeSteps = 0;
    const int step = std::max(1, static_cast<int>(std::lround(pxScale)));
    for (int y = y0; y < y1; y += step) {
        const uint8_t* row = img.bgra.data() + static_cast<size_t>(y) * img.width * 4;
        const uint8_t* aboveRow = (y >= y0 + step)
            ? (img.bgra.data() + static_cast<size_t>(y - step) * img.width * 4)
            : nullptr;
        int prevB = row[x0 * 4 + 0], prevG = row[x0 * 4 + 1], prevR = row[x0 * 4 + 2];
        int prevL = bgrLumU8(static_cast<uint8_t>(prevB), static_cast<uint8_t>(prevG), static_cast<uint8_t>(prevR));
        minL = std::min(minL, prevL);
        maxL = std::max(maxL, prevL);
        for (int x = x0 + step; x < x1; x += step) {
            const int b = row[x * 4 + 0], g = row[x * 4 + 1], r = row[x * 4 + 2];
            const int l = bgrLumU8(static_cast<uint8_t>(b), static_cast<uint8_t>(g), static_cast<uint8_t>(r));
            minL = std::min(minL, l);
            maxL = std::max(maxL, l);
            int chDiff = std::max({ std::abs(r - prevR), std::abs(g - prevG), std::abs(b - prevB) });
            int lumDiff = std::abs(l - prevL);
            if (aboveRow) {
                const int ab = aboveRow[x * 4 + 0], ag = aboveRow[x * 4 + 1], ar = aboveRow[x * 4 + 2];
                const int al = bgrLumU8(static_cast<uint8_t>(ab), static_cast<uint8_t>(ag), static_cast<uint8_t>(ar));
                lumDiff = std::max(lumDiff, std::abs(l - al));
                chDiff = std::max({ chDiff, std::abs(r - ar), std::abs(g - ag), std::abs(b - ab) });
            }
            if (lumDiff >= 12 || chDiff >= 18) {
                if (++edgeSteps >= 4 && (maxL - minL >= 12 || chDiff >= 18)) {
                    return true;
                }
            }
            prevB = b; prevG = g; prevR = r; prevL = l;
        }
    }
    return (maxL - minL) >= 14 && edgeSteps >= 3;
}

struct CursorLocalStats {
    double avgLum = 255.0;
    int contrast = 0;
};

inline CursorLocalStats estimateCursorLocalStats(const CapturedImage& img) {
    CursorLocalStats st;
    if (!img.valid()) return st;
    const int cx = img.cursorX - img.screenX;
    const int cy = img.cursorY - img.screenY;
    const int x0 = std::max(0, cx - 90), y0 = std::max(0, cy - 45);
    const int x1 = std::min(img.width, cx + 90), y1 = std::min(img.height, cy + 45);
    if (x1 <= x0 || y1 <= y0) return st;
    uint64_t sum = 0, count = 0;
    int minL = 255, maxL = 0;
    for (int y = y0; y < y1; y += 2) {
        const uint8_t* row = img.bgra.data() + static_cast<size_t>(y) * img.width * 4;
        for (int x = x0; x < x1; x += 2) {
            const int lum = bgrLumU8(row[x * 4 + 0], row[x * 4 + 1], row[x * 4 + 2]);
            sum += static_cast<uint64_t>(lum);
            minL = std::min(minL, lum);
            maxL = std::max(maxL, lum);
            ++count;
        }
    }
    if (count > 0) {
        st.avgLum = static_cast<double>(sum) / static_cast<double>(count);
        st.contrast = maxL - minL;
    }
    return st;
}

// Purely geometric, script-agnostic ink trimmer (<0.05ms): tightens an OCR or Accessibility/UIA
// bounding box strictly within `wordRect` to actual rendered glyph ink, trimming vertical line-height
// ascent/descent padding and empty horizontal margins. When `outEdgeClipped` is provided, sets it to
// true if `wordRect` has no ink or its left/right boundary bisects rendered ink (e.g. PDF.js CSS drift),
// signaling the caller to align the box geometrically using real OS OCR (`alignWordToOcrLines`).
inline RectI tightenWordRectToInk(const CapturedImage& img,
                                  const RectI& wordRect,
                                  int cursorX,
                                  int cursorY,
                                  bool* outEdgeClipped = nullptr) {
    if (outEdgeClipped) *outEdgeClipped = false;
    if (!img.valid() || wordRect.empty()) return wordRect;
    const double pxScale = std::max(1.0, static_cast<double>(img.pixelScale));
    const double dpiScale = std::max(1.0, static_cast<double>(img.dpi > 0 ? img.dpi : 96u) / 96.0);

    const int x0 = std::clamp(static_cast<int>(std::floor((wordRect.left - img.screenX) * pxScale)), 0, img.width - 1);
    const int y0 = std::clamp(static_cast<int>(std::floor((wordRect.top - img.screenY) * pxScale)), 0, img.height - 1);
    const int x1 = std::clamp(static_cast<int>(std::ceil((wordRect.right - img.screenX) * pxScale)), x0 + 1, img.width);
    const int y1 = std::clamp(static_cast<int>(std::ceil((wordRect.bottom - img.screenY) * pxScale)), y0 + 1, img.height);

    const int bw = x1 - x0;
    const int bh = y1 - y0;
    const int maxW = static_cast<int>(std::lround(1400.0 * dpiScale * pxScale));
    const int maxH = static_cast<int>(std::lround(260.0 * dpiScale * pxScale));
    if (bw < 6 || bh < 8 || bw > maxW || bh > maxH) return wordRect;

    const int rx0 = std::max(0, x0 - 1);
    const int ry0 = std::max(0, y0 - 1);
    const int rx1 = std::min(img.width - 1, x1);
    const int ry1 = std::min(img.height - 1, y1);

    // Sample background from top/bottom inter-line margins so horizontally drifted left/right edges
    // intersecting glyph ink never corrupt background estimation.
    std::vector<uint8_t> bgRs, bgGs, bgBs, bgLums;
    bgRs.reserve(96); bgGs.reserve(96); bgBs.reserve(96); bgLums.reserve(96);
    auto sampleBg = [&](int px, int py) {
        const size_t idx = (static_cast<size_t>(py) * img.width + px) * 4;
        uint8_t b = img.bgra[idx + 0], g = img.bgra[idx + 1], r = img.bgra[idx + 2];
        bgBs.push_back(b); bgGs.push_back(g); bgRs.push_back(r);
        bgLums.push_back(bgrLumU8(b, g, r));
    };
    const int sx = std::max(1, (rx1 - rx0) / 28);
    for (int x = rx0; x <= rx1; x += sx) { sampleBg(x, ry0); sampleBg(x, ry1); }
    if (bgLums.empty()) return wordRect;

    const int bgR = medianOfU8(bgRs);
    const int bgG = medianOfU8(bgGs);
    const int bgB = medianOfU8(bgBs);
    const int bgL = medianOfU8(bgLums);

    std::vector<uint8_t> bgDevs;
    bgDevs.reserve(bgLums.size());
    for (uint8_t l : bgLums) bgDevs.push_back(static_cast<uint8_t>(std::abs(static_cast<int>(l) - bgL)));
    if (medianOfU8(bgDevs) > 22) return wordRect;

    auto isInk = [&](int px, int py) -> bool {
        const size_t idx = (static_cast<size_t>(py) * img.width + px) * 4;
        int b = img.bgra[idx + 0], g = img.bgra[idx + 1], r = img.bgra[idx + 2];
        int l = bgrLumU8(static_cast<uint8_t>(b), static_cast<uint8_t>(g), static_cast<uint8_t>(r));
        int maxCh = std::max({ std::abs(r - bgR), std::abs(g - bgG), std::abs(b - bgB) });
        return std::abs(l - bgL) >= 24 || maxCh >= 32;
    };

    std::vector<int> rowCounts(static_cast<size_t>(bh), 0);
    std::vector<int> colCounts(static_cast<size_t>(bw), 0);
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            if (isInk(x, y)) {
                ++rowCounts[static_cast<size_t>(y - y0)];
                ++colCounts[static_cast<size_t>(x - x0)];
            }
        }
    }

    const int minRowInk = (bw >= 12) ? 2 : 1;
    const int minColInk = (bh >= 12) ? 2 : 1;
    int topPx = -1, botPx = -1, leftPx = -1, rightPx = -1;
    for (int r = 0; r < bh; ++r) {
        if (rowCounts[static_cast<size_t>(r)] >= minRowInk) {
            if (topPx < 0) topPx = y0 + r;
            botPx = y0 + r + 1;
        }
    }
    for (int c = 0; c < bw; ++c) {
        if (colCounts[static_cast<size_t>(c)] >= minColInk) {
            if (leftPx < 0) leftPx = x0 + c;
            rightPx = x0 + c + 1;
        }
    }
    if (topPx < 0 || leftPx < 0) {
        if (outEdgeClipped) *outEdgeClipped = true;
        return wordRect;
    }

    // Purely geometric boundary-clip check: did the left or right edge of `wordRect` bisect ink?
    if (outEdgeClipped) {
        auto anyInkInCols = [&](int cx0, int cx1) -> bool {
            cx0 = std::max(0, cx0);
            cx1 = std::min(img.width - 1, cx1);
            for (int y = topPx; y < botPx; ++y) {
                for (int x = cx0; x <= cx1; ++x) {
                    if (isInk(x, y)) return true;
                }
            }
            return false;
        };
        const bool leftBisects = (x0 > 0) &&
            anyInkInCols(x0, std::min(x1 - 1, x0 + 1)) &&
            anyInkInCols(x0 - 2, x0 - 1);
        const bool rightBisects = (x1 < img.width) &&
            anyInkInCols(std::max(x0, x1 - 2), x1 - 1) &&
            anyInkInCols(x1, x1 + 1);
        if (leftBisects || rightBisects) *outEdgeClipped = true;
    }

    const int inkW = rightPx - leftPx;
    const int inkH = botPx - topPx;
    if (inkW < std::max(4, bw / 4) || inkH < std::max(6, bh / 4)) {
        if (outEdgeClipped) *outEdgeClipped = true;
        return wordRect;
    }

    const int newL = std::max(wordRect.left,   img.screenX + static_cast<int>(std::floor(leftPx / pxScale)) - 1);
    const int newT = std::max(wordRect.top,    img.screenY + static_cast<int>(std::floor(topPx  / pxScale)) - 1);
    const int newR = std::min(wordRect.right,  img.screenX + static_cast<int>(std::ceil(rightPx / pxScale)) + 1);
    const int newB = std::min(wordRect.bottom, img.screenY + static_cast<int>(std::ceil(botPx   / pxScale)) + 1);
    if (newR <= newL + 3 || newB <= newT + 5) return wordRect;

    const int padX = static_cast<int>(std::lround(10.0 * dpiScale));
    const int padY = static_cast<int>(std::lround(8.0 * dpiScale));
    RectI tightened{ newL, newT, newR, newB };
    if (!tightened.contains(cursorX, cursorY, padX, padY)) {
        if (outEdgeClipped) *outEdgeClipped = true;
        return wordRect;
    }
    return tightened;
}

// Strict-weak-ordered two-stage reading-order sort (top-to-bottom rows, left-to-right within each row).
// Avoids non-transitive cyclic `(abs(cyA - cyB) <= tol ? leftA < leftB : cyA < cyB)` comparators.
inline std::vector<int> sortOcrLineIndicesByReadingOrder(const std::vector<OcrLineBox>& lines) {
    const int n = static_cast<int>(lines.size());
    std::vector<int> order(n);
    for (int i = 0; i < n; ++i) order[i] = i;
    if (n <= 1) return order;

    std::sort(order.begin(), order.end(), [&](int a, int b) {
        const RectI& ra = lines[a].screenRect;
        const RectI& rb = lines[b].screenRect;
        const int cyA = (ra.top + ra.bottom) / 2;
        const int cyB = (rb.top + rb.bottom) / 2;
        if (cyA != cyB) return cyA < cyB;
        if (ra.left != rb.left) return ra.left < rb.left;
        return a < b;
    });

    size_t rowStart = 0;
    while (rowStart < order.size()) {
        const RectI& anchorR = lines[order[rowStart]].screenRect;
        const int anchorCy = (anchorR.top + anchorR.bottom) / 2;
        const int anchorH = std::max(8, anchorR.height());
        size_t rowEnd = rowStart + 1;
        while (rowEnd < order.size()) {
            const RectI& curR = lines[order[rowEnd]].screenRect;
            const int curCy = (curR.top + curR.bottom) / 2;
            const int minH = std::min(anchorH, std::max(8, curR.height()));
            if ((curCy - anchorCy) > minH / 2) break;
            ++rowEnd;
        }
        if (rowEnd - rowStart > 1) {
            std::sort(order.begin() + static_cast<std::ptrdiff_t>(rowStart),
                      order.begin() + static_cast<std::ptrdiff_t>(rowEnd),
                      [&](int a, int b) {
                const RectI& ra = lines[a].screenRect;
                const RectI& rb = lines[b].screenRect;
                if (ra.left != rb.left) return ra.left < rb.left;
                const int cyA = (ra.top + ra.bottom) / 2;
                const int cyB = (rb.top + rb.bottom) / 2;
                if (cyA != cyB) return cyA < cyB;
                return a < b;
            });
        }
        rowStart = rowEnd;
    }
    return order;
}

inline void sortOcrLinesByReadingOrder(std::vector<OcrLineBox>& lines) {
    if (lines.size() <= 1) return;
    std::vector<int> order = sortOcrLineIndicesByReadingOrder(lines);
    std::vector<OcrLineBox> sorted;
    sorted.reserve(lines.size());
    for (int idx : order) sorted.push_back(std::move(lines[idx]));
    lines = std::move(sorted);
}

inline std::string joinOcrLinesToParagraphs(std::vector<OcrLineBox> lines) {
    if (lines.empty()) return {};
    sortOcrLinesByReadingOrder(lines);

    std::vector<int> heights;
    heights.reserve(lines.size());
    for (const auto& l : lines) heights.push_back(std::max(8, l.screenRect.height()));
    std::nth_element(heights.begin(), heights.begin() + static_cast<ptrdiff_t>(heights.size() / 2), heights.end());
    const int medH = std::max(10, heights[heights.size() / 2]);

    std::string out;
    int prevBottom = lines[0].screenRect.bottom;
    for (size_t i = 0; i < lines.size(); ++i) {
        std::string lt = trimAscii(lines[i].text);
        if (lt.empty()) continue;
        if (!out.empty()) {
            const int gap = lines[i].screenRect.top - prevBottom;
            if (gap > static_cast<int>(medH * 0.85f)) {
                out += "\n\n";
            } else if (out.back() == '-' && lt.size() > 1 &&
                       static_cast<unsigned char>(lt[0]) >= 'a' && static_cast<unsigned char>(lt[0]) <= 'z') {
                out.pop_back(); // Rejoin hyphenated line break
            } else {
                const bool unspacedJoin = isUnspacedDominantUtf8(lt) && isUnspacedDominantUtf8(out);
                if (!unspacedJoin) out.push_back(' ');
            }
        }
        out += lt;
        prevBottom = std::max(prevBottom, lines[i].screenRect.bottom);
    }
    return trimAscii(out);
}

struct SubTokenSpan {
    std::string text;
    size_t byteStart = 0, byteEnd = 0;
    double weightStart = 0.0, weightEnd = 0.0;
    TokenScript script = TokenScript::None;
    RectI estRect{};
};

struct BoxPickResult {
    bool found = false;
    bool substantiveNonPrioritized = false;
    std::string word;
    RectI wordRect{};
    TokenScript script = TokenScript::None;
    size_t byteStart = 0;
    size_t byteEnd = 0;
};

bool isClosingQuoteOrBracketCp(uint32_t cp, uint32_t* outMatchingOpen = nullptr);
size_t skipClosingQuotesAndBrackets(const std::string& s, size_t pos);
size_t sentenceTerminatorLen(const std::string& s, size_t idx);
void findSentenceSpanAroundTarget(const std::string& paragraph,
                                  size_t targetStart,
                                  size_t targetLen,
                                  size_t& outSentStart,
                                  size_t& outSentEnd);
bool clampParagraphSpanByVisualUnits(const std::string& paragraph,
                                     size_t targetStart,
                                     size_t targetLen,
                                     size_t& ioStart,
                                     size_t& ioEnd,
                                     size_t maxUnits,
                                     size_t leadUnits);

std::vector<SubTokenSpan> splitBoxSubTokens(const std::string& rawText,
                                            const RectI& boxRect,
                                            const WordExistsFn& isKnownWord);
BoxPickResult pickTokenInWordBox(const OcrWordBox& w, int cursorX,
                                 const ScriptPrefs& prefs, const WordExistsFn& isKnownWord);
bool isSuspectLatinHallucination(const std::string& word, const OcrLineBox& line,
                                 const WordExistsFn& isKnownWord);
bool isFuriganaAnnotationLine(const std::vector<OcrLineBox>& lines, int idx);
void coalesceSameRowLineFragments(const std::vector<OcrLineBox>& rawLines,
                                  int& ioBestLine, int& ioBestWord,
                                  std::vector<OcrLineBox>& outLines);
void extractParagraphAndSentence(const std::vector<OcrLineBox>& lines,
                                 int bestLine, int bestWord, int cjkSpanStart, int cjkSpanEnd,
                                 bool groupedCjk, size_t targetByteHintInStartBox,
                                 int cursorX, int cursorY,
                                 const WordExistsFn& isKnownWord, OcrHit& hit,
                                 const RectI& ocrBounds = {});

} // namespace hoverdict::ocr_detail
