#include "ocr/sentence_extractor.h"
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

uint32_t decodeUtf8(const std::string& s, size_t& pos) {
    if (pos >= s.size()) return 0;
    unsigned char b0 = static_cast<unsigned char>(s[pos]);
    if (b0 < 0x80) {
        ++pos;
        return b0;
    }
    if ((b0 & 0xE0) == 0xC0 && pos + 1 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        if ((b1 & 0xC0) == 0x80) {
            pos += 2;
            return ((static_cast<uint32_t>(b0 & 0x1F) << 6) | (b1 & 0x3F));
        }
    } else if ((b0 & 0xF0) == 0xE0 && pos + 2 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80) {
            pos += 3;
            return ((static_cast<uint32_t>(b0 & 0x0F) << 12) |
                    (static_cast<uint32_t>(b1 & 0x3F) << 6) |
                    (b2 & 0x3F));
        }
    } else if ((b0 & 0xF8) == 0xF0 && pos + 3 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        unsigned char b3 = static_cast<unsigned char>(s[pos + 3]);
        if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 && (b3 & 0xC0) == 0x80) {
            pos += 4;
            return ((static_cast<uint32_t>(b0 & 0x07) << 18) |
                    (static_cast<uint32_t>(b1 & 0x3F) << 12) |
                    (static_cast<uint32_t>(b2 & 0x3F) << 6) |
                    (b3 & 0x3F));
        }
    }
    ++pos;
    return 0xFFFD;
}

uint32_t firstCodepoint(const std::string& s) {
    size_t pos = 0;
    return decodeUtf8(s, pos);
}

uint32_t lastCodepoint(const std::string& s) {
    if (s.empty()) return 0;
    size_t pos = s.size() - 1;
    while (pos > 0 && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80) {
        --pos;
    }
    return decodeUtf8(s, pos);
}

bool isCjkCodepoint(uint32_t cp) {
    return (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0x3400 && cp <= 0x4DBF) ||
           (cp >= 0xF900 && cp <= 0xFAFF) ||
           (cp >= 0x3040 && cp <= 0x30FF) ||
           (cp >= 0xAC00 && cp <= 0xD7AF);
}

bool isCjkOrFullwidthPunct(uint32_t cp) {
    return (cp >= 0x3000 && cp <= 0x303F) ||
           (cp >= 0xFF00 && cp <= 0xFFEF);
}

bool isLatinExtendedLetter(uint32_t cp) {
    return cp >= 0x00C0 && cp <= 0x024F && cp != 0x00D7 && cp != 0x00F7;
}

bool isNonAsciiSymbol(uint32_t cp) {
    return (cp >= 0x00A1 && cp <= 0x00BF) ||
           cp == 0x00D7 || cp == 0x00F7 ||
           (cp >= 0x2100 && cp <= 0x27BF);
}

