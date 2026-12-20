#include "caption/caption_stream_align.h"
#include "common/utf8.h"

#include <algorithm>
#include <cstring>

namespace hoverdict {

namespace {

bool isCommonAbbrevEndingAt(const std::string& s, size_t dotPos) {
    if (dotPos == 0) return false;
    if (dotPos + 1 < s.size() && s[dotPos - 1] >= '0' && s[dotPos - 1] <= '9' &&
        s[dotPos + 1] >= '0' && s[dotPos + 1] <= '9') {
        return true;
    }
    if ((dotPos >= 1 && s[dotPos - 1] == '.') || (dotPos + 1 < s.size() && s[dotPos + 1] == '.')) {
        return true;
    }
    size_t start = dotPos;
    while (start > 0 && ((s[start - 1] >= 'a' && s[start - 1] <= 'z') ||
                         (s[start - 1] >= 'A' && s[start - 1] <= 'Z') || s[start - 1] == '.')) {
        --start;
    }
    const std::string tok = toLowerAscii(s.substr(start, dotPos - start));
    if (tok.size() == 1 && tok[0] >= 'a' && tok[0] <= 'z') return true;
    static constexpr const char* kAbbrevs[] = {
        "mr", "mrs", "ms", "dr", "prof", "sr", "jr", "st", "vs", "etc", "e.g", "i.e", "u.s", "u.k"
    };
    for (const char* a : kAbbrevs) {
        if (tok == a) return true;
    }
    if (tok == "a.m" || tok == "p.m") {
        size_t next = dotPos + 1;
        while (next < s.size() && (s[next] == ' ' || s[next] == '\t')) ++next;
        if (next < s.size()) {
            size_t peek = next;
            const uint32_t ncp = decodeUtf8Codepoint(s, peek);
            if (!isUnicodeUpperCp(ncp)) return true;
        }
    }
    return false;
}

bool isClosingQuoteOrBracketCp(uint32_t cp) {
    return cp == '"' || cp == '\'' || cp == ')' || cp == ']' ||
           cp == 0x201Du || cp == 0x2019u || cp == 0x00BBu ||
           cp == 0x300Du || cp == 0x300Fu || cp == 0xFF09u ||
           cp == 0x3011u || cp == 0x300Bu;
}

bool isSingleCharTokenizedCp(uint32_t cp) {
    return isUnspacedScriptCp(cp) || isHangulCp(cp);
}

} // namespace

std::string normalizeCaptionCompareKey(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const uint32_t cp = decodeUtf8Codepoint(s, i);
        if (cp >= 'A' && cp <= 'Z') {
            out.push_back(static_cast<char>(cp - 'A' + 'a'));
        } else if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) {
            out.push_back(static_cast<char>(cp));
        } else if (cp >= 0x0080u && isUnicodeLetterCp(cp)) {
            encodeUtf8Codepoint(toLowerCodepoint(cp), out);
        }
    }
    return out;
}

bool hasCaptionSpokenToken(const std::string& s) {
    return !normalizeCaptionCompareKey(s).empty();
}

bool areCaptionWordsFuzzyEchoEqual(const std::string& a, const std::string& b) {
    if (a == b) return true;
    if (a.size() < 4 || b.size() < 4) return false;

    uint32_t cpsA[40]{};
    uint32_t cpsB[40]{};
    size_t lenA = 0, lenB = 0;
    for (size_t i = 0; i < a.size(); ) {
        if (lenA >= 40) return false;
        cpsA[lenA++] = decodeUtf8Codepoint(a, i);
    }
    for (size_t i = 0; i < b.size(); ) {
        if (lenB >= 40) return false;
        cpsB[lenB++] = decodeUtf8Codepoint(b, i);
    }

    if (lenA < 4 || lenB < 4 || cpsA[0] != cpsB[0]) return false;
    const size_t minLen = std::min(lenA, lenB);
    const size_t maxLen = std::max(lenA, lenB);
    if (maxLen - minLen > 1) return false;

    size_t pref = 0;
    while (pref < minLen && cpsA[pref] == cpsB[pref]) ++pref;
    size_t suff = 0;
    while (suff < minLen - pref && cpsA[lenA - 1 - suff] == cpsB[lenB - 1 - suff]) ++suff;
    return (maxLen - pref - suff) <= 1;
}

