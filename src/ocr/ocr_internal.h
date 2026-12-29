#pragma once

#include "ocr/sentence_extractor.h"
#include "common/utf8.h"

#include <algorithm>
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
                                 const WordExistsFn& isKnownWord, OcrHit& hit);

} // namespace hoverdict::ocr_detail