bool isOuterWrapperCodepoint(uint32_t cp) {
    if (cp <= 0x20) return true;
    switch (cp) {
        case '.': case ',': case ';': case ':': case '!': case '?':
        case '"': case '\'': case '(': case ')': case '[': case ']':
        case '-': case 0x00AD:
        case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014:
        case 0x2018: case 0x2019: case 0x201C: case 0x201D:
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

bool isSubstantiveNonLookupToken(const std::string& rawToken) {
    size_t pos = 0;
    while (pos < rawToken.size()) {
        uint32_t cp = decodeUtf8(rawToken, pos);
        if (isCjkCodepoint(cp) || isLatinExtendedLetter(cp) || isNonAsciiSymbol(cp)) {
            return true;
        }
        if (cp < 0x80 && (isAsciiLetter(static_cast<char>(cp)) || isAsciiDigit(static_cast<char>(cp)))) {
            return true;
        }
    }
    return false;
}

bool isPureAsciiWordToken(const std::string& tok) {
    if (tok.empty()) return false;
    bool hasLetter = false;
    for (char c : tok) {
        if (isAsciiLetter(c)) {
            hasLetter = true;
        } else if (c != '\'' && c != '-') {
            return false;
        }
    }
    return hasLetter;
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
            return 3; // U+2010 hyphen, U+2011 non-breaking hyphen, U+2013 en dash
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
    if (!isAsciiLetter(tok[tok.size() - hlen - 1])) return false;
    outStem = tok.substr(0, tok.size() - hlen);
    return true;
}

bool isAbbreviationEndingAt(const std::string& s, size_t dotPos) {
    if (dotPos == 0 || dotPos >= s.size() || s[dotPos] != '.') return false;

    // Decimal number like 3.14
    if (dotPos + 1 < s.size() &&
        std::isdigit(static_cast<unsigned char>(s[dotPos - 1])) &&
        std::isdigit(static_cast<unsigned char>(s[dotPos + 1]))) {
        return true;
    }

    // Ellipsis "..."
    if ((dotPos + 1 < s.size() && s[dotPos + 1] == '.') ||
        (dotPos >= 1 && s[dotPos - 1] == '.')) {
        return true;
    }

    // Extract token immediately before dot
    size_t start = dotPos;
    while (start > 0 && (isAsciiLetter(s[start - 1]) || s[start - 1] == '.')) {
        --start;
    }
    std::string tok = toLowerAscii(s.substr(start, dotPos - start));
    if (tok.empty()) return false;

    // Single capital initial e.g. "J. K. Rowling" or "U.S."
    if (tok.size() == 1 && isAsciiLetter(tok[0])) return true;
    if (tok.find('.') != std::string::npos) return true; // e.g. "u.s", "e.g", "i.e", "ph.d"

    static const std::set<std::string> kAbbrevs = {
        "mr", "mrs", "ms", "dr", "prof", "sr", "jr", "st", "vs", "etc",
        "fig", "no", "vol", "pp", "al", "inc", "ltd", "corp", "co",
        "jan", "feb", "mar", "apr", "jun", "jul", "aug", "sep", "sept", "oct", "nov", "dec",
        "approx", "est", "dept", "govt", "min", "max", "sec", "tel", "ext", "eg", "ie"
    };
    return kAbbrevs.count(tok) > 0;
}

size_t sentenceTerminatorLen(const std::string& s, size_t idx) {
    if (idx >= s.size()) return 0;
    unsigned char b0 = static_cast<unsigned char>(s[idx]);
    // CJK fullwidth sentence terminators: 。(E3 80 82), ！(EF BC 81), ？(EF BC 9F)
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
                return 0; // e.g. "example.com" or "foo.bar"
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
        // Either substantial overlap, or left margins align closely (short last line of paragraph)
        if (overlap >= minW * 0.25) return true;
        if (std::abs(a.left - b.left) <= avgLineH * 3) return true;
    }
    // Also allow centered short lines (e.g. game subtitles!)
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

    bool prevCjk = isCjkCodepoint(prevCp);
    bool nextCjk = isCjkCodepoint(nextCp);
    bool prevCjkPunct = isCjkOrFullwidthPunct(prevCp);
    bool nextCjkPunct = isCjkOrFullwidthPunct(nextCp);

    // Adjacent CJK characters or CJK/fullwidth punctuation never take ASCII spaces
    if ((prevCjk || prevCjkPunct) && (nextCjk || nextCjkPunct)) return false;
    if (prevCjkPunct || nextCjkPunct) return false;

    // Mixed ASCII <-> CJK on the same line: preserve explicit visual spaces (e.g. "micro1 这几家")
    // while keeping tightly adjacent runs unspaced (e.g. "Astra建模", "GPT的审美").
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
    // Normalize fullwidth decimal dot "．" (U+FF0E) between digits -> "." (e.g. "6" + "．" + "3" -> "6.3")
    if (tok == "\xEF\xBC\x8E" && !prevText.empty() && nextText && !nextText->empty() &&
        isAsciiDigit(prevText.back()) && isAsciiDigit(nextText->front())) {
        return ".";
    }
    return tok;
}

} // namespace