std::vector<CaptionMatchToken> extractCaptionMatchTokens(const std::string& s) {
    std::vector<CaptionMatchToken> out;
    size_t i = 0;
    std::string cur;
    size_t curStart = 0;
    size_t curEnd = 0;
    bool curSingleGrapheme = false;
    auto flush = [&]() {
        if (!cur.empty()) {
            out.push_back(CaptionMatchToken{ std::move(cur), curStart, curEnd });
            cur.clear();
        }
        curSingleGrapheme = false;
    };
    while (i < s.size()) {
        const size_t cpStart = i;
        const uint32_t cp = decodeUtf8Codepoint(s, i);
        if (isUnicodeCombiningMarkCp(cp) && !cur.empty()) {
            encodeUtf8Codepoint(cp, cur);
            curEnd = i;
        } else if (isSingleCharTokenizedCp(cp)) {
            flush();
            encodeUtf8Codepoint(cp, cur);
            curStart = cpStart;
            curEnd = i;
            curSingleGrapheme = true;
        } else if (cp >= 'A' && cp <= 'Z') {
            if (curSingleGrapheme) flush();
            if (cur.empty()) curStart = cpStart;
            cur.push_back(static_cast<char>(cp - 'A' + 'a'));
            curEnd = i;
        } else if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) {
            if (curSingleGrapheme) flush();
            if (cur.empty()) curStart = cpStart;
            cur.push_back(static_cast<char>(cp));
            curEnd = i;
        } else if (cp == '\'' && !cur.empty() && !curSingleGrapheme) {
            curEnd = i;
        } else if (cp >= 0x0080u && isUnicodeLetterCp(cp)) {
            if (curSingleGrapheme) flush();
            if (cur.empty()) curStart = cpStart;
            encodeUtf8Codepoint(toLowerCodepoint(cp), cur);
            curEnd = i;
        } else {
            flush();
        }
    }
    flush();
    return out;
}

std::vector<std::string> splitCaptionSentences(const std::string& text) {
    const std::string t = trimAscii(text);
    if (t.empty()) return {};
    std::vector<std::string> out;
    size_t segStart = 0;
    size_t i = 0;
    while (i < t.size()) {
        const size_t charPos = i;
        const uint32_t cp = decodeUtf8Codepoint(t, i);
        bool isSplit = false;
        size_t pieceEnd = i;
        if (cp == '\n' || cp == '\r') {
            pieceEnd = charPos;
            isSplit = true;
        } else if (cp == '.' || cp == '?' || cp == '!') {
            if (cp == '.' && isCommonAbbrevEndingAt(t, charPos)) continue;
            while (i < t.size()) {
                size_t peek = i;
                const uint32_t ncp = decodeUtf8Codepoint(t, peek);
                if (ncp == '!' || ncp == '?' || isClosingQuoteOrBracketCp(ncp)) {
                    i = peek;
                } else {
                    break;
                }
            }
            pieceEnd = i;
            if (i >= t.size() || t[i] == ' ' || t[i] == '\t' || t[i] == '\n' || t[i] == '\r') {
                isSplit = true;
            } else {
                size_t peek = i;
                const uint32_t nextCp = decodeUtf8Codepoint(t, peek);
                if (isCjkIdeographCp(nextCp) || isKanaCp(nextCp) || isHangulCp(nextCp)) {
                    isSplit = true;
                }
            }
        } else if (cp == 0x3002u || cp == 0xFF1Fu || cp == 0xFF01u || cp == 0x061Fu || cp == 0x06D4u || cp == 0x0964u) {
            while (i < t.size()) {
                size_t peek = i;
                const uint32_t ncp = decodeUtf8Codepoint(t, peek);
                if (ncp == 0x3002u || ncp == 0xFF1Fu || ncp == 0xFF01u || isClosingQuoteOrBracketCp(ncp)) {
                    i = peek;
                } else {
                    break;
                }
            }
            pieceEnd = i;
            isSplit = true;
        }
        if (isSplit) {
            std::string piece = trimAscii(t.substr(segStart, pieceEnd - segStart));
            if (hasCaptionSpokenToken(piece)) out.push_back(std::move(piece));
            while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\n' || t[i] == '\r')) ++i;
            segStart = i;
        }
    }
    if (segStart < t.size()) {
        std::string tail = trimAscii(t.substr(segStart));
        if (hasCaptionSpokenToken(tail)) out.push_back(std::move(tail));
    }
    return out;
}

} // namespace hoverdict
