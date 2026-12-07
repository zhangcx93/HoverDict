#include "ocr/sentence_extractor.h"
#include "common/i18n.h"
#include "common/utf8.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <set>

namespace hoverdict {

namespace {

bool isAsciiLetter(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

bool isAsciiUpper(char c) {
    return c >= 'A' && c <= 'Z';
}

bool isAsciiLower(char c) {
    return c >= 'a' && c <= 'z';
}

bool isAsciiDigit(char c) {
    return c >= '0' && c <= '9';
}

uint32_t firstCodepoint(const std::string& s) {
    size_t pos = 0;
    return decodeUtf8Codepoint(s, pos);
}

uint32_t lastCodepoint(const std::string& s) {
    if (s.empty()) return 0;
    size_t pos = s.size() - 1;
    while (pos > 0 && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80) {
        --pos;
    }
    return decodeUtf8Codepoint(s, pos);
}

bool isCjkOrFullwidthPunct(uint32_t cp) {
    return (cp >= 0x3000 && cp <= 0x303F) ||
           (cp >= 0xFF00 && cp <= 0xFFEF);
}

bool isMathOperatorOrNotationCp(uint32_t cp) {
    return (cp >= 0x2190 && cp <= 0x22FF) || // Arrows & mathematical operators (∑, ∫, ≤, ≥, ∈, ∇, ∞, →, …)
           (cp >= 0x2100 && cp <= 0x214F) || // Letterlike symbols (ℝ, ℂ, ℕ, ℤ, ℓ)
           (cp >= 0x2070 && cp <= 0x209F) || // Superscripts & subscripts
           (cp >= 0x27C0 && cp <= 0x27EF) || // Misc math symbols A
           (cp >= 0x2980 && cp <= 0x2AFF) || // Misc math symbols B / supplemental
           cp == 0x00B1 || cp == 0x00B2 || cp == 0x00B3 || cp == 0x00B9 ||
           cp == 0x00D7 || cp == 0x00F7 || cp == 0x00AC || cp == 0x00B7;
}

bool isNonAsciiMiscSymbol(uint32_t cp) {
    if (isMathOperatorOrNotationCp(cp)) return false;
    return (cp >= 0x00A1 && cp <= 0x00BF) ||
           (cp >= 0x2300 && cp <= 0x27BF);
}

bool isRareMojibakeDiacritic(uint32_t cp) {
    // Glyphs frequently hallucinated by en-US OCR when misreading CJK strokes
    switch (cp) {
        case 0x00C5: case 0x00E5: // Å å
        case 0x00C6: case 0x00E6: // Æ æ
        case 0x00D8: case 0x00F8: // Ø ø
        case 0x00DF:              // ß
        case 0x00D0: case 0x00F0: // Ð ð
        case 0x00DE: case 0x00FE: // Þ þ
            return true;
        default:
            return false;
    }
}

bool isOuterWrapperCodepoint(uint32_t cp) {
    if (cp <= 0x20) return true;
    switch (cp) {
        case '.': case ',': case ';': case ':': case '!': case '?':
        case '"': case '\'': case '(': case ')': case '[': case ']':
        case '-': case 0x00AD:
        case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014:
        case 0x2018: case 0x2019: case 0x201C: case 0x201D:
        case 0x00AB: case 0x00BB: // « »
            return true;
        default:
            return isCjkOrFullwidthPunct(cp);
    }
}

bool isWeirdAsciiSymbol(uint32_t cp) {
    switch (cp) {
        case '+': case '=': case '{': case '}': case '|': case '\\':
        case '~': case '^': case '*': case '%': case '$': case '#':
        case '<': case '>':
            return true;
        default:
            return false;
    }
}

bool isCodeOrMathDelimiterCp(uint32_t cp) {
    if (cp <= 0x20) return true;
    if (cp < 0x80) {
        switch (cp) {
            case '_': case '.': case ',': case ';': case ':': case '!': case '?':
            case '"': case '`': case '(': case ')': case '[': case ']': case '{': case '}':
            case '<': case '>': case '/': case '\\': case '=': case '+': case '*':
            case '&': case '|': case '^': case '~': case '$': case '#': case '@': case '%':
                return true;
            default:
                return false;
        }
    }
    return isCjkOrFullwidthPunct(cp) || isMathOperatorOrNotationCp(cp) || isNonAsciiMiscSymbol(cp) ||
           cp == 0x060C || cp == 0x061B || cp == 0x061F || // Arabic ، ؛ ؟
           cp == 0x2014 || cp == 0x2018 || cp == 0x2019 || cp == 0x201C || cp == 0x201D ||
           cp == 0x00AB || cp == 0x00BB;
}

bool isMathOperatorToken(const std::string& tok) {
    if (tok.empty()) return false;
    if (tok.size() == 1) {
        char c = tok[0];
        return c == '+' || c == '-' || c == '=' || c == '*' || c == '/' ||
               c == '<' || c == '>' || c == '|' || c == '^' || c == '~';
    }
    if (tok == "<=" || tok == ">=" || tok == "==" || tok == "!=" || tok == "->" || tok == "::") {
        return true;
    }
    size_t pos = 0;
    uint32_t cp = decodeUtf8Codepoint(tok, pos);
    return pos == tok.size() && (isMathOperatorOrNotationCp(cp) || isGreekCp(cp));
}

enum class TokenScript : uint8_t {
    None = 0,
    Latin,
    Cjk,
    Kana,
    Hangul,
    Cyrillic,
    Arabic,
    Greek
};

TokenScript scriptOfCodepoint(uint32_t cp) {
    if (isLatinLetterCp(cp)) return TokenScript::Latin;
    if (isCjkIdeographCp(cp)) return TokenScript::Cjk;
    if (isKanaCp(cp)) return TokenScript::Kana;
    if (isHangulCp(cp)) return TokenScript::Hangul;
    if (isCyrillicCp(cp)) return TokenScript::Cyrillic;
    if (isArabicCp(cp)) return TokenScript::Arabic;
    if (isGreekCp(cp)) return TokenScript::Greek;
    return TokenScript::None;
}

TokenScript dominantScriptOfToken(const std::string& tok) {
    int counts[8]{};
    size_t pos = 0;
    while (pos < tok.size()) {
        uint32_t cp = decodeUtf8Codepoint(tok, pos);
        TokenScript sc = scriptOfCodepoint(cp);
        if (sc != TokenScript::None) counts[static_cast<int>(sc)]++;
    }
    int bestIdx = 0;
    int bestCnt = 0;
    for (int i = 1; i < 8; ++i) {
        if (counts[i] > bestCnt) {
            bestCnt = counts[i];
            bestIdx = i;
        }
    }
    return static_cast<TokenScript>(bestIdx);
}

struct ScriptPrefs {
    bool any = false;
    bool latin = false;
    bool cjk = false;
    bool kana = false;
    bool hangul = false;
    bool cyrillic = false;
    bool arabic = false;

    static ScriptPrefs fromOptions(const OcrPickupOptions& opts) {
        ScriptPrefs p;
        if (opts.sourceLanguages.empty()) {
            p.any = true;
            return p;
        }
        for (const auto& raw : opts.sourceLanguages) {
            std::string code = normalizeSourceLanguageCode(raw);
            if (code == "en" || code == "tr" || code == "es" || code == "fr" ||
                code == "de" || code == "pt" || code == "it") {
                p.latin = true;
            } else if (code == "zh") {
                p.cjk = true;
            } else if (code == "ja") {
                p.cjk = true;
                p.kana = true;
            } else if (code == "ko") {
                p.hangul = true;
            } else if (code == "ru") {
                p.cyrillic = true;
            } else if (code == "ar") {
                p.arabic = true;
            }
        }
        if (!p.latin && !p.cjk && !p.kana && !p.hangul && !p.cyrillic && !p.arabic) {
            p.latin = true;
        }
        return p;
    }

    bool accepts(TokenScript sc) const {
        if (sc == TokenScript::None || sc == TokenScript::Greek) return false;
        if (any) return true;
        switch (sc) {
            case TokenScript::Latin:    return latin;
            case TokenScript::Cjk:      return cjk;
            case TokenScript::Kana:     return kana;
            case TokenScript::Hangul:   return hangul;
            case TokenScript::Cyrillic: return cyrillic;
            case TokenScript::Arabic:   return arabic;
            default:                    return false;
        }
    }
};

std::string normalizeQuotesAndHyphens(const std::string& rawToken) {
    std::string norm;
    norm.reserve(rawToken.size());
    for (size_t i = 0; i < rawToken.size(); ) {
        unsigned char c = static_cast<unsigned char>(rawToken[i]);
        if (c == 0xE2 && i + 2 < rawToken.size() &&
            static_cast<unsigned char>(rawToken[i + 1]) == 0x80 &&
            (static_cast<unsigned char>(rawToken[i + 2]) == 0x98 ||
             static_cast<unsigned char>(rawToken[i + 2]) == 0x99)) {
            norm.push_back('\'');
            i += 3;
        } else if (c == 0xC2 && i + 1 < rawToken.size() &&
                   static_cast<unsigned char>(rawToken[i + 1]) == 0xAD) {
            i += 2; // Strip U+00AD soft hyphen
        } else if (c == 0xE2 && i + 2 < rawToken.size() &&
                   static_cast<unsigned char>(rawToken[i + 1]) == 0x80 &&
                   (static_cast<unsigned char>(rawToken[i + 2]) == 0x90 ||
                    static_cast<unsigned char>(rawToken[i + 2]) == 0x91 ||
                    static_cast<unsigned char>(rawToken[i + 2]) == 0x93 ||
                    static_cast<unsigned char>(rawToken[i + 2]) == 0x94)) {
            norm.push_back('-');
            i += 3;
        } else {
            norm.push_back(rawToken[i]);
            ++i;
        }
    }
    return norm;
}

bool isSubstantiveNonLookupToken(const std::string& rawToken) {
    size_t pos = 0;
    while (pos < rawToken.size()) {
        uint32_t cp = decodeUtf8Codepoint(rawToken, pos);
        if (isUnicodeLetterCp(cp) || isNonAsciiMiscSymbol(cp) || isMathOperatorOrNotationCp(cp)) {
            return true;
        }
        if (cp < 0x80 && isAsciiDigit(static_cast<char>(cp))) {
            return true;
        }
    }
    return false;
}

bool isPureLatinWordToken(const std::string& tok) {
    if (tok.empty()) return false;
    bool hasLetter = false;
    size_t pos = 0;
    while (pos < tok.size()) {
        uint32_t cp = decodeUtf8Codepoint(tok, pos);
        if (isLatinLetterCp(cp)) {
            hasLetter = true;
        } else if (cp != '\'' && cp != '-') {
            return false;
        }
    }
    return hasLetter;
}

bool isPureCjkToken(const std::string& tok) {
    if (tok.empty()) return false;
    bool hasCjk = false;
    size_t pos = 0;
    while (pos < tok.size()) {
        uint32_t cp = decodeUtf8Codepoint(tok, pos);
        if (isCjkIdeographCp(cp)) hasCjk = true;
        else return false;
    }
    return hasCjk;
}

size_t countUtf8Codepoints(const std::string& s) {
    size_t cnt = 0;
    size_t pos = 0;
    while (pos < s.size()) {
        decodeUtf8Codepoint(s, pos);
        ++cnt;
    }
    return cnt;
}

size_t trailingLineBreakHyphenLen(const std::string& s) {
    if (s.empty()) return 0;
    if (s.back() == '-') return 1;
    if (s.size() >= 2 &&
        static_cast<unsigned char>(s[s.size() - 2]) == 0xC2 &&
        static_cast<unsigned char>(s[s.size() - 1]) == 0xAD) {
        return 2; // U+00AD soft hyphen
    }
    if (s.size() >= 3 &&
        static_cast<unsigned char>(s[s.size() - 3]) == 0xE2 &&
        static_cast<unsigned char>(s[s.size() - 2]) == 0x80) {
        unsigned char b2 = static_cast<unsigned char>(s[s.size() - 1]);
        if (b2 == 0x90 || b2 == 0x91 || b2 == 0x93) {
            return 3; // U+2010, U+2011, U+2013
        }
    }
    return 0;
}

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

bool isAbbreviationEndingAt(const std::string& s, size_t dotPos) {
    if (dotPos == 0 || dotPos >= s.size() || s[dotPos] != '.') return false;

    if (dotPos + 1 < s.size() &&
        std::isdigit(static_cast<unsigned char>(s[dotPos - 1])) &&
        std::isdigit(static_cast<unsigned char>(s[dotPos + 1]))) {
        return true;
    }

    if ((dotPos + 1 < s.size() && s[dotPos + 1] == '.') ||
        (dotPos >= 1 && s[dotPos - 1] == '.')) {
        return true;
    }

    size_t start = dotPos;
    while (start > 0 && (isAsciiLetter(s[start - 1]) || s[start - 1] == '.')) {
        --start;
    }
    std::string tok = toLowerAscii(s.substr(start, dotPos - start));
    if (tok.empty()) return false;

    if (tok.size() == 1 && isAsciiLetter(tok[0])) return true;
    if (tok.find('.') != std::string::npos) return true;

    static const std::set<std::string> kAbbrevs = {
        "mr", "mrs", "ms", "dr", "prof", "sr", "jr", "st", "vs", "etc",
        "fig", "no", "vol", "pp", "al", "inc", "ltd", "corp", "co",
        "jan", "feb", "mar", "apr", "jun", "jul", "aug", "sep", "sept", "oct", "nov", "dec",
        "approx", "est", "dept", "govt", "min", "max", "sec", "tel", "ext", "eg", "ie",
        "vb", "vd", "bkz", "yy" // Turkish abbreviations (vb., vd., bkz., yy.)
    };
    return kAbbrevs.count(tok) > 0;
}

size_t sentenceTerminatorLen(const std::string& s, size_t idx) {
    if (idx >= s.size()) return 0;
    unsigned char b0 = static_cast<unsigned char>(s[idx]);
    // CJK fullwidth terminators: 。(E3 80 82), ！(EF BC 81), ？(EF BC 9F)
    if (b0 == 0xE3 && idx + 2 < s.size() &&
        static_cast<unsigned char>(s[idx + 1]) == 0x80 &&
        static_cast<unsigned char>(s[idx + 2]) == 0x82) {
        return 3;
    }
    if (b0 == 0xEF && idx + 2 < s.size() &&
        static_cast<unsigned char>(s[idx + 1]) == 0xBC) {
        unsigned char b2 = static_cast<unsigned char>(s[idx + 2]);
        if (b2 == 0x81 || b2 == 0x9F) return 3;
    }
    // Arabic question mark ؟ (D8 9F)
    if (b0 == 0xD8 && idx + 1 < s.size() && static_cast<unsigned char>(s[idx + 1]) == 0x9F) {
        return 2;
    }

    char c = s[idx];
    if (c == '!' || c == '?') {
        if (idx + 1 >= s.size()) return 1;
        unsigned char next = static_cast<unsigned char>(s[idx + 1]);
        if (next == ' ' || next == '"' || next == '\'' || next == ')' || next == ']' || next >= 0x80) {
            return 1;
        }
        return 0;
    }
    if (c == '.') {
        if (isAbbreviationEndingAt(s, idx)) return 0;
        if (idx + 1 < s.size()) {
            unsigned char next = static_cast<unsigned char>(s[idx + 1]);
            if (next != ' ' && next != '"' && next != '\'' && next != ')' &&
                next != ']' && next != '\n' && next < 0x80) {
                return 0; // e.g. "example.com" or "dictMgr.lookup"
            }
        }
        return 1;
    }
    return 0;
}

double pointToRectDistSq(int px, int py, const RectI& r) {
    int dx = 0;
    if (px < r.left) dx = r.left - px;
    else if (px > r.right) dx = px - r.right;
    int dy = 0;
    if (py < r.top) dy = r.top - py;
    else if (py > r.bottom) dy = py - r.bottom;
    return static_cast<double>(dx) * dx + static_cast<double>(dy) * dy;
}

bool linesHorizontallyCompatible(const RectI& a, const RectI& b, int avgLineH) {
    int overlapL = std::max(a.left, b.left);
    int overlapR = std::min(a.right, b.right);
    if (overlapR > overlapL) {
        int overlap = overlapR - overlapL;
        int minW = std::max(1, std::min(a.width(), b.width()));
        if (overlap >= minW * 0.25) return true;
        if (std::abs(a.left - b.left) <= avgLineH * 3) return true;
    }
    int centerA = (a.left + a.right) / 2;
    int centerB = (b.left + b.right) / 2;
    if (std::abs(centerA - centerB) <= std::max(a.width(), b.width()) / 2 + avgLineH) {
        return true;
    }
    return false;
}

bool shouldInsertSpaceBetween(const std::string& prevText,
                              const std::string& nextText,
                              bool sameLine,
                              const RectI* prevRect,
                              const RectI* nextRect,
                              int lineH) {
    if (prevText.empty() || nextText.empty()) return false;
    uint32_t prevCp = lastCodepoint(prevText);
    uint32_t nextCp = firstCodepoint(nextText);

    bool prevCjk = isCjkIdeographCp(prevCp) || isKanaCp(prevCp) || isHangulCp(prevCp);
    bool nextCjk = isCjkIdeographCp(nextCp) || isKanaCp(nextCp) || isHangulCp(nextCp);
    bool prevCjkPunct = isCjkOrFullwidthPunct(prevCp);
    bool nextCjkPunct = isCjkOrFullwidthPunct(nextCp);

    if ((prevCjk || prevCjkPunct) && (nextCjk || nextCjkPunct)) return false;
    if (prevCjkPunct || nextCjkPunct) return false;

    if (prevCjk != nextCjk) {
        if (sameLine && prevRect && nextRect) {
            int gap = nextRect->left - prevRect->right;
            return gap >= std::max(4, static_cast<int>(std::round(lineH * 0.26)));
        }
        return false;
    }
    return true;
}

std::string normalizeJoinedTokenForDisplay(const std::string& prevText,
                                           const std::string& tok,
                                           const std::string* nextText) {
    if (tok == "\xEF\xBC\x8E" && !prevText.empty() && nextText && !nextText->empty() &&
        isAsciiDigit(prevText.back()) && isAsciiDigit(nextText->front())) {
        return ".";
    }
    return tok;
}

// Visual display weight of a UTF-8 codepoint for proportional sub-token bounding-box estimation
double visualWeightOfCp(uint32_t cp) {
    if (isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp) || isCjkOrFullwidthPunct(cp)) return 2.0;
    if (cp == 'i' || cp == 'l' || cp == 'I' || cp == '.' || cp == ',' || cp == ':' ||
        cp == ';' || cp == '\'' || cp == '!' || cp == '|') return 0.55;
    if (cp == 'm' || cp == 'w' || cp == 'M' || cp == 'W') return 1.35;
    return 1.0;
}

struct SubTokenSpan {
    std::string text;      // Cleaned sub-token text
    size_t byteStart = 0;  // Start in normalized box string
    size_t byteEnd = 0;
    double weightStart = 0.0;
    double weightEnd = 0.0;
    TokenScript script = TokenScript::None;
    RectI estRect{};
};

// Splits a single OCR word box (e.g. "compute_gradient(loss)", "Astra建模", "f(x)=convex(x)",
// "isResilientNode", "std::vector<int>") into clean sub-tokens with estimated screen X rects.
std::vector<SubTokenSpan> splitBoxSubTokens(const std::string& rawText,
                                            const RectI& boxRect,
                                            const WordExistsFn& isKnownWord) {
    std::vector<SubTokenSpan> result;
    if (rawText.empty() || looksLikeMojibakeToken(rawText)) return result;

    std::string norm = normalizeQuotesAndHyphens(rawText);
    if (norm.empty()) return result;

    struct CpEntry {
        uint32_t cp = 0;
        size_t byteStart = 0;
        size_t byteEnd = 0;
        double wStart = 0.0;
        double wEnd = 0.0;
    };
    std::vector<CpEntry> cps;
    cps.reserve(norm.size());
    double totalW = 0.0;
    for (size_t pos = 0; pos < norm.size(); ) {
        size_t b0 = pos;
        uint32_t cp = decodeUtf8Codepoint(norm, pos);
        double w = visualWeightOfCp(cp);
        cps.push_back({ cp, b0, pos, totalW, totalW + w });
        totalW += w;
    }
    if (cps.empty() || totalW <= 0.0) return result;

    // Check if the entire token had digit/weird symbols for single-letter rejection (e.g. "E7,", "3D", "v2")
    bool boxHasDigitOrWeird = false;
    for (const auto& e : cps) {
        if ((e.cp < 0x80 && isAsciiDigit(static_cast<char>(e.cp))) ||
            isWeirdAsciiSymbol(e.cp) || e.cp == '/') {
            boxHasDigitOrWeird = true;
            break;
        }
    }

    auto makeRect = [&](double w0, double w1) -> RectI {
        if (boxRect.empty()) return boxRect;
        int bw = boxRect.width();
        int l = boxRect.left + static_cast<int>(std::floor((w0 / totalW) * bw));
        int r = boxRect.left + static_cast<int>(std::ceil((w1 / totalW) * bw));
        r = std::max(l + 1, std::min(boxRect.right, r));
        l = std::max(boxRect.left, std::min(r - 1, l));
        return { l, boxRect.top, r, boxRect.bottom };
    };

    auto emitLatinRun = [&](size_t sIdx, size_t eIdx) {
        // Trim leading/trailing '-' or '\''
        while (sIdx < eIdx && (cps[sIdx].cp == '-' || cps[sIdx].cp == '\'')) ++sIdx;
        while (eIdx > sIdx && (cps[eIdx - 1].cp == '-' || cps[eIdx - 1].cp == '\'')) --eIdx;
        if (sIdx >= eIdx) return;

        // Strip English trailing possessive 's
        if (eIdx - sIdx > 2 && cps[eIdx - 2].cp == '\'' &&
            (cps[eIdx - 1].cp == 's' || cps[eIdx - 1].cp == 'S')) {
            eIdx -= 2;
        }
        if (sIdx >= eIdx) return;

        std::string seg = norm.substr(cps[sIdx].byteStart, cps[eIdx - 1].byteEnd - cps[sIdx].byteStart);
        // Reject single-letter fragments glued to digits or weird symbols (e.g. "3D", "v2", "E7,", "x^2", "f(x)")
        // unless genuinely standalone ("a", "I", "X")
        if (eIdx - sIdx == 1 && (boxHasDigitOrWeird || cps.size() > 2)) {
            uint32_t c0 = cps[sIdx].cp;
            bool isStandaloneArticle = (cps.size() == 1 && (c0 == 'a' || c0 == 'A' || c0 == 'I'));
            if (!isStandaloneArticle) return;
        }

        // Split multi-segment hyphenated scientific/code chains (3+ segments containing uppercase letters,
        // e.g. "Syn-Flex-NES-jRGECO1a") into individual hoverable sub-tokens while keeping normal 2-part
        // compounds ("well-known", "task-outcome", "Cre-dependent", "CI-CD", "NON-LINEAR") and lowercase
        // prose chains ("state-of-the-art") intact!
        int hyphenCount = 0;
        bool runHasUpper = false;
        for (size_t k = sIdx; k < eIdx; ++k) {
            if (cps[k].cp == '-') ++hyphenCount;
            else if (cps[k].cp < 0x80 && isAsciiUpper(static_cast<char>(cps[k].cp))) runHasUpper = true;
        }
        if (hyphenCount >= 2 && runHasUpper && (!isKnownWord || !isKnownWord(seg))) {
            size_t partStart = sIdx;
            for (size_t k = sIdx; k <= eIdx; ++k) {
                if (k == eIdx || cps[k].cp == '-') {
                    if (k > partStart) {
                        size_t pS = partStart;
                        size_t pE = k;
                        while (pS < pE && cps[pS].cp == '\'') ++pS;
                        while (pE > pS && cps[pE - 1].cp == '\'') --pE;
                        if (pE - pS >= 2) {
                            std::string part = norm.substr(cps[pS].byteStart,
                                                           cps[pE - 1].byteEnd - cps[pS].byteStart);
                            SubTokenSpan st;
                            st.text = std::move(part);
                            st.byteStart = cps[pS].byteStart;
                            st.byteEnd = cps[pE - 1].byteEnd;
                            st.weightStart = cps[pS].wStart;
                            st.weightEnd = cps[pE - 1].wEnd;
                            st.script = TokenScript::Latin;
                            st.estRect = makeRect(st.weightStart, st.weightEnd);
                            result.push_back(std::move(st));
                        }
                    }
                    partStart = k + 1;
                }
            }
            return;
        }

        // Split lowercase-starting camelCase identifiers (e.g. "computeGradient", "isResilientNode")
        // when the full identifier is not in the dictionary, while keeping PascalCase brands ("PyTorch",
        // "AlphaFold", "DeepSeek", "ChatGPT") and single-letter scientific/product prefixes ("iGluSnFR3",
        // "mCherry", "eGFP", "pAAV9", "hSyn", "jRGECO1a", "mRNA", "iPhone") intact!
        bool startsLower = (cps[sIdx].cp < 0x80 && isAsciiLower(static_cast<char>(cps[sIdx].cp)));
        bool hasCamelSplit = false;
        if (startsLower && (eIdx - sIdx) >= 5 && (!isKnownWord || !isKnownWord(seg))) {
            size_t firstLowerLen = 0;
            while (sIdx + firstLowerLen < eIdx &&
                   cps[sIdx + firstLowerLen].cp < 0x80 &&
                   isAsciiLower(static_cast<char>(cps[sIdx + firstLowerLen].cp))) {
                ++firstLowerLen;
            }
            if (firstLowerLen >= 2) {
                for (size_t k = sIdx + firstLowerLen; k < eIdx; ++k) {
                    if (cps[k].cp < 0x80 && isAsciiUpper(static_cast<char>(cps[k].cp)) &&
                        cps[k - 1].cp < 0x80 && isAsciiLower(static_cast<char>(cps[k - 1].cp))) {
                        hasCamelSplit = true;
                        break;
                    }
                }
            }
        }

        if (hasCamelSplit) {
            size_t partStart = sIdx;
            for (size_t k = sIdx + 1; k <= eIdx; ++k) {
                bool splitHere = (k == eIdx) ||
                    (cps[k].cp < 0x80 && isAsciiUpper(static_cast<char>(cps[k].cp)) &&
                     cps[k - 1].cp < 0x80 && isAsciiLower(static_cast<char>(cps[k - 1].cp)));
                if (splitHere) {
                    if (k - partStart >= 2) {
                        std::string part = norm.substr(cps[partStart].byteStart,
                                                       cps[k - 1].byteEnd - cps[partStart].byteStart);
                        SubTokenSpan st;
                        st.text = std::move(part);
                        st.byteStart = cps[partStart].byteStart;
                        st.byteEnd = cps[k - 1].byteEnd;
                        st.weightStart = cps[partStart].wStart;
                        st.weightEnd = cps[k - 1].wEnd;
                        st.script = TokenScript::Latin;
                        st.estRect = makeRect(st.weightStart, st.weightEnd);
                        result.push_back(std::move(st));
                    }
                    partStart = k;
                }
            }
            return;
        }

        SubTokenSpan st;
        st.text = std::move(seg);
        st.byteStart = cps[sIdx].byteStart;
        st.byteEnd = cps[eIdx - 1].byteEnd;
        st.weightStart = cps[sIdx].wStart;
        st.weightEnd = cps[eIdx - 1].wEnd;
        st.script = TokenScript::Latin;
        st.estRect = makeRect(st.weightStart, st.weightEnd);
        result.push_back(std::move(st));
    };

    size_t i = 0;
    while (i < cps.size()) {
        uint32_t cp = cps[i].cp;
        TokenScript sc = scriptOfCodepoint(cp);
        if (sc == TokenScript::None) {
            ++i;
            continue;
        }
        if (sc == TokenScript::Latin) {
            size_t start = i;
            ++i;
            while (i < cps.size()) {
                uint32_t c = cps[i].cp;
                if (isLatinLetterCp(c) || c == '\'' || c == '-') {
                    ++i;
                } else {
                    break;
                }
            }
            // If immediately followed by digits inside an identifier (e.g. "iGluSnFR3", "jRGECO1a",
            // "GCaMP6s", "pAAV9", "AlphaFold3"), handle attached version/isoform suffixes vs short stubs:
            if (i < cps.size() && cps[i].cp < 0x80 && isAsciiDigit(static_cast<char>(cps[i].cp))) {
                size_t letterLen = i - start;
                if (letterLen < 3) {
                    while (i < cps.size() && cps[i].cp < 0x80 && isAsciiDigit(static_cast<char>(cps[i].cp))) ++i;
                    continue;
                }
                // Preserve attached short alphanumeric version/isoform suffix (1-2 digits + optional 1-2 lowercase
                // variant letters, e.g. "iGluSnFR3", "jRGECO1a", "GCaMP6s", "pAAV9", "AlphaFold3") on mixed-case
                // or uppercase scientific/technical identifiers, while keeping hyphen-separated ("UTF-8" -> "UTF")
                // and ordinary dictionary words with footnote superscripts ("analyses2", "Mice1") clean.
                bool endsWithSep = (cps[i - 1].cp == '-' || cps[i - 1].cp == '\'');
                int upperCount = 0;
                bool hasNonInitialUpper = false;
                for (size_t k = start; k < i; ++k) {
                    if (cps[k].cp < 0x80 && isAsciiUpper(static_cast<char>(cps[k].cp))) {
                        ++upperCount;
                        if (k > start) hasNonInitialUpper = true;
                    }
                }
                bool keepVersionSuffix = false;
                if (!endsWithSep && upperCount >= 1) {
                    if (upperCount >= 2 || hasNonInitialUpper) {
                        keepVersionSuffix = true;
                    } else {
                        std::string baseRun = norm.substr(cps[start].byteStart,
                                                          cps[i - 1].byteEnd - cps[start].byteStart);
                        if (!isKnownWord || !isKnownWord(baseRun)) {
                            keepVersionSuffix = true;
                        }
                    }
                }
                if (keepVersionSuffix) {
                    size_t dStart = i;
                    size_t dEnd = dStart;
                    while (dEnd < cps.size() && cps[dEnd].cp < 0x80 && isAsciiDigit(static_cast<char>(cps[dEnd].cp))) {
                        ++dEnd;
                    }
                    size_t digitCount = dEnd - dStart;
                    if (digitCount >= 1 && digitCount <= 2) {
                        size_t vEnd = dEnd;
                        while (vEnd < cps.size() && cps[vEnd].cp < 0x80 && isAsciiLower(static_cast<char>(cps[vEnd].cp))) {
                            ++vEnd;
                        }
                        size_t variantLowerCount = vEnd - dEnd;
                        bool endsCleanly = (vEnd == cps.size()) ||
                            (!isLatinLetterCp(cps[vEnd].cp) &&
                             !(cps[vEnd].cp < 0x80 && isAsciiDigit(static_cast<char>(cps[vEnd].cp))));
                        if (variantLowerCount <= 2 && endsCleanly) {
                            i = vEnd;
                        }
                    }
                }
            }
            emitLatinRun(start, i);
        } else {
            // Non-Latin script run (CJK, Kana, Hangul, Cyrillic, Arabic, Greek)
            size_t start = i;
            ++i;
            while (i < cps.size()) {
                TokenScript nsc = scriptOfCodepoint(cps[i].cp);
                bool compat = (nsc == sc) ||
                              ((sc == TokenScript::Cjk || sc == TokenScript::Kana) &&
                               (nsc == TokenScript::Cjk || nsc == TokenScript::Kana));
                if (!compat) break;
                ++i;
            }
            SubTokenSpan st;
            st.text = norm.substr(cps[start].byteStart, cps[i - 1].byteEnd - cps[start].byteStart);
            st.byteStart = cps[start].byteStart;
            st.byteEnd = cps[i - 1].byteEnd;
            st.weightStart = cps[start].wStart;
            st.weightEnd = cps[i - 1].wEnd;
            st.script = sc;
            st.estRect = makeRect(st.weightStart, st.weightEnd);
            result.push_back(std::move(st));
        }
    }

    return result;
}

struct BoxPickResult {
    bool found = false;
    bool substantiveNonPrioritized = false;
    std::string word;
    RectI wordRect{};
    TokenScript script = TokenScript::None;
};

BoxPickResult pickTokenInWordBox(const OcrWordBox& w,
                                 int cursorX,
                                 const ScriptPrefs& prefs,
                                 const WordExistsFn& isKnownWord) {
    BoxPickResult out;
    auto subs = splitBoxSubTokens(w.text, w.screenRect, isKnownWord);
    if (subs.empty()) {
        if (isSubstantiveNonLookupToken(w.text)) {
            out.substantiveNonPrioritized = true;
        }
        return out;
    }

    if (subs.size() == 1) {
        const auto& s = subs[0];
        if (prefs.accepts(s.script)) {
            out.found = true;
            out.word = s.text;
            out.wordRect = w.screenRect; // Whole box for single-token word
            out.script = s.script;
        } else {
            out.substantiveNonPrioritized = true;
        }
        return out;
    }

    // Multiple sub-tokens inside one OCR box (e.g. "compute_gradient", "Astra建模", "f(x)=convex(x)"):
    // Pick the sub-token directly under cursorX (or nearest horizontal sub-token inside the box).
    int bestIdx = -1;
    int bestDx = std::numeric_limits<int>::max();
    for (int i = 0; i < static_cast<int>(subs.size()); ++i) {
        const RectI& r = subs[i].estRect;
        int dx = 0;
        if (cursorX < r.left) dx = r.left - cursorX;
        else if (cursorX > r.right) dx = cursorX - r.right;
        if (dx < bestDx) {
            bestDx = dx;
            bestIdx = i;
        }
    }
    if (bestIdx < 0) return out;

    const auto& chosen = subs[bestIdx];
    if (prefs.accepts(chosen.script)) {
        out.found = true;
        out.word = chosen.text;
        out.wordRect = chosen.estRect;
        out.script = chosen.script;
    } else {
        out.substantiveNonPrioritized = true;
    }
    return out;
}

} // namespace

bool looksLikeMojibakeToken(const std::string& rawToken) {
    if (rawToken.empty()) return false;

    std::vector<uint32_t> cps;
    cps.reserve(rawToken.size());
    size_t pos = 0;
    while (pos < rawToken.size()) {
        cps.push_back(decodeUtf8Codepoint(rawToken, pos));
    }

    size_t l = 0;
    size_t r = cps.size();
    while (l < r && isOuterWrapperCodepoint(cps[l])) ++l;
    while (r > l && isOuterWrapperCodepoint(cps[r - 1])) --r;
    if (l >= r) return false;

    if (r - l >= 2 && cps[l] == '{' && cps[r - 1] == '}') {
        ++l;
        --r;
    }
    if (l >= r) return false;

    // Pure math/LaTeX command like "\frac", "\alpha", "\partial"
    if (cps[l] == '\\' && r - l >= 2) {
        bool allAscii = true;
        for (size_t i = l + 1; i < r; ++i) {
            if (!isAsciiLetterCp(cps[i]) && cps[i] != '{' && cps[i] != '}' &&
                cps[i] != '\\' && cps[i] != '_' && cps[i] != '^') {
                allAscii = false;
                break;
            }
        }
        if (allAscii) return false;
    }

    int asciiLetters = 0;
    int asciiUpperCount = 0;
    int asciiLowerCount = 0;
    int upperRuns = 0;
    bool inUpperRun = false;
    int digits = 0;
    bool hasInteriorDigit = false;
    bool hasUpperAfterInteriorDigit = false;
    bool hasHyphenOrUnderscore = false;
    bool startsLower = false;
    int lettersAfterLastDigit = 0;
    int latinAccented = 0;
    int rareAccented = 0;
    int nonAsciiMiscSymbols = 0;
    int weirdInternalSymbols = 0;
    int internalPunct = 0;
    int lowerToUpper = 0;
    int upperRunToLowerAfterWeird = 0;
    bool prevWasLower = false;
    bool sawWeirdSym = false;
    bool hasCodeBracket = false;
    int consecutiveUpperAfterWeird = 0;

    if (l < r && isAsciiLetterCp(cps[l]) && isAsciiLower(static_cast<char>(cps[l]))) {
        startsLower = true;
    }

    for (size_t i = l; i < r; ++i) {
        uint32_t cp = cps[i];
        if (cp == '(' || cp == ')' || cp == '<' || cp == '>' || cp == '[' || cp == ']' || cp == '{' || cp == '}') {
            hasCodeBracket = true;
        }
        if (cp == '-' || cp == '_') hasHyphenOrUnderscore = true;
    }

    for (size_t i = l; i < r; ++i) {
        uint32_t cp = cps[i];
        bool isInterior = (i > l && i + 1 < r);

        if (isAsciiLetterCp(cp)) {
            ++asciiLetters;
            if (digits > 0) ++lettersAfterLastDigit;
            bool isUp = isAsciiUpper(static_cast<char>(cp));
            if (isUp) {
                ++asciiUpperCount;
                if (hasInteriorDigit) hasUpperAfterInteriorDigit = true;
                if (!inUpperRun) { ++upperRuns; inUpperRun = true; }
                if (prevWasLower) ++lowerToUpper;
                prevWasLower = false;
                if (sawWeirdSym) ++consecutiveUpperAfterWeird;
            } else {
                ++asciiLowerCount;
                inUpperRun = false;
                if (sawWeirdSym && consecutiveUpperAfterWeird >= 2) {
                    ++upperRunToLowerAfterWeird;
                }
                consecutiveUpperAfterWeird = 0;
                prevWasLower = true;
            }
        } else if (isLatinExtendedLetterCp(cp)) {
            ++latinAccented;
            if (digits > 0) ++lettersAfterLastDigit;
            if (isRareMojibakeDiacritic(cp)) ++rareAccented;
            bool isUp = isUnicodeUpperCp(cp);
            if (isUp) {
                if (!inUpperRun) { ++upperRuns; inUpperRun = true; }
                if (prevWasLower) ++lowerToUpper;
                prevWasLower = false;
            } else {
                inUpperRun = false;
                prevWasLower = true;
            }
            consecutiveUpperAfterWeird = 0;
        } else {
            inUpperRun = false;
            prevWasLower = false;
            consecutiveUpperAfterWeird = 0;
            if (cp < 0x80 && isAsciiDigit(static_cast<char>(cp))) {
                ++digits;
                lettersAfterLastDigit = 0;
                if (isInterior && asciiLetters > 0) hasInteriorDigit = true;
            } else if (isNonAsciiMiscSymbol(cp)) {
                ++nonAsciiMiscSymbols;
            } else if (isWeirdAsciiSymbol(cp)) {
                if (isInterior) {
                    ++weirdInternalSymbols;
                    sawWeirdSym = true;
                }
            } else if (isInterior && (cp == ',' || cp == ';' || cp == '?' || cp == '!')) {
                bool betweenDigits = (cp == ',' &&
                                      cps[i - 1] < 0x80 && isAsciiDigit(static_cast<char>(cps[i - 1])) &&
                                      cps[i + 1] < 0x80 && isAsciiDigit(static_cast<char>(cps[i + 1])));
                bool codeArgComma = (cp == ',' && hasCodeBracket);
                if (!betweenDigits && !codeArgComma) {
                    ++internalPunct;
                }
            }
        }
    }

    // 1) Incompatible rare diacritics hallucinated by en-US OCR (e.g. "ßüß", "äÄæö") —
    //    real Turkish/French/German/Spanish words (e.g. "düşünüş", "görüntüleme", "çözümleme") pass!
    if (rareAccented >= 2 && latinAccented >= 3) return true;
    // 2) Accented Latin combined with digits, weird internal symbols, misc non-ASCII symbols, or internal punctuation
    //    (e.g. "fN3AÅ-}äYyf+Z", "GPTä5äæ,G/zÄäLF70", "rf%ßüßMCPihik0")
    if (latinAccented >= 1 && (digits >= 1 || weirdInternalSymbols >= 1 || nonAsciiMiscSymbols >= 1 || internalPunct >= 1)) {
        return true;
    }
    // 3) Accented Latin combined with erratic internal lowercase->UPPERCASE jump (e.g. "aÅB", "äYyf", "äÄæö")
    if (latinAccented >= 1 && lowerToUpper >= 1) {
        return true;
    }
    // 4) Multiple non-ASCII misc symbols (excluding math operators!) glued onto letters/digits (e.g. "£¥a1")
    if (nonAsciiMiscSymbols >= 2 && (asciiLetters >= 1 || digits >= 1)) {
        return true;
    }
    // 5) Weird internal symbol glued to chaotic mixed casing (e.g. "rsor*QWi"),
    //    while allowing structured math/code like "a+b", "f(x)=0", "std::vector<int>", "O(n*log(n))", "C++"
    if (weirdInternalSymbols >= 1 && upperRunToLowerAfterWeird >= 1) {
        return true;
    }
    // 6) Chaotic mixed-case + embedded digits (e.g. "bE9LlCu", "eJ12Jl" from en-US OCR on Arabic/CJK,
    //    which place uppercase letters after an interior digit), while preserving scientific/biomedical
    //    identifiers ("iGluSnFR3", "jRGECO1a", "GCaMP6s", "pAAV9-hSyn-FLEX-"), brands ("AlphaFold3",
    //    "Qwen3-VL-4B"), acronyms ("H2O"), and camelCase ("base64Encode", "utf8ToWide").
    if (hasInteriorDigit && !hasHyphenOrUnderscore && hasUpperAfterInteriorDigit &&
        asciiLetters >= 3 && lowerToUpper >= 2) {
        return true;
    }
    if (hasInteriorDigit && !hasHyphenOrUnderscore && hasUpperAfterInteriorDigit &&
        asciiLowerCount >= 1 && asciiUpperCount >= 2 &&
        upperRuns >= 2 && lettersAfterLastDigit >= 1 && lettersAfterLastDigit <= 3) {
        return true;
    }
    if (hasInteriorDigit && !hasHyphenOrUnderscore && hasUpperAfterInteriorDigit &&
        startsLower && asciiUpperCount >= 1 &&
        lettersAfterLastDigit >= 1 && lettersAfterLastDigit <= 2) {
        return true;
    }
    // 7) Internal sentence punctuation mixed with digits or erratic casing (outside code brackets)
    if (asciiLetters >= 1 && internalPunct >= 1 && (digits >= 1 || lowerToUpper >= 1)) {
        return true;
    }
    // 8) Hyphenated erratic mixed-case fragments hallucinated by en-US OCR on Arabic/RTL/CJK
    //    (e.g. "CIS-iJl", where a hyphen is followed by a short 2-4 char lower->UPPER->lower
    //     vowelless consonant-soup tail), while sparing scientific labels like "-hSyn", "-mRNA", "-eGFP", "-dCas".
    if (hasHyphenOrUnderscore && lowerToUpper >= 1) {
        for (size_t i = l; i < r; ++i) {
            if (cps[i] == '-' && i + 2 < r &&
                isAsciiLetterCp(cps[i + 1]) && isAsciiLower(static_cast<char>(cps[i + 1]))) {
                size_t segEnd = i + 1;
                size_t firstUpperPos = r;
                bool segHasLowerAfterUpper = false;
                bool tailHasVowel = false;
                while (segEnd < r && isAsciiLetterCp(cps[segEnd])) {
                    char ch = static_cast<char>(cps[segEnd]);
                    if (isAsciiUpper(ch)) {
                        if (firstUpperPos == r) firstUpperPos = segEnd;
                    } else if (firstUpperPos != r) {
                        segHasLowerAfterUpper = true;
                    }
                    if (firstUpperPos != r) {
                        char lc = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                        if (lc == 'a' || lc == 'e' || lc == 'i' || lc == 'o' || lc == 'u' || lc == 'y') {
                            tailHasVowel = true;
                        }
                    }
                    ++segEnd;
                }
                size_t segLen = segEnd - (i + 1);
                if (firstUpperPos != r && segHasLowerAfterUpper && !tailHasVowel &&
                    segLen >= 2 && segLen <= 4) {
                    return true;
                }
            }
        }
    }

    return false;
}

bool isGarbledOcrLine(const OcrLineBox& line) {
    if (line.words.empty()) return false;

    int mojibakeCount = 0;
    int substantiveCount = 0;
    int singleAsciiLetterCount = 0;
    int nonWordSingleAsciiLetter = 0;
    int mathOpCount = 0;
    int cleanLongWordCount = 0;

    for (const auto& w : line.words) {
        if (isMathOperatorToken(w.text)) {
            ++mathOpCount;
            continue;
        }
        if (isSubstantiveNonLookupToken(w.text)) {
            ++substantiveCount;
        }
        bool isMoj = looksLikeMojibakeToken(w.text);
        if (isMoj) {
            ++mojibakeCount;
        } else if (isPureLatinWordToken(w.text) && countUtf8Codepoints(w.text) >= 4) {
            ++cleanLongWordCount;
        }
        if (w.text.size() == 1) {
            unsigned char c = static_cast<unsigned char>(w.text[0]);
            if (isAsciiLetter(static_cast<char>(c))) {
                ++singleAsciiLetterCount;
                if (c != 'a' && c != 'A' && c != 'I') {
                    ++nonWordSingleAsciiLetter;
                }
            }
        }
    }

    // Do NOT condemn an entire line of clean words just because one adjacent math formula had noisy OCR!
    // Reject if mojibake dominates the line OR if mojibake appears on a non-math line with zero clean 4+ letter words
    // (typical of en-US OCR hallucinating "eJ12Jl Jl ..." on Arabic / Hebrew / Hindi / CJK pixels!).
    if (mojibakeCount > 0) {
        if (substantiveCount <= 2) return true;
        if (mathOpCount == 0 && cleanLongWordCount == 0) return true;
        if (mojibakeCount >= 2 && mojibakeCount * 100 >= substantiveCount * 35) return true;
    }

    // Shattered single-ASCII-letter noise line (e.g. en-US OCR turning mixed CJK+English into
    // "r a n e r L L R e a son i"), while sparing math equations like "x + y = z"!
    if (line.words.size() >= 4 && mathOpCount == 0 &&
        singleAsciiLetterCount * 100 >= static_cast<int>(line.words.size()) * 60 &&
        nonWordSingleAsciiLetter >= 3) {
        return true;
    }
    return false;
}

bool looksLikeGarbledOcrText(const std::string& text) {
    if (text.empty()) return false;

    int totalToks = 0;
    int singleAsciiLetterCount = 0;
    int nonWordSingleAsciiLetter = 0;
    int mathOpCount = 0;
    int severeMojibakeCount = 0;
    int asciiMojibakeCount = 0;
    int cleanLongWordCount = 0;

    auto tokenHasSevereMojibakeChars = [](const std::string& tok) -> bool {
        size_t pos = 0;
        while (pos < tok.size()) {
            size_t b0 = pos;
            uint32_t cp = decodeUtf8Codepoint(tok, pos);
            if (isLatinExtendedLetterCp(cp) || isNonAsciiMiscSymbol(cp)) {
                return true;
            }
            if (b0 > 0 && pos < tok.size() && isWeirdAsciiSymbol(cp)) {
                return true;
            }
        }
        return false;
    };

    size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && static_cast<unsigned char>(text[i]) <= 0x20) ++i;
        if (i >= text.size()) break;
        size_t start = i;
        while (i < text.size() && static_cast<unsigned char>(text[i]) > 0x20) ++i;
        std::string tok = text.substr(start, i - start);
        ++totalToks;
        if (isMathOperatorToken(tok)) {
            ++mathOpCount;
            continue;
        }
        if (looksLikeMojibakeToken(tok)) {
            if (tokenHasSevereMojibakeChars(tok)) {
                ++severeMojibakeCount;
            } else {
                ++asciiMojibakeCount;
            }
        } else if (isPureLatinWordToken(tok) && countUtf8Codepoints(tok) >= 4) {
            ++cleanLongWordCount;
        }
        if (tok.size() == 1 && isAsciiLetter(tok[0])) {
            ++singleAsciiLetterCount;
            if (tok[0] != 'a' && tok[0] != 'A' && tok[0] != 'I') {
                ++nonWordSingleAsciiLetter;
            }
        }
    }

    // Any cross-script accented/symbol mojibake token (e.g. "fN3AÅ-}äYyf+Z") condemns the OCR snippet.
    if (severeMojibakeCount > 0) {
        return true;
    }
    // Pure-ASCII odd alphanumeric token(s): reject garbled/short snippets, but do NOT condemn an entire
    // long clean prose sentence just because one exotic scientific/code identifier tripped an ASCII heuristic!
    if (asciiMojibakeCount > 0) {
        if (cleanLongWordCount < 4) return true;
        if (asciiMojibakeCount >= 2) return true;
        if (asciiMojibakeCount * 100 >= totalToks * 20) return true;
    }

    if (totalToks >= 4 && mathOpCount == 0 &&
        singleAsciiLetterCount * 100 >= totalToks * 60 &&
        nonWordSingleAsciiLetter >= 3) {
        return true;
    }
    return false;
}