bool looksLikeMojibakeToken(const std::string& rawToken) {
    if (rawToken.empty()) return false;

    std::vector<uint32_t> cps;
    cps.reserve(rawToken.size());
    size_t pos = 0;
    while (pos < rawToken.size()) {
        cps.push_back(decodeUtf8(rawToken, pos));
    }

    size_t l = 0;
    size_t r = cps.size();
    while (l < r && isOuterWrapperCodepoint(cps[l])) ++l;
    while (r > l && isOuterWrapperCodepoint(cps[r - 1])) --r;
    if (l >= r) return false;

    // Strip matched outer curly braces (e.g. "{token}")
    if (r - l >= 2 && cps[l] == '{' && cps[r - 1] == '}') {
        ++l;
        --r;
    }
    if (l >= r) return false;

    int asciiLetters = 0;
    int digits = 0;
    int latinAccented = 0;
    int nonAsciiSymbols = 0;
    int weirdInternalSymbols = 0;
    int internalPunct = 0;
    int lowerToUpper = 0;
    bool prevWasLower = false;

    for (size_t i = l; i < r; ++i) {
        uint32_t cp = cps[i];
        bool isInterior = (i > l && i + 1 < r);

        if (cp < 0x80 && isAsciiLetter(static_cast<char>(cp))) {
            ++asciiLetters;
            if (isAsciiUpper(static_cast<char>(cp))) {
                if (prevWasLower) ++lowerToUpper;
                prevWasLower = false;
            } else {
                prevWasLower = true;
            }
        } else {
            prevWasLower = false;
            if (cp < 0x80 && isAsciiDigit(static_cast<char>(cp))) {
                ++digits;
            } else if (isLatinExtendedLetter(cp)) {
                ++latinAccented;
            } else if (isNonAsciiSymbol(cp)) {
                ++nonAsciiSymbols;
            } else if (isWeirdAsciiSymbol(cp)) {
                if (isInterior) {
                    ++weirdInternalSymbols;
                }
            } else if (isInterior && (cp == ',' || cp == ';' || cp == '?' || cp == '!')) {
                bool betweenDigits = (cp == ',' &&
                                      cps[i - 1] < 0x80 && isAsciiDigit(static_cast<char>(cps[i - 1])) &&
                                      cps[i + 1] < 0x80 && isAsciiDigit(static_cast<char>(cps[i + 1])));
                if (!betweenDigits) {
                    ++internalPunct;
                }
            }
        }
    }

    // 1) Dense accented Latin diacritics in an English OCR token (e.g. "ßüß", "äÄæö")
    if (latinAccented >= 3) return true;
    // 2) Non-ASCII Latin diacritic combined with digits, weird symbols, or internal punctuation
    //    (e.g. "fN3AÅ-}äYyf+Z", "GPTä5äæ,G/zÄäLF70", "rf%ßüßMCPihik0")
    if (latinAccented >= 1 && (digits >= 1 || weirdInternalSymbols >= 1 || nonAsciiSymbols >= 1 || internalPunct >= 1)) {
        return true;
    }
    // 3) Accented Latin combined with erratic camel-jump or tiny Latin stub (e.g. "aÅB", "äYyf")
    if (latinAccented >= 1 && (lowerToUpper >= 1 || (asciiLetters <= 2 && latinAccented >= 2))) {
        return true;
    }
    // 4) Multiple non-ASCII symbols glued onto letters/digits (e.g. "£¥a1")
    if (nonAsciiSymbols >= 2 && (asciiLetters >= 1 || digits >= 1)) {
        return true;
    }
    // 5) Weird ASCII symbol strictly inside a token (e.g. "rsor*QWi", "fN3AÅ-}äYyf+Z")
    if (weirdInternalSymbols >= 1 && (asciiLetters >= 1 || digits >= 1 || latinAccented >= 1)) {
        return true;
    }
    // 6) Chaotic mixed-case + embedded digits (e.g. "bE9LlCu")
    if (digits >= 1 && asciiLetters >= 3 && lowerToUpper >= 2) {
        return true;
    }
    // 7) Internal sentence punctuation mixed with digits or erratic casing
    if (asciiLetters >= 1 && internalPunct >= 1 && (digits >= 1 || lowerToUpper >= 1)) {
        return true;
    }

    return false;
}

bool isGarbledOcrLine(const OcrLineBox& line) {
    if (line.words.empty()) return false;

    int singleAsciiCount = 0;
    int nonWordSingleAscii = 0;
    for (const auto& w : line.words) {
        if (looksLikeMojibakeToken(w.text)) return true;
        if (w.text.size() == 1) {
            unsigned char c = static_cast<unsigned char>(w.text[0]);
            if (c < 0x80 && c > 0x20) {
                ++singleAsciiCount;
                if (c != 'a' && c != 'A' && c != 'I') {
                    ++nonWordSingleAscii;
                }
            }
        }
    }

    // Shattered single-character noise line (e.g. en-US OCR turning mixed CJK+English into
    // "r a n e r L L R e a son i" or "E 7 , 6.3"). CJK words are multi-byte UTF-8 and never count.
    if (line.words.size() >= 4 &&
        singleAsciiCount * 100 >= static_cast<int>(line.words.size()) * 60 &&
        nonWordSingleAscii >= 3) {
        return true;
    }
    return false;
}

bool looksLikeGarbledOcrText(const std::string& text) {
    if (text.empty()) return false;

    int totalToks = 0;
    int singleAsciiCount = 0;
    int nonWordSingleAscii = 0;

    size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && static_cast<unsigned char>(text[i]) <= 0x20) ++i;
        if (i >= text.size()) break;
        size_t start = i;
        while (i < text.size() && static_cast<unsigned char>(text[i]) > 0x20) ++i;
        std::string tok = text.substr(start, i - start);
        ++totalToks;
        if (looksLikeMojibakeToken(tok)) return true;
        if (tok.size() == 1) {
            unsigned char c = static_cast<unsigned char>(tok[0]);
            if (c < 0x80) {
                ++singleAsciiCount;
                if (c != 'a' && c != 'A' && c != 'I') {
                    ++nonWordSingleAscii;
                }
            }
        }
    }

    if (totalToks >= 4 &&
        singleAsciiCount * 100 >= totalToks * 60 &&
        nonWordSingleAscii >= 3) {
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
                    isAsciiLetter(prev.text.back()) && isAsciiLetter(cur.text.front()) &&
                    isPureAsciiWordToken(prev.text)) {

                    // Allow trailing punctuation on the right piece (e.g. "netwo" + "rks.")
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
                                // Acronym split across tiny kerning gap (e.g. "G" + "PT" -> "GPT", "L" + "LM" -> "LLM")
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
    const bool sameWord = (toLowerAscii(primaryHit.word) == toLowerAscii(secondaryHit.word));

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
        if (primaryHit.word.size() <= 2 && secondaryHit.word.size() >= 3 && !sGarbSent) {
            return secondaryHit;
        }
    }
    return primaryHit;
}

std::string cleanLookupToken(const std::string& rawToken) {
    if (rawToken.empty()) return {};
    if (looksLikeMojibakeToken(rawToken)) return {};

    // Normalize smart quotes / unicode apostrophes (U+2018, U+2019 -> ')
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
            // Strip U+00AD soft hyphen
            i += 2;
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

    bool rawHadDigit = false;
    bool rawHadWeirdSym = false;
    for (char ch : norm) {
        unsigned char uc = static_cast<unsigned char>(ch);
        if (isAsciiDigit(ch)) rawHadDigit = true;
        else if (isWeirdAsciiSymbol(uc) || ch == '/') rawHadWeirdSym = true;
    }

    // Strip leading non-letter characters
    size_t a = 0;
    while (a < norm.size() && !isAsciiLetter(norm[a])) ++a;
    // Strip trailing non-letter characters
    size_t b = norm.size();
    while (b > a && !isAsciiLetter(norm[b - 1])) --b;
    if (a >= b) return {};

    std::string core = norm.substr(a, b - a);

    // Strip trailing possessive 's (keep contractions like don't / it's handled in lemmatizer too)
    if (core.size() > 2 && core.substr(core.size() - 2) == "'s") {
        core.resize(core.size() - 2);
    }

    // Trim at first internal separator if OCR merged two tokens (e.g. "status:active", "Astra建模")
    size_t cut = 0;
    while (cut < core.size() && (isAsciiLetter(core[cut]) || core[cut] == '\'' || core[cut] == '-')) {
        ++cut;
    }
    if (cut == 0) return {};
    if (cut < core.size()) {
        unsigned char sep = static_cast<unsigned char>(core[cut]);
        bool cleanSep = (sep == ':' || sep == '/' || sep == '.' || sep == ',' ||
                         sep == ';' || sep == '=' || sep == '(' || sep == ')' ||
                         sep == '[' || sep == ']' || sep >= 0xC2);
        bool cleanDigitSep = (sep < 0x80 && isAsciiDigit(static_cast<char>(sep)) && cut >= 3);
        if (!cleanSep && !cleanDigitSep) {
            return {};
        }
        core.resize(cut);
        while (!core.empty() && !isAsciiLetter(core.back())) core.pop_back();
    }

    if (core.empty()) return {};

    // Reject single-letter fragments glued to digits or weird symbols (e.g. "E7,", "3D", "v2", "A}")
    // while keeping genuine standalone 1-letter words ("a", "I", "X").
    if (core.size() == 1 && (rawHadDigit || rawHadWeirdSym)) {
        return {};
    }

    return core;
}