void mergeTightSplitAsciiWords(std::vector<OcrLineBox>& lines,
                               const WordExistsFn& isKnownWord) {
    for (auto& line : lines) {
        if (line.words.size() < 2) continue;
        const int lineH = std::max(8, line.screenRect.height());
        const int maxTightGap = std::max(2, static_cast<int>(std::round(lineH * 0.24)));
        const int strictTightGap = std::max(2, static_cast<int>(std::round(lineH * 0.20)));

        std::vector<OcrWordBox> merged;
        merged.reserve(line.words.size());

        for (auto& cur : line.words) {
            if (!merged.empty()) {
                auto& prev = merged.back();
                const int gap = cur.screenRect.left - prev.screenRect.right;
                const int ovTop = std::max(prev.screenRect.top, cur.screenRect.top);
                const int ovBot = std::min(prev.screenRect.bottom, cur.screenRect.bottom);
                const int minH = std::max(1, std::min(prev.screenRect.height(), cur.screenRect.height()));

                if (gap >= -2 && gap <= maxTightGap &&
                    ovBot > ovTop && (ovBot - ovTop) * 2 >= minH &&
                    !prev.text.empty() && !cur.text.empty() &&
                    isLatinLetterCp(lastCodepoint(prev.text)) &&
                    isLatinLetterCp(firstCodepoint(cur.text)) &&
                    isPureLatinWordToken(prev.text)) {

                    std::string curClean = cleanLookupToken(cur.text);
                    std::string prevClean = cleanLookupToken(prev.text);
                    bool rightStartsClean = !curClean.empty() &&
                        cur.text.compare(0, curClean.size(), curClean) == 0;

                    if (rightStartsClean && !prevClean.empty()) {
                        auto isAllUpperAscii = [](const std::string& s) {
                            bool any = false;
                            for (char c : s) {
                                if (isAsciiLower(c)) return false;
                                if (isAsciiUpper(c)) any = true;
                            }
                            return any;
                        };
                        auto isLikelySplitSingleLetter = [](const std::string& s) {
                            return s.size() == 1 && s[0] != 'a' && s[0] != 'A' && s[0] != 'I';
                        };

                        std::string combined = prevClean + curClean;
                        bool shouldMerge = false;
                        if (isKnownWord) {
                            bool combKnown = isKnownWord(combined);
                            bool prevKnown = isKnownWord(prevClean) && !isLikelySplitSingleLetter(prevClean);
                            bool curKnown = isKnownWord(curClean) && !isLikelySplitSingleLetter(curClean);
                            if (combKnown && (!prevKnown || !curKnown)) {
                                shouldMerge = true;
                            } else if (!prevKnown && !curKnown && gap <= strictTightGap) {
                                shouldMerge = true;
                            } else if (gap <= strictTightGap &&
                                       isAllUpperAscii(prevClean) && isAllUpperAscii(curClean) &&
                                       (prevClean.size() == 1 || curClean.size() == 1)) {
                                shouldMerge = true;
                            }
                        } else if (gap <= strictTightGap) {
                            shouldMerge = true;
                        }

                        if (shouldMerge) {
                            prev.text += cur.text;
                            prev.screenRect.left   = std::min(prev.screenRect.left,   cur.screenRect.left);
                            prev.screenRect.top    = std::min(prev.screenRect.top,    cur.screenRect.top);
                            prev.screenRect.right  = std::max(prev.screenRect.right,  cur.screenRect.right);
                            prev.screenRect.bottom = std::max(prev.screenRect.bottom, cur.screenRect.bottom);
                            continue;
                        }
                    }
                }
            }
            merged.push_back(std::move(cur));
        }

        line.words = std::move(merged);
    }
}