OcrHit extractHoveredWordAndSentence(const std::vector<OcrLineBox>& lines,
                                     int cursorX,
                                     int cursorY,
                                     uint32_t dpi,
                                     const WordExistsFn& isKnownWord) {
    OcrHit hit;
    if (lines.empty()) return hit;

    const float scale = static_cast<float>(dpi) / 96.0f;
    const int padX = std::max(3, static_cast<int>(std::round(5.0f * scale)));
    const int maxPadY = std::max(3, static_cast<int>(std::round(4.0f * scale)));
    const int minPadY = std::max(2, static_cast<int>(std::round(2.5f * scale)));

    int bestLine = -1;
    int bestWord = -1;
    double bestDistSq = std::numeric_limits<double>::max();
    bool exactHit = false;
    int bestExactArea = std::numeric_limits<int>::max();
    bool insideNonLookupBox = false;

    // Pass 1: exact bounding-box hit & substantive non-lookup occupancy check.
    // Never steal a nearby English word if the cursor sits directly inside a CJK character,
    // numeric token, or rejected mojibake block!
    for (int li = 0; li < static_cast<int>(lines.size()); ++li) {
        const auto& line = lines[li];
        for (int wi = 0; wi < static_cast<int>(line.words.size()); ++wi) {
            const auto& w = line.words[wi];
            if (!w.screenRect.contains(cursorX, cursorY, 0, 0)) continue;

            std::string cleaned = cleanLookupToken(w.text);
            if (!cleaned.empty()) {
                int area = std::max(1, w.screenRect.width()) * std::max(1, w.screenRect.height());
                if (!exactHit || area < bestExactArea) {
                    bestLine = li;
                    bestWord = wi;
                    bestDistSq = 0.0;
                    exactHit = true;
                    bestExactArea = area;
                }
            } else if (isSubstantiveNonLookupToken(w.text)) {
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
                // If another OCR line's vertical band contains cursorY and does NOT overlap
                // candR vertically, cursorY is physically on that other row (not candLi's row).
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
                std::string cleaned = cleanLookupToken(w.text);
                if (cleaned.empty()) continue;

                const int wordH = std::max(8, w.screenRect.height());
                const int padBottom = std::min(maxPadY, std::max(minPadY, static_cast<int>(std::round(wordH * 0.35))));
                // Allow slightly more top reach for short lowercase-only words (no ascenders) inside their line's cap-height
                const int topBound = std::min(w.screenRect.top - padBottom,
                                              line.screenRect.empty() ? (w.screenRect.top - padBottom)
                                                                      : (line.screenRect.top - minPadY));
                const int botBound = w.screenRect.bottom + padBottom;

                const bool horizOk = (cursorX >= w.screenRect.left - padX && cursorX <= w.screenRect.right + padX);
                const bool vertOk = (cursorY >= topBound && cursorY <= botBound);
                if (horizOk && vertOk) {
                    double d = pointToRectDistSq(cursorX, cursorY, w.screenRect);
                    if (d < bestDistSq) {
                        bestLine = li;
                        bestWord = wi;
                        bestDistSq = d;
                    }
                }
            }
        }
    }

    if (bestLine < 0 || bestWord < 0) {
        return hit;
    }

    // Reject hits coming from shattered/mojibake lines (e.g. en-US OCR turning mixed CJK+English
    // into "r a n e r L L R e a son i") so secondary CJK OCR or Vision fallback can take over!
    if (isGarbledOcrLine(lines[bestLine])) {
        return hit;
    }

    const auto& matchedWord = lines[bestLine].words[bestWord];
    hit.found = true;
    hit.rawToken = matchedWord.text;
    hit.word = cleanLookupToken(matchedWord.text);
    hit.wordRect = matchedWord.screenRect;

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

    // Find bestLine's position in reading order
    int bestPos = 0;
    for (int i = 0; i < static_cast<int>(order.size()); ++i) {
        if (order[i] == bestLine) { bestPos = i; break; }
    }

    // Collect contiguous paragraph lines around bestLine
    const int baseH = std::max(10, lines[bestLine].screenRect.height());
    RectI paraBounds = lines[bestLine].screenRect;
    std::vector<int> cluster;
    cluster.push_back(bestLine);

    // Expand upward
    RectI prevRect = lines[bestLine].screenRect;
    for (int i = bestPos - 1; i >= 0; --i) {
        int idx = order[i];
        const RectI& r = lines[idx].screenRect;
        int h = std::max(8, r.height());
        double ratio = static_cast<double>(h) / static_cast<double>(baseH);
        if (ratio < 0.65 || ratio > 1.50) continue;

        int vgap = prevRect.top - r.bottom;
        if (vgap > static_cast<int>(baseH * 1.25)) break; // Paragraph break
        if (vgap < -static_cast<int>(baseH * 0.6)) continue; // Same visual row on another column
        if (!linesHorizontallyCompatible(paraBounds, r, baseH)) continue;
        if (isGarbledOcrLine(lines[idx])) break;

        cluster.insert(cluster.begin(), idx);
        paraBounds.left = std::min(paraBounds.left, r.left);
        paraBounds.right = std::max(paraBounds.right, r.right);
        paraBounds.top = std::min(paraBounds.top, r.top);
        prevRect = r;
        if (cluster.size() >= 10) break;
    }

    // Expand downward
    RectI nextAnchor = lines[bestLine].screenRect;
    for (int i = bestPos + 1; i < static_cast<int>(order.size()); ++i) {
        int idx = order[i];
        const RectI& r = lines[idx].screenRect;
        int h = std::max(8, r.height());
        double ratio = static_cast<double>(h) / static_cast<double>(baseH);
        if (ratio < 0.65 || ratio > 1.50) continue;

        int vgap = r.top - nextAnchor.bottom;
        if (vgap > static_cast<int>(baseH * 1.25)) break;
        if (vgap < -static_cast<int>(baseH * 0.6)) continue;
        if (!linesHorizontallyCompatible(paraBounds, r, baseH)) continue;
        if (isGarbledOcrLine(lines[idx])) break;

        cluster.push_back(idx);
        paraBounds.left = std::min(paraBounds.left, r.left);
        paraBounds.right = std::max(paraBounds.right, r.right);
        paraBounds.bottom = std::max(paraBounds.bottom, r.bottom);
        nextAnchor = r;
        if (cluster.size() >= 14) break;
    }

    hit.paragraphRect = paraBounds;

    // Detect line-break hyphenated words spanning adjacent lines (e.g. "repre-" + "sentations" ->
    // "representations", or true compounds like "compartment-" + "specific" -> "compartment-specific").
    struct LineJoin {
        bool active = false;
        bool keepHyphen = false;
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
        if (nextFirst.empty() || !isAsciiLetter(nextFirst[0])) continue;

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
            if (!prevWord.text.empty() && isAsciiLetter(prevWord.text.back()) && gap <= baseH) {
                j.prevWordIdx = lastIdx - 1;
                j.standaloneHyphenIdx = lastIdx;
                j.prevStem = prevWord.text;
            }
        }
        if (j.prevWordIdx < 0) continue;

        std::string leftClean = cleanLookupToken(j.prevStem);
        std::string rightClean = cleanLookupToken(nextFirst);
        if (leftClean.empty() || rightClean.empty()) continue;

        bool keepHyphen = false;
        if (isKnownWord) {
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
            if (li == bestLine && wi == bestWord) {
                // Find the clean word inside the raw token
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

    if (paragraph.empty() || targetStart == std::string::npos) {
        hit.sentence = hit.rawToken;
        hit.wordOffsetInSentence = 0;
        hit.wordLenInSentence = hit.word.size();
        return hit;
    }

    // Expand backward to sentence start (supports both ASCII .!? and CJK 。！？)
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

    // Expand forward to sentence end (supports both ASCII .!? and CJK 。！？)
    size_t sentEnd = paragraph.size();
    for (size_t i = targetStart + targetLen; i < paragraph.size(); ++i) {
        size_t tlen = sentenceTerminatorLen(paragraph, i);
        if (tlen > 0) {
            sentEnd = i + tlen;
            // Include closing quote if immediately attached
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
    return hit;
}

} // namespace hoverdict