OcrHit chooseBetterOcrHit(const OcrHit& primaryHit,
                          const OcrHit& secondaryHit,
                          const WordExistsFn& isKnownWord) {
    if (!primaryHit.found) return secondaryHit;
    if (!secondaryHit.found) return primaryHit;

    const bool pGarbSent = looksLikeGarbledOcrText(primaryHit.sentence);
    const bool sGarbSent = looksLikeGarbledOcrText(secondaryHit.sentence);
    const bool pKnown = isKnownWord ? isKnownWord(primaryHit.word) : false;
    const bool sKnown = isKnownWord ? isKnownWord(secondaryHit.word) : false;
    const bool sameWord = (toLowerUtf8(primaryHit.word) == toLowerUtf8(secondaryHit.word));

    if (sameWord) {
        if (pGarbSent && !sGarbSent) return secondaryHit;
        if (!sGarbSent && secondaryHit.sentence.size() > primaryHit.sentence.size() + 6) {
            return secondaryHit;
        }
        return primaryHit;
    }

    if (!pKnown && sKnown && !sGarbSent) {
        return secondaryHit;
    }
    if (!pKnown && !sKnown) {
        if (pGarbSent && !sGarbSent) return secondaryHit;
        if (countUtf8Codepoints(primaryHit.word) <= 2 &&
            countUtf8Codepoints(secondaryHit.word) >= 3 && !sGarbSent) {
            return secondaryHit;
        }
    }
    return primaryHit;
}

std::string cleanLookupToken(const std::string& rawToken) {
    if (rawToken.empty()) return {};
    if (looksLikeMojibakeToken(rawToken)) return {};

    auto subs = splitBoxSubTokens(rawToken, RectI{}, nullptr);
    if (subs.empty()) return {};

    // Prefer the first substantive non-Greek word sub-token (preserving full Unicode accents,
    // e.g. "Poincaré", "öğrenci", "İstanbul'da", "Astra", "建模").
    for (const auto& s : subs) {
        if (s.script != TokenScript::None && s.script != TokenScript::Greek && !s.text.empty()) {
            return s.text;
        }
    }
    return {};
}

bool textLooksLikeSentenceContext(const std::string& sentence,
                                  const std::string& word,
                                  bool checkOcrGarbled) {
    std::string trimmed = trimAscii(sentence);
    if (trimmed.empty()) return false;
    if (checkOcrGarbled && looksLikeGarbledOcrText(trimmed)) return false;

    auto stripOuterForCompare = [](const std::string& s) -> std::string {
        std::vector<std::pair<size_t, size_t>> spans;
        std::vector<uint32_t> cps;
        size_t pos = 0;
        while (pos < s.size()) {
            size_t b0 = pos;
            uint32_t cp = decodeUtf8Codepoint(s, pos);
            spans.push_back({ b0, pos });
            cps.push_back(cp);
        }
        size_t l = 0, r = cps.size();
        while (l < r && isOuterWrapperCodepoint(cps[l])) ++l;
        while (r > l && isOuterWrapperCodepoint(cps[r - 1])) --r;
        if (l >= r) return {};
        return s.substr(spans[l].first, spans[r - 1].second - spans[l].first);
    };

    std::string cleanSent = stripOuterForCompare(trimmed);
    std::string cleanWord = stripOuterForCompare(trimAscii(word));
    if (cleanSent.empty()) return false;
    if (!cleanWord.empty()) {
        const bool trMode = hasTurkishSpecificChars(cleanSent) || hasTurkishSpecificChars(cleanWord);
        if (toLowerUtf8(cleanSent, trMode) == toLowerUtf8(cleanWord, trMode)) {
            return false;
        }
    }

    // Check for code / math statements (e.g. "result = foo(x);", "L(θ) = ∑_i α_i ...")
    bool hasCodeMathOp = false;
    bool hasParenPair = (trimmed.find('(') != std::string::npos && trimmed.find(')') != std::string::npos);
    {
        size_t pos = 0;
        while (pos < trimmed.size()) {
            uint32_t cp = decodeUtf8Codepoint(trimmed, pos);
            if (cp == '=' || cp == ';' || isMathOperatorOrNotationCp(cp)) {
                hasCodeMathOp = true;
                break;
            }
        }
    }
    if (hasCodeMathOp && (trimmed.size() >= 8 || hasParenPair)) {
        return true;
    }

    // CJK / Kana / Hangul dominant text
    if (isCjkDominantUtf8(cleanSent)) {
        size_t nonWsCps = 0;
        bool hasCjkPunct = false;
        size_t pos = 0;
        while (pos < trimmed.size()) {
            uint32_t cp = decodeUtf8Codepoint(trimmed, pos);
            if (cp > 0x20 && cp != 0x3000) ++nonWsCps;
            if (cp == 0x3002 || cp == 0xFF01 || cp == 0xFF1F || cp == 0xFF0C || cp == 0xFF1B ||
                cp == '.' || cp == '!' || cp == '?' || cp == ',') {
                hasCjkPunct = true;
            }
        }
        if (hasCjkPunct && nonWsCps >= 5) return true;
        return nonWsCps >= 9;
    }

    // Space-delimited scripts (English, European, Turkish, Cyrillic, Arabic, etc.)
    std::vector<std::string> toks;
    {
        size_t i = 0;
        while (i < trimmed.size()) {
            while (i < trimmed.size() && static_cast<unsigned char>(trimmed[i]) <= 0x20) ++i;
            if (i >= trimmed.size()) break;
            size_t s = i;
            while (i < trimmed.size() && static_cast<unsigned char>(trimmed[i]) > 0x20) ++i;
            toks.push_back(trimmed.substr(s, i - s));
        }
    }
    if (toks.size() <= 1) return false;

    // Detect genuine terminal punctuation (excluding ellipsis "..." and abbreviations like "Dr.")
    bool hasEndPunct = false;
    {
        size_t endIdx = trimmed.size();
        while (endIdx > 0 && (trimmed[endIdx - 1] == '"' || trimmed[endIdx - 1] == '\'' ||
                              trimmed[endIdx - 1] == ')' || trimmed[endIdx - 1] == ']')) {
            --endIdx;
        }
        if (endIdx > 0) {
            if (endIdx >= 2 &&
                static_cast<unsigned char>(trimmed[endIdx - 2]) == 0xD8 &&
                static_cast<unsigned char>(trimmed[endIdx - 1]) == 0x9F) {
                hasEndPunct = true; // Arabic ؟
            } else {
                char lastC = trimmed[endIdx - 1];
                if (lastC == '!' || lastC == '?') {
                    hasEndPunct = true;
                } else if (lastC == '.') {
                    bool isEllipsis = (endIdx >= 2 && trimmed[endIdx - 2] == '.');
                    if (!isEllipsis && !isAbbreviationEndingAt(trimmed, endIdx - 1)) {
                        hasEndPunct = true;
                    }
                }
            }
        }
    }

    bool hasClausePunct = false;
    for (size_t i = 0; i < trimmed.size(); ++i) {
        char c = trimmed[i];
        if (c == ',' || c == ';' || (c == ':' && i + 1 < trimmed.size() && trimmed[i + 1] == ' ')) {
            hasClausePunct = true;
            break;
        }
    }

    if (toks.size() == 2) {
        return hasEndPunct;
    }
    if (toks.size() == 3) {
        return hasEndPunct || hasClausePunct;
    }

    // 4+ words: guard against concatenated Title-Case / ALL-CAPS toolbar or menu bars
    // like "File Edit View Selection Go Run Terminal Help" or "Continue Play Load Game Settings Quit".
    if (!hasEndPunct && !hasClausePunct) {
        int casedAlphaWords = 0;
        int upperStartWords = 0;
        bool hasProseGrammarWord = false;
        static const std::set<std::string> kProseGrammarWords = {
            "the", "is", "are", "was", "were", "have", "has", "had", "will", "would", "can", "could",
            "should", "must", "not", "don't", "doesn't", "didn't", "cannot", "you", "your", "we",
            "they", "their", "he", "she", "it", "this", "that", "these", "those", "with", "from",
            "into", "over", "under", "through", "between", "because", "when", "where", "while",
            "to", "of", "for", "by", "on", "in", "at"
        };
        for (const auto& t : toks) {
            std::string cl = stripOuterForCompare(t);
            if (cl.empty()) continue;
            uint32_t fcp = firstCodepoint(cl);
            if (isLatinLetterCp(fcp) || isCyrillicCp(fcp) || isGreekCp(fcp)) {
                ++casedAlphaWords;
                if (isUnicodeUpperCp(fcp)) ++upperStartWords;
            }
            if (kProseGrammarWords.count(toLowerAscii(cl)) > 0) {
                hasProseGrammarWord = true;
            }
        }
        if (casedAlphaWords >= 4 && upperStartWords == casedAlphaWords && !hasProseGrammarWord) {
            return false;
        }
    }

    return true;
}

OcrHit extractHoveredWordAndSentence(const std::vector<OcrLineBox>& lines,
                                     int cursorX,
                                     int cursorY,
                                     uint32_t dpi,
                                     const WordExistsFn& isKnownWord,
                                     const OcrPickupOptions& opts) {
    OcrHit hit;
    if (lines.empty()) return hit;

    const ScriptPrefs prefs = ScriptPrefs::fromOptions(opts);
    const float scale = static_cast<float>(dpi) / 96.0f;
    const int padX = std::max(3, static_cast<int>(std::round(5.0f * scale)));
    const int maxPadY = std::max(3, static_cast<int>(std::round(4.0f * scale)));
    const int minPadY = std::max(2, static_cast<int>(std::round(2.5f * scale)));

    int bestLine = -1;
    int bestWord = -1;
    BoxPickResult bestPick;
    double bestDistSq = std::numeric_limits<double>::max();
    bool exactHit = false;
    int bestExactArea = std::numeric_limits<int>::max();
    bool insideNonLookupBox = false;

    // Pass 1: exact bounding-box hit & substantive non-prioritized occupancy check.
    // Never steal a nearby English word if the cursor sits directly inside an unselected CJK/Arabic
    // character, numeric token, math operator, or rejected mojibake block!
    for (int li = 0; li < static_cast<int>(lines.size()); ++li) {
        const auto& line = lines[li];
        for (int wi = 0; wi < static_cast<int>(line.words.size()); ++wi) {
            const auto& w = line.words[wi];
            if (!w.screenRect.contains(cursorX, cursorY, 0, 0)) continue;

            BoxPickResult pick = pickTokenInWordBox(w, cursorX, prefs, isKnownWord);
            if (pick.found) {
                int area = std::max(1, pick.wordRect.width()) * std::max(1, pick.wordRect.height());
                if (!exactHit || area < bestExactArea) {
                    bestLine = li;
                    bestWord = wi;
                    bestPick = std::move(pick);
                    bestDistSq = 0.0;
                    exactHit = true;
                    bestExactArea = area;
                }
            } else if (pick.substantiveNonPrioritized || isSubstantiveNonLookupToken(w.text)) {
                insideNonLookupBox = true;
            }
        }
    }

    if (!exactHit && insideNonLookupBox) {
        return hit;
    }

    // Pass 2: tight hover-margin fallback (strictly within a few DIPs of the word,
    // NEVER jumping vertically across a line gap onto a different text row!).
    if (!exactHit) {
        std::vector<int> cursorRowLines;
        for (int li = 0; li < static_cast<int>(lines.size()); ++li) {
            const auto& r = lines[li].screenRect;
            if (!r.empty() && cursorY >= r.top && cursorY <= r.bottom) {
                cursorRowLines.push_back(li);
            }
        }

        auto blockedByDifferentRow = [&](int candLi) -> bool {
            const auto& candR = lines[candLi].screenRect;
            if (cursorY >= candR.top && cursorY <= candR.bottom) return false;
            for (int rowLi : cursorRowLines) {
                const auto& rowR = lines[rowLi].screenRect;
                if (rowR.bottom < candR.top || rowR.top > candR.bottom) {
                    return true;
                }
            }
            return false;
        };

        for (int li = 0; li < static_cast<int>(lines.size()); ++li) {
            if (blockedByDifferentRow(li)) continue;
            const auto& line = lines[li];
            if (!line.screenRect.empty() &&
                (cursorY < line.screenRect.top - maxPadY || cursorY > line.screenRect.bottom + maxPadY)) {
                continue;
            }

            for (int wi = 0; wi < static_cast<int>(line.words.size()); ++wi) {
                const auto& w = line.words[wi];
                BoxPickResult pick = pickTokenInWordBox(w, cursorX, prefs, isKnownWord);
                if (!pick.found) continue;

                const int wordH = std::max(8, pick.wordRect.height());
                const int padBottom = std::min(maxPadY, std::max(minPadY, static_cast<int>(std::round(wordH * 0.35))));
                const int topBound = std::min(pick.wordRect.top - padBottom,
                                              line.screenRect.empty() ? (pick.wordRect.top - padBottom)
                                                                      : (line.screenRect.top - minPadY));
                const int botBound = pick.wordRect.bottom + padBottom;

                const bool horizOk = (cursorX >= pick.wordRect.left - padX && cursorX <= pick.wordRect.right + padX);
                const bool vertOk = (cursorY >= topBound && cursorY <= botBound);
                if (horizOk && vertOk) {
                    double d = pointToRectDistSq(cursorX, cursorY, pick.wordRect);
                    if (d < bestDistSq) {
                        bestLine = li;
                        bestWord = wi;
                        bestPick = std::move(pick);
                        bestDistSq = d;
                    }
                }
            }
        }
    }

    if (bestLine < 0 || bestWord < 0 || !bestPick.found) {
        return hit;
    }

    if (isGarbledOcrLine(lines[bestLine])) {
        return hit;
    }

    // Reject isolated erratic short Latin hallucinations (e.g. en-US / zh-Hans OCR turning Arabic/RTL glyphs
    // into "ISj", "Jl", "lJ", "CIS-WI") when the hovered token is unknown AND the line has no clean 4+ letter words.
    // This cleanly defers to Vision LLM fallback instead of sending poisoned Latin hints!
    if (bestPick.script == TokenScript::Latin && bestPick.word.size() >= 2 && bestPick.word.size() <= 9 &&
        (!isKnownWord || !isKnownWord(bestPick.word))) {
        const std::string& w = bestPick.word;
        bool suspectHallucination = false;

        if (w.size() <= 4) {
            bool allAsciiAlpha = true;
            int upCnt = 0, loCnt = 0, maxUpRun = 0, curUpRun = 0;
            bool hasVowel = false;
            for (char c : w) {
                if (!isAsciiLetter(c)) { allAsciiAlpha = false; break; }
                if (isAsciiUpper(c)) {
                    ++upCnt; ++curUpRun;
                    if (curUpRun > maxUpRun) maxUpRun = curUpRun;
                } else {
                    ++loCnt; curUpRun = 0;
                }
                char lc = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (lc == 'a' || lc == 'e' || lc == 'i' || lc == 'o' || lc == 'u' || lc == 'y') hasVowel = true;
            }
            bool endsHz = (w.size() >= 3 && w[w.size() - 2] == 'H' && w[w.size() - 1] == 'z');
            bool erraticUpperTail = allAsciiAlpha && isAsciiUpper(w[0]) && isAsciiLower(w.back()) &&
                                    maxUpRun >= 2 && loCnt >= 1 && loCnt <= 2 && w.back() != 's' && !endsHz;
            bool vowellessMixed = allAsciiAlpha && w.size() <= 3 && upCnt >= 1 && loCnt >= 1 && !hasVowel;
            suspectHallucination = (erraticUpperTail || vowellessMixed);
        } else if (w.find('-') != std::string::npos) {
            // Unknown digitless hyphenated short-segment UPPERCASE fragments (e.g. "CIS-WI") hallucinated
            // from Arabic/RTL glyphs, while sparing real words ("co-op"), digits ("UTF-8", "GPT-4"),
            // and 4+ letter hyphenated terms ("NON-LINEAR", "PRE-TRAINED").
            bool onlyAlphaAndHyphen = true;
            int segCount = 0;
            int curSegLen = 0;
            bool curSegHasUpper = false;
            bool anyUpperSeg = false;
            bool allSegsShort = true;
            for (size_t i = 0; i <= w.size(); ++i) {
                if (i == w.size() || w[i] == '-') {
                    if (curSegLen == 0) { onlyAlphaAndHyphen = false; break; }
                    ++segCount;
                    if (curSegLen > 3) allSegsShort = false;
                    if (curSegHasUpper) anyUpperSeg = true;
                    curSegLen = 0;
                    curSegHasUpper = false;
                } else if (isAsciiLetter(w[i])) {
                    ++curSegLen;
                    if (isAsciiUpper(w[i])) curSegHasUpper = true;
                } else {
                    onlyAlphaAndHyphen = false;
                    break;
                }
            }
            if (onlyAlphaAndHyphen && segCount >= 2 && allSegsShort && anyUpperSeg) {
                suspectHallucination = true;
            }
        } else {
            // Erratic alternating-case Arabic/RTL OCR hallucination without hyphens (e.g. "cISjJl", "eJlJl"):
            // unknown pure-ASCII alpha token with >=2 lower->UPPER transitions ending lowercase on a line
            // containing zero clean 4+ letter known words.
            bool allAsciiAlpha = true;
            int lowerToUpper = 0;
            bool prevLower = false;
            for (char c : w) {
                if (!isAsciiLetter(c)) { allAsciiAlpha = false; break; }
                if (isAsciiUpper(c)) {
                    if (prevLower) ++lowerToUpper;
                    prevLower = false;
                } else {
                    prevLower = true;
                }
            }
            if (allAsciiAlpha && lowerToUpper >= 2 && isAsciiLower(w.back())) {
                suspectHallucination = true;
            }
        }

        if (suspectHallucination) {
            bool lineHasCleanProseWord = false;
            for (const auto& lw : lines[bestLine].words) {
                std::string cl = cleanLookupToken(lw.text);
                if (cl.size() >= 4 && isPureLatinWordToken(cl)) {
                    if (!isKnownWord || isKnownWord(cl)) {
                        lineHasCleanProseWord = true;
                        break;
                    }
                }
            }
            if (!lineHasCleanProseWord) {
                return hit;
            }
        }
    }

    // CJK multi-character compound grouping:
    // WinRT zh-Hans/zh-Hant OCR emits individual Hanzi characters as separate OcrWordBoxes.
    // When Chinese is prioritized and the hovered box is a pure CJK token:
    //   1) Try dictionary-guided longest match (length 4 -> 3 -> 2) covering bestWord.
    //   2) If no dictionary hit and the contiguous CJK run between boundaries is 2-3 chars (e.g. "建模"),
    //      group that isolated compound directly.
    //   3) Otherwise keep the hovered char and mark `isProvisionalCjkChar = true` so VLM seamlessly
    //      expands it to the exact semantic Chinese word under the red ring.
    int cjkSpanStart = bestWord;
    int cjkSpanEnd = bestWord; // inclusive
    bool groupedCjk = false;
    const auto& matchedWord = lines[bestLine].words[bestWord];

    if (bestPick.script == TokenScript::Cjk && isPureCjkToken(matchedWord.text)) {
        const auto& bw = lines[bestLine].words;
        const int lineH = std::max(10, lines[bestLine].screenRect.height());
        const int maxCjkGap = std::max(4, static_cast<int>(std::round(lineH * 0.45)));

        int runL = bestWord;
        while (runL > 0 && isPureCjkToken(bw[runL - 1].text)) {
            int gap = bw[runL].screenRect.left - bw[runL - 1].screenRect.right;
            if (gap > maxCjkGap || gap < -lineH) break;
            --runL;
        }
        int runR = bestWord;
        while (runR + 1 < static_cast<int>(bw.size()) && isPureCjkToken(bw[runR + 1].text)) {
            int gap = bw[runR + 1].screenRect.left - bw[runR].screenRect.right;
            if (gap > maxCjkGap || gap < -lineH) break;
            ++runR;
        }

        auto concatSpan = [&](int a, int b) {
            std::string s;
            for (int k = a; k <= b; ++k) s += bw[k].text;
            return s;
        };

        bool foundDictCompound = false;
        if (isKnownWord) {
            for (int len = 4; len >= 2 && !foundDictCompound; --len) {
                int lo = std::max(runL, bestWord - len + 1);
                int hi = std::min(bestWord, runR - len + 1);
                for (int s = lo; s <= hi; ++s) {
                    int e = s + len - 1;
                    std::string cand = concatSpan(s, e);
                    if (isKnownWord(cand)) {
                        cjkSpanStart = s;
                        cjkSpanEnd = e;
                        bestPick.word = std::move(cand);
                        foundDictCompound = true;
                        groupedCjk = true;
                        break;
                    }
                }
            }
        }

        if (!foundDictCompound) {
            int runLen = runR - runL + 1;
            if (runLen >= 2 && runLen <= 3 && countUtf8Codepoints(concatSpan(runL, runR)) <= 3) {
                cjkSpanStart = runL;
                cjkSpanEnd = runR;
                bestPick.word = concatSpan(runL, runR);
                groupedCjk = true;
            } else if (countUtf8Codepoints(bestPick.word) == 1) {
                hit.isProvisionalCjkChar = true;
            }
        }

        if (groupedCjk) {
            RectI u = bw[cjkSpanStart].screenRect;
            for (int k = cjkSpanStart + 1; k <= cjkSpanEnd; ++k) {
                u.left   = std::min(u.left,   bw[k].screenRect.left);
                u.top    = std::min(u.top,    bw[k].screenRect.top);
                u.right  = std::max(u.right,  bw[k].screenRect.right);
                u.bottom = std::max(u.bottom, bw[k].screenRect.bottom);
            }
            bestPick.wordRect = u;
        }
    }

    hit.found = true;
    hit.rawToken = groupedCjk ? bestPick.word : matchedWord.text;
    hit.word = bestPick.word;
    hit.wordRect = bestPick.wordRect;

    // Sort candidate line indices top-to-bottom, left-to-right
    std::vector<int> order(lines.size());
    for (size_t i = 0; i < lines.size(); ++i) order[i] = static_cast<int>(i);
    std::sort(order.begin(), order.end(), [&](int a, int b) {
        int cyA = (lines[a].screenRect.top + lines[a].screenRect.bottom) / 2;
        int cyB = (lines[b].screenRect.top + lines[b].screenRect.bottom) / 2;
        int minH = std::max(8, std::min(lines[a].screenRect.height(), lines[b].screenRect.height()));
        if (std::abs(cyA - cyB) > minH / 2) return cyA < cyB;
        return lines[a].screenRect.left < lines[b].screenRect.left;
    });

    int bestPos = 0;
    for (int i = 0; i < static_cast<int>(order.size()); ++i) {
        if (order[i] == bestLine) { bestPos = i; break; }
    }

    // Collect contiguous paragraph lines around bestLine (tolerant to inline math line height variation)
    const int baseH = std::max(10, lines[bestLine].screenRect.height());
    RectI paraBounds = lines[bestLine].screenRect;
    std::vector<int> cluster;
    cluster.push_back(bestLine);

    RectI prevRect = lines[bestLine].screenRect;
    auto lineHasMathGlyphs = [](const OcrLineBox& lb) -> bool {
        for (const auto& w : lb.words) {
            size_t pos = 0;
            while (pos < w.text.size()) {
                uint32_t cp = decodeUtf8Codepoint(w.text, pos);
                if (cp == '=' || cp == '+' || cp == '<' || cp == '>' || cp == '^' ||
                    (cp >= 0x2200 && cp <= 0x22FF) || // Mathematical Operators (Σ, ∫, √, ≤, ≥, ≈, ≠, ∈, ∞)
                    isGreekCp(cp)) {
                    return true;
                }
            }
        }
        return false;
    };
    const bool baseIsMath = lineHasMathGlyphs(lines[bestLine]);

    auto lineLooksLikeShortUiMenuItem = [](const OcrLineBox& lb) -> bool {
        if (lb.words.empty() || lb.words.size() > 3) return false;
        std::string joined;
        for (size_t wi = 0; wi < lb.words.size(); ++wi) {
            if (wi > 0) joined.push_back(' ');
            joined += lb.words[wi].text;
        }
        if (joined.empty()) return false;
        if (isCjkDominantUtf8(joined)) {
            if (countUtf8Codepoints(joined) > 5) return false;
            for (size_t k = 0; k < joined.size(); ++k) {
                if (sentenceTerminatorLen(joined, k) > 0) return false;
            }
            return true;
        }
        if (joined.size() > 28) return false;
        if (trailingLineBreakHyphenLen(lb.words.back().text) > 0) return false;
        char lastCh = joined.back();
        if (lastCh == ',' || lastCh == ';' || lastCh == '.' || lastCh == '!' || lastCh == '?') return false;
        if (!isUnicodeUpperCp(firstCodepoint(lb.words.front().text))) return false;
        std::string lastLow = toLowerAscii(cleanLookupToken(lb.words.back().text));
        static const std::set<std::string> kProseTrail = {
            "the", "a", "an", "of", "to", "in", "on", "at", "by", "for", "with", "from",
            "and", "or", "but", "that", "which", "who", "as", "is", "are", "was", "were", "be"
        };
        return kProseTrail.count(lastLow) == 0;
    };

    const bool baseIsShortMenu = lineLooksLikeShortUiMenuItem(lines[bestLine]);

    for (int i = bestPos - 1; i >= 0; --i) {
        int idx = order[i];
        const RectI& r = lines[idx].screenRect;
        int h = std::max(8, r.height());
        double ratio = static_cast<double>(h) / static_cast<double>(baseH);
        bool mathPair = baseIsMath || lineHasMathGlyphs(lines[idx]);
        double minRatio = mathPair ? 0.52 : 0.62;
        double maxRatio = mathPair ? 1.90 : 1.60;
        if (ratio < minRatio || ratio > maxRatio) continue;

        int vgap = prevRect.top - r.bottom;
        if (vgap > static_cast<int>(baseH * 1.35)) break;
        if (vgap < -static_cast<int>(baseH * 0.6)) continue;
        if (!linesHorizontallyCompatible(paraBounds, r, baseH)) continue;
        if (isGarbledOcrLine(lines[idx])) break;
        // Never glue vertically stacked short UI menu buttons ("Continue" / "Play" / "Settings") into a fake paragraph!
        if (baseIsShortMenu && vgap >= static_cast<int>(baseH * 0.35) && lineLooksLikeShortUiMenuItem(lines[idx])) {
            break;
        }

        cluster.insert(cluster.begin(), idx);
        paraBounds.left = std::min(paraBounds.left, r.left);
        paraBounds.right = std::max(paraBounds.right, r.right);
        paraBounds.top = std::min(paraBounds.top, r.top);
        prevRect = r;
        if (cluster.size() >= 10) break;
    }

    RectI nextAnchor = lines[bestLine].screenRect;
    for (int i = bestPos + 1; i < static_cast<int>(order.size()); ++i) {
        int idx = order[i];
        const RectI& r = lines[idx].screenRect;
        int h = std::max(8, r.height());
        double ratio = static_cast<double>(h) / static_cast<double>(baseH);
        bool mathPair = baseIsMath || lineHasMathGlyphs(lines[idx]);
        double minRatio = mathPair ? 0.52 : 0.62;
        double maxRatio = mathPair ? 1.90 : 1.60;
        if (ratio < minRatio || ratio > maxRatio) continue;

        int vgap = r.top - nextAnchor.bottom;
        if (vgap > static_cast<int>(baseH * 1.35)) break;
        if (vgap < -static_cast<int>(baseH * 0.6)) continue;
        if (!linesHorizontallyCompatible(paraBounds, r, baseH)) continue;
        if (isGarbledOcrLine(lines[idx])) break;
        if (baseIsShortMenu && vgap >= static_cast<int>(baseH * 0.35) && lineLooksLikeShortUiMenuItem(lines[idx])) {
            break;
        }

        cluster.push_back(idx);
        paraBounds.left = std::min(paraBounds.left, r.left);
        paraBounds.right = std::max(paraBounds.right, r.right);
        paraBounds.bottom = std::max(paraBounds.bottom, r.bottom);
        nextAnchor = r;
        if (cluster.size() >= 14) break;
    }

    hit.paragraphRect = paraBounds;

    // Detect line-break hyphenated words spanning adjacent lines
    struct LineJoin {
        bool active = false;
        bool keepHyphen = false;
        bool isMultiPartCompound = false;
        int prevWordIdx = -1;
        int standaloneHyphenIdx = -1;
        std::string prevStem;
    };
    std::vector<LineJoin> joins(cluster.size());
    for (size_t ci = 1; ci < cluster.size(); ++ci) {
        const auto& prevLine = lines[cluster[ci - 1]];
        const auto& curLine = lines[cluster[ci]];
        if (prevLine.words.empty() || curLine.words.empty()) continue;
        const std::string& nextFirst = curLine.words.front().text;
        if (nextFirst.empty() || !isLatinLetterCp(firstCodepoint(nextFirst))) continue;

        LineJoin j;
        const int lastIdx = static_cast<int>(prevLine.words.size()) - 1;
        std::string stem;
        if (stripTrailingLineBreakHyphen(prevLine.words[lastIdx].text, stem)) {
            j.prevWordIdx = lastIdx;
            j.prevStem = std::move(stem);
        } else if (lastIdx >= 1 && isStandaloneHyphenToken(prevLine.words[lastIdx].text)) {
            const auto& prevWord = prevLine.words[lastIdx - 1];
            const auto& hyphWord = prevLine.words[lastIdx];
            int gap = hyphWord.screenRect.left - prevWord.screenRect.right;
            if (!prevWord.text.empty() && isLatinLetterCp(lastCodepoint(prevWord.text)) && gap <= baseH) {
                j.prevWordIdx = lastIdx - 1;
                j.standaloneHyphenIdx = lastIdx;
                j.prevStem = prevWord.text;
            }
        }
        if (j.prevWordIdx < 0) continue;

        std::string leftClean = cleanLookupToken(j.prevStem);
        std::string rightClean = cleanLookupToken(nextFirst);
        if (leftClean.empty() || rightClean.empty()) continue;

        // Multi-part hyphenated technical/scientific identifiers broken at a real hyphen
        // (e.g. "(pAAV9-hSyn-FLEX-" + "iGluSnFR3-v857-SGZ", "pAAV1-...-jRGECO1a-" + "WPRE-SV40"):
        // keep the hyphen in sentence text and preserve the cursor's exact sub-token instead of collapsing!
        const bool prevHasInternalHyphen = (j.prevStem.find('-') != std::string::npos);
        const bool nextHasInternalHyphen = (nextFirst.find('-') != std::string::npos);
        const char lastStemCh = j.prevStem.empty() ? '\0' : j.prevStem.back();
        const bool stemEndsUpperOrDigit = isAsciiUpper(lastStemCh) || isAsciiDigit(lastStemCh);
        const bool isMultiPartCompound = prevHasInternalHyphen || nextHasInternalHyphen || stemEndsUpperOrDigit;

        bool keepHyphen = isMultiPartCompound;
        if (!keepHyphen && isKnownWord) {
            std::string merged = leftClean + rightClean;
            std::string hyphened = leftClean + "-" + rightClean;
            if (isKnownWord(merged)) {
                keepHyphen = false;
            } else if (isKnownWord(hyphened)) {
                keepHyphen = true;
            } else if (leftClean.size() >= 2 && rightClean.size() >= 2 &&
                       isKnownWord(leftClean) && isKnownWord(rightClean)) {
                keepHyphen = true;
            }
        }
        j.active = true;
        j.keepHyphen = keepHyphen;
        j.isMultiPartCompound = isMultiPartCompound;
        joins[ci] = std::move(j);
    }

    // Join paragraph lines word-by-word while tracking exact offset & reassembled token of hovered word
    std::string paragraph;
    size_t targetStart = std::string::npos;
    size_t targetLen = 0;
    size_t joinedTokStart = std::string::npos;
    bool joinedContainsTarget = false;
    std::string lastEmittedText;
    RectI lastEmittedRect{};
    int lastEmittedLine = -1;
    bool lastWasDecimalDot = false;

    for (size_t ci = 0; ci < cluster.size(); ++ci) {
        int li = cluster[ci];
        const auto& line = lines[li];
        if (line.words.empty()) continue;
        const int lineH = std::max(8, line.screenRect.height());

        const bool curJoinsFromPrev = joins[ci].active;
        const bool nextJoins = (ci + 1 < cluster.size() && joins[ci + 1].active);

        for (int wi = 0; wi < static_cast<int>(line.words.size()); ++wi) {
            if (nextJoins && wi == joins[ci + 1].standaloneHyphenIdx) {
                continue;
            }

            if (curJoinsFromPrev && wi == 0) {
                if (joins[ci].keepHyphen) paragraph.push_back('-');
                paragraph += line.words[0].text;
                lastEmittedText = line.words[0].text;
                lastEmittedRect = line.words[0].screenRect;
                lastEmittedLine = li;
                lastWasDecimalDot = false;
                if (li == bestLine && wi == bestWord) {
                    joinedContainsTarget = true;
                }
                if (joinedContainsTarget && joinedTokStart != std::string::npos) {
                    std::string combinedRaw = paragraph.substr(joinedTokStart);
                    if (joins[ci].isMultiPartCompound && !hit.word.empty()) {
                        // Preserve the exact hovered sub-token inside a multi-part technical compound
                        // (e.g. hovering "iGluSnFR3" in "(pAAV9-hSyn-FLEX-iGluSnFR3-v857-SGZ").
                        size_t sub = combinedRaw.find(hit.word);
                        if (sub != std::string::npos) {
                            targetStart = joinedTokStart + sub;
                            targetLen = hit.word.size();
                        } else {
                            targetStart = joinedTokStart;
                            targetLen = combinedRaw.size();
                        }
                    } else {
                        std::string combinedClean = cleanLookupToken(combinedRaw);
                        if (!combinedClean.empty()) {
                            hit.rawToken = combinedRaw;
                            hit.word = combinedClean;
                            size_t sub = combinedRaw.find(hit.word);
                            if (sub != std::string::npos) {
                                targetStart = joinedTokStart + sub;
                                targetLen = hit.word.size();
                            } else {
                                targetStart = joinedTokStart;
                                targetLen = combinedRaw.size();
                            }
                        }
                    }
                    joinedContainsTarget = false;
                }
                joinedTokStart = std::string::npos;
                continue;
            }

            const std::string* nextTokPtr = (wi + 1 < static_cast<int>(line.words.size()))
                ? &line.words[wi + 1].text
                : nullptr;
            std::string emitTok = (nextJoins && wi == joins[ci + 1].prevWordIdx)
                ? joins[ci + 1].prevStem
                : normalizeJoinedTokenForDisplay(lastEmittedText, line.words[wi].text, nextTokPtr);
            const bool isDecimalDot = (emitTok == "." && line.words[wi].text == "\xEF\xBC\x8E");

            if (!paragraph.empty()) {
                bool sameLine = (lastEmittedLine == li);
                if (!isDecimalDot && !lastWasDecimalDot &&
                    shouldInsertSpaceBetween(lastEmittedText, emitTok, sameLine,
                                             &lastEmittedRect, &line.words[wi].screenRect, lineH)) {
                    paragraph.push_back(' ');
                }
            }
            size_t tokStart = paragraph.size();

            if (nextJoins && wi == joins[ci + 1].prevWordIdx) {
                paragraph += emitTok;
                lastEmittedText = emitTok;
                lastEmittedRect = line.words[wi].screenRect;
                lastEmittedLine = li;
                lastWasDecimalDot = false;
                joinedTokStart = tokStart;
                joinedContainsTarget = (li == bestLine &&
                    (wi == bestWord || bestWord == joins[ci + 1].standaloneHyphenIdx));
                continue;
            }

            paragraph += emitTok;
            lastEmittedText = emitTok;
            lastEmittedRect = line.words[wi].screenRect;
            lastEmittedLine = li;
            lastWasDecimalDot = isDecimalDot;

            if (li == bestLine) {
                if (groupedCjk) {
                    if (wi == cjkSpanStart) {
                        targetStart = tokStart;
                    }
                    if (wi == cjkSpanEnd && targetStart != std::string::npos) {
                        targetLen = paragraph.size() - targetStart;
                    }
                } else if (wi == bestWord) {
                    size_t sub = emitTok.find(hit.word);
                    if (sub != std::string::npos) {
                        targetStart = tokStart + sub;
                        targetLen = hit.word.size();
                    } else {
                        targetStart = tokStart;
                        targetLen = emitTok.size();
                    }
                }
            }
        }
    }

    if (paragraph.empty() || targetStart == std::string::npos) {
        hit.sentence = hit.rawToken;
        hit.wordOffsetInSentence = 0;
        hit.wordLenInSentence = hit.word.size();
        return hit;
    }

    // Expand backward to sentence start (supports ASCII .!?, CJK 。！？, Arabic ؟)
    size_t sentStart = 0;
    for (size_t i = targetStart; i > 0; --i) {
        size_t idx = i - 1;
        size_t tlen = sentenceTerminatorLen(paragraph, idx);
        if (tlen > 0 && idx + tlen <= targetStart) {
            size_t cand = idx + tlen;
            while (cand < targetStart &&
                   (paragraph[cand] == ' ' || paragraph[cand] == '"' ||
                    paragraph[cand] == '\'' || paragraph[cand] == ')' || paragraph[cand] == ']')) {
                ++cand;
            }
            sentStart = cand;
            break;
        }
    }

    // Expand forward to sentence end
    size_t sentEnd = paragraph.size();
    for (size_t i = targetStart + targetLen; i < paragraph.size(); ++i) {
        size_t tlen = sentenceTerminatorLen(paragraph, i);
        if (tlen > 0) {
            sentEnd = i + tlen;
            if (sentEnd < paragraph.size() && (paragraph[sentEnd] == '"' || paragraph[sentEnd] == '\'')) {
                ++sentEnd;
            }
            break;
        }
    }

    // Cap overly long unpunctuated OCR runs cleanly on UTF-8 / word boundaries around the target word
    constexpr size_t kMaxSentenceChars = 340;
    if (sentEnd - sentStart > kMaxSentenceChars) {
        size_t newStart = (targetStart > 140) ? std::max(sentStart, targetStart - 140) : sentStart;
        while (newStart < targetStart && (static_cast<unsigned char>(paragraph[newStart]) & 0xC0) == 0x80) {
            ++newStart;
        }
        if (newStart > sentStart) {
            size_t sp = paragraph.find(' ', newStart);
            if (sp != std::string::npos && sp < targetStart) newStart = sp + 1;
        }
        size_t newEnd = std::min(sentEnd, newStart + kMaxSentenceChars);
        while (newEnd > targetStart + targetLen && newEnd < paragraph.size() &&
               (static_cast<unsigned char>(paragraph[newEnd]) & 0xC0) == 0x80) {
            --newEnd;
        }
        if (newEnd < sentEnd) {
            size_t sp = paragraph.rfind(' ', newEnd);
            if (sp != std::string::npos && sp > targetStart + targetLen) newEnd = sp;
        }
        sentStart = newStart;
        sentEnd = newEnd;
    }

    hit.sentence = paragraph.substr(sentStart, sentEnd - sentStart);
    hit.wordOffsetInSentence = targetStart - sentStart;
    hit.wordLenInSentence = targetLen;
    hit.hasSentenceContext = textLooksLikeSentenceContext(hit.sentence, hit.word);

    // Collect concise nearby UI/scene text clues outside the clustered paragraph (e.g. sibling menu
    // buttons like "Continue", "Load Game", "Settings", "Quit", or media player controls / headings)
    // so both Vision and Text-only LLMs understand the full surrounding UI context!
    {
        std::set<int> clusterSet(cluster.begin(), cluster.end());
        std::set<std::string> seenLow;
        seenLow.insert(toLowerUtf8(trimAscii(hit.word)));

        auto formatLineText = [](const OcrLineBox& lb) -> std::string {
            std::string s;
            const int lh = std::max(8, lb.screenRect.height());
            for (size_t wi = 0; wi < lb.words.size(); ++wi) {
                if (wi > 0 && shouldInsertSpaceBetween(lb.words[wi - 1].text, lb.words[wi].text, true,
                                                       &lb.words[wi - 1].screenRect, &lb.words[wi].screenRect, lh)) {
                    s.push_back(' ');
                }
                s += lb.words[wi].text;
            }
            s = trimAscii(s);
            if (s.size() > 64) {
                size_t cut = 64;
                while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
                s.resize(cut);
                s = trimAscii(s);
            }
            return s;
        };

        size_t totalBytes = 0;
        auto pushSnippet = [&](const std::string& raw) {
            if (hit.nearbyUiTexts.size() >= 10 || totalBytes >= 260) return;
            std::string s = trimAscii(raw);
            if (s.empty() || looksLikeGarbledOcrText(s)) return;
            std::string low = toLowerUtf8(s);
            if (seenLow.count(low) > 0) return;
            seenLow.insert(low);
            totalBytes += s.size();
            hit.nearbyUiTexts.push_back(std::move(s));
        };

        // If the hovered label itself wasn't a full sentence (e.g. "Adobe Acrobat" or "Load Game"
        // or "File Edit View"), include the full hovered label as the very first UI clue!
        if (!hit.hasSentenceContext && !hit.sentence.empty()) {
            pushSnippet(hit.sentence);
        }

        struct CandLine {
            int idx = -1;
            double distSq = 0.0;
        };
        std::vector<CandLine> cands;
        for (int li = 0; li < static_cast<int>(lines.size()); ++li) {
            if (clusterSet.count(li) > 0) continue;
            if (lines[li].words.empty() || isGarbledOcrLine(lines[li])) continue;
            double dSq = pointToRectDistSq(cursorX, cursorY, lines[li].screenRect);
            cands.push_back({ li, dSq });
        }
        std::sort(cands.begin(), cands.end(), [](const CandLine& a, const CandLine& b) {
            return a.distSq < b.distSq;
        });
        for (const auto& c : cands) {
            pushSnippet(formatLineText(lines[c.idx]));
            if (hit.nearbyUiTexts.size() >= 10 || totalBytes >= 260) break;
        }
    }

    return hit;
}

} // namespace hoverdict
