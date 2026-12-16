#include "ocr/ocr_internal.h"

#include <cmath>
#include <set>

namespace hoverdict {

namespace {

using namespace ocr_detail;

std::string stripOuterForCompare(const std::string& s) {
    std::vector<std::pair<size_t, size_t>> spans;
    std::vector<uint32_t> cps;
    for (size_t pos = 0; pos < s.size(); ) {
        size_t b0 = pos;
        cps.push_back(decodeUtf8Codepoint(s, pos));
        spans.push_back({ b0, pos });
    }
    size_t l = 0, r = cps.size();
    while (l < r && isOuterWrapperCodepoint(cps[l])) ++l;
    while (r > l && isOuterWrapperCodepoint(cps[r - 1])) --r;
    return (l >= r) ? std::string{} : s.substr(spans[l].first, spans[r - 1].second - spans[l].first);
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
    if (dotPos + 1 < s.size() && isAsciiDigit(s[dotPos - 1]) && isAsciiDigit(s[dotPos + 1])) return true;
    if ((dotPos + 1 < s.size() && s[dotPos + 1] == '.') || s[dotPos - 1] == '.') return true;

    size_t start = dotPos;
    while (start > 0 && (isAsciiAlpha(s[start - 1]) || s[start - 1] == '.')) --start;
    std::string tok = toLowerAscii(s.substr(start, dotPos - start));
    if (tok.empty()) return false;
    if (tok.find('.') != std::string::npos) return true;
    // Number + unit at sentence end (e.g. "1.5s.", "10m.", "2x.") is NEVER a single-letter initial!
    if (start > 0 && isAsciiDigit(s[start - 1])) return false;
    if (tok.size() == 1 && isAsciiUpper(s[start])) return true;

    static const std::set<std::string> kAbbrevs = {
        "mr", "mrs", "ms", "dr", "prof", "sr", "jr", "st", "vs", "etc",
        "fig", "no", "vol", "pp", "al", "inc", "ltd", "corp", "co",
        "jan", "feb", "mar", "apr", "jun", "jul", "aug", "sep", "sept", "oct", "nov", "dec",
        "approx", "est", "dept", "govt", "min", "max", "sec", "tel", "ext", "eg", "ie",
        "vb", "vd", "bkz", "yy"
    };
    return kAbbrevs.count(tok) > 0;
}

bool isNonSentenceContinuationAfterDot(const std::string& s, size_t dotPos) {
    if (dotPos + 1 >= s.size() || s[dotPos] != '.' || s[dotPos + 1] != ' ') return false;
    size_t nextPos = dotPos + 1;
    while (nextPos < s.size() && s[nextPos] == ' ') ++nextPos;
    if (nextPos >= s.size()) return false;

    const unsigned char nb = static_cast<unsigned char>(s[nextPos]);
    // 1) Operators / punctuation / arrows (e.g. "o. →", "cr. /", "1.35. )") never start a new sentence
    if (nb == '/' || nb == ',' || nb == ';' || nb == ':' || nb == ')' || nb == ']' ||
        nb == '}' || nb == '=' || nb == '+' || nb == '|') return true;
    if (nb == 0xE2 && nextPos + 2 < s.size() &&
        static_cast<unsigned char>(s[nextPos + 1]) == 0x86 &&
        static_cast<unsigned char>(s[nextPos + 2]) == 0x92) return true; // →

    // Extract contiguous token immediately before '.'
    size_t pStart = dotPos;
    while (pStart > 0 && (isAsciiAlpha(s[pStart - 1]) || isAsciiDigit(s[pStart - 1]) ||
                          s[pStart - 1] == '_' || s[pStart - 1] == '/' || s[pStart - 1] == '\\')) {
        --pStart;
    }
    const std::string prevTok = s.substr(pStart, dotPos - pStart);

    // 2) Digit after ". " (e.g. OCR-misread decimal "o. 72", "l. 35", "0. 65", "v. 2"):
    //    only allow a sentence boundary when preceded by a real multi-letter word (e.g. "failed. 3 checks").
    if (isAsciiDigit(s[nextPos])) {
        size_t prevAlpha = 0;
        for (char ch : prevTok) if (isAsciiAlpha(ch)) ++prevAlpha;
        return prevAlpha < 2;
    }

    if (!isAsciiLower(s[nextPos])) return false;

    size_t nwEnd = nextPos;
    while (nwEnd < s.size() && (isAsciiAlpha(s[nwEnd]) || isAsciiDigit(s[nwEnd]) || s[nwEnd] == '_')) ++nwEnd;
    const std::string nextWord = s.substr(nextPos, nwEnd - nextPos);
    if (nextWord.empty()) return false;

    // 3) Known file extensions or TLDs after an OCR-split dot (e.g. "config. json", "ai_pipeline. cpp")
    static const std::set<std::string> kSplitExts = {
        "cpp", "hpp", "cc", "hh", "h", "c", "mm", "m", "py", "js", "ts", "tsx", "jsx",
        "json", "xml", "yaml", "yml", "toml", "ini", "md", "txt", "log", "exe", "dll",
        "so", "dylib", "png", "jpg", "jpeg", "wav", "pdf", "html", "css", "sh", "ps1",
        "bat", "inc", "hdict", "gguf", "com", "org", "net", "io", "dev", "ai", "gov", "edu"
    };
    if (kSplitExts.count(nextWord) > 0) return true;

    // 4) Code/member identifier before '.' followed by lowercase continuation (e.g. "cr. truncated", "aiRes. ok")
    if (!prevTok.empty()) {
        bool hasCodeCue = false;
        for (size_t k = 0; k < prevTok.size(); ++k) {
            char ch = prevTok[k];
            if (ch == '_' || ch == '/' || ch == '\\') { hasCodeCue = true; break; }
            if (k > 0 && isAsciiLower(prevTok[k - 1]) && isAsciiUpper(ch)) { hasCodeCue = true; break; }
        }
        if (hasCodeCue) return true;

        if (prevTok.size() <= 2) {
            std::string lo = toLowerAscii(prevTok);
            static const std::set<std::string> kShortWords = {
                "a", "i", "it", "up", "in", "on", "to", "so", "no", "me", "us", "go",
                "do", "be", "he", "we", "by", "at", "or", "of", "as", "is", "am", "an", "my", "ok"
            };
            if (kShortWords.count(lo) == 0) return true;
        }
    }

    // 5) Normally-capitalized Latin prose does not start a new sentence with a lowercase word
    //    (skip camelCase brands like "iOS"/"iPhone"/"macOS", and keep all-lowercase casual posts splittable).
    if (nextWord.size() >= 2 && isAsciiUpper(nextWord[1])) return false;
    size_t clauseStart = dotPos;
    while (clauseStart > 0) {
        char ch = s[clauseStart - 1];
        if (ch == '!' || ch == '?' || ch == '\n') break;
        if (ch == '.' && clauseStart < dotPos && !isAbbreviationEndingAt(s, clauseStart - 1)) {
            if (clauseStart < s.size() && s[clauseStart] == ' ') break;
        }
        --clauseStart;
    }
    for (size_t k = clauseStart; k < dotPos; ) {
        uint32_t cp = decodeUtf8Codepoint(s, k);
        if (isLatinLetterCp(cp)) return isUnicodeUpperCp(cp);
    }
    return false;
}

bool isInsideInlineBrackets(const std::string& s, size_t idx) {
    if (idx >= s.size()) return false;
    // Period directly before closing ')' / ']' (e.g. "(Second sentence.) Third.") is a valid boundary.
    if (idx + 1 < s.size() && (s[idx + 1] == ')' || s[idx + 1] == ']')) return false;

    std::vector<std::pair<uint32_t, size_t>> stack;
    for (size_t pos = 0; pos < idx; ) {
        size_t b0 = pos;
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (cp == '(' || cp == '[' || cp == 0xFF08 || cp == 0x3010) {
            stack.push_back({ cp, b0 });
        } else if (!stack.empty()) {
            uint32_t top = stack.back().first;
            if ((cp == ')' && top == '(') || (cp == ']' && top == '[') ||
                (cp == 0xFF09 && top == 0xFF08) || (cp == 0x3011 && top == 0x3010)) {
                stack.pop_back();
            }
        }
    }
    if (stack.empty()) return false;

    const uint32_t openCp = stack.back().first;
    const uint32_t closeCp = (openCp == '(') ? ')' : (openCp == '[') ? ']' : (openCp == 0xFF08 ? 0xFF09u : 0x3011u);
    const size_t openPos = stack.back().second;

    // Inline parenthetical: preceded by non-terminal prose words (e.g. "retry (cr. truncated / salvaged JSON)").
    size_t p = openPos;
    while (p > 0 && (s[p - 1] == ' ' || s[p - 1] == '\t')) --p;
    if (p == 0) return false;
    char prev = s[p - 1];
    if (prev == '.' || prev == '!' || prev == '?' || prev == '\n') return false;

    // If a matching closer exists later, never cleave the parenthetical; even if OCR dropped/misread the closer,
    // never terminate within 32 bytes of opening an inline '(' (e.g. "ratio ( o. 72 ...").
    int depth = 1;
    for (size_t pos = idx + 1; pos < s.size(); ) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (cp == openCp) ++depth;
        else if (cp == closeCp && --depth == 0) return true;
    }
    return (idx - openPos) <= 32;
}

size_t sentenceTerminatorLen(const std::string& s, size_t idx) {
    if (idx >= s.size()) return 0;
    unsigned char b0 = static_cast<unsigned char>(s[idx]);
    if (b0 == 0xE3 && idx + 2 < s.size() &&
        static_cast<unsigned char>(s[idx + 1]) == 0x80 &&
        static_cast<unsigned char>(s[idx + 2]) == 0x82) return 3;
    if (b0 == 0xEF && idx + 2 < s.size() && static_cast<unsigned char>(s[idx + 1]) == 0xBC) {
        unsigned char b2 = static_cast<unsigned char>(s[idx + 2]);
        if (b2 == 0x81 || b2 == 0x9F) return 3;
    }
    if (b0 == 0xD8 && idx + 1 < s.size() && static_cast<unsigned char>(s[idx + 1]) == 0x9F) return 2;

    char c = s[idx];
    if (c == '!' || c == '?') {
        if (idx + 1 >= s.size()) return 1;
        unsigned char next = static_cast<unsigned char>(s[idx + 1]);
        return (next == ' ' || next == '"' || next == '\'' || next == ')' || next == ']' || next >= 0x80) ? 1 : 0;
    }
    if (c == '.') {
        if (isAbbreviationEndingAt(s, idx)) return 0;
        if (idx + 1 < s.size()) {
            unsigned char next = static_cast<unsigned char>(s[idx + 1]);
            if (next != ' ' && next != '"' && next != '\'' && next != ')' &&
                next != ']' && next != '\n' && next < 0x80) return 0;
        }
        if (isNonSentenceContinuationAfterDot(s, idx)) return 0;
        if (isInsideInlineBrackets(s, idx)) return 0;
        return 1;
    }
    return 0;
}

bool linesHorizontallyCompatible(const RectI& a, const RectI& b, int avgLineH) {
    int overlapL = std::max(a.left, b.left), overlapR = std::min(a.right, b.right);
    if (overlapR > overlapL) {
        int minW = std::max(1, std::min(a.width(), b.width()));
        if ((overlapR - overlapL) >= minW * 0.25 || std::abs(a.left - b.left) <= avgLineH * 3) return true;
    }
    int cA = (a.left + a.right) / 2, cB = (b.left + b.right) / 2;
    return std::abs(cA - cB) <= std::max(a.width(), b.width()) / 2 + avgLineH;
}

bool shouldInsertSpaceBetween(const std::string& prevText, const std::string& nextText,
                              bool sameLine, const RectI* prevRect, const RectI* nextRect, int lineH) {
    if (prevText.empty() || nextText.empty()) return false;
    uint32_t prevCp = lastCodepoint(prevText), nextCp = firstCodepoint(nextText);
    bool prevCjk = isCjkIdeographCp(prevCp) || isKanaCp(prevCp) || isHangulCp(prevCp);
    bool nextCjk = isCjkIdeographCp(nextCp) || isKanaCp(nextCp) || isHangulCp(nextCp);
    if (isCjkOrFullwidthPunct(prevCp) || isCjkOrFullwidthPunct(nextCp)) return false;
    if (prevCjk && nextCjk) return false;
    if (prevCjk != nextCjk) {
        return sameLine && prevRect && nextRect &&
               (nextRect->left - prevRect->right) >= std::max(4, static_cast<int>(std::round(lineH * 0.26)));
    }
    // Rejoin tightly touching OCR-split dotted identifiers/filenames (e.g. "(cr." + "truncated", "config." + "json")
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
    if (isCjkDominantUtf8(joined)) {
        if (countUtf8Codepoints(joined) > 5) return false;
        for (size_t k = 0; k < joined.size(); ++k) if (sentenceTerminatorLen(joined, k) > 0) return false;
        return true;
    }
    if (joined.size() > 28 || trailingLineBreakHyphenLen(lb.words.back().text) > 0) return false;
    char lastCh = joined.back();
    if (lastCh == ',' || lastCh == ';' || lastCh == '.' || lastCh == '!' || lastCh == '?') return false;
    if (!isUnicodeUpperCp(firstCodepoint(lb.words.front().text))) return false;
    static const std::set<std::string> kProseTrail = {
        "the", "a", "an", "of", "to", "in", "on", "at", "by", "for", "with", "from",
        "and", "or", "but", "that", "which", "who", "as", "is", "are", "was", "were", "be"
    };
    return kProseTrail.count(toLowerAscii(cleanLookupToken(lb.words.back().text))) == 0;
}

bool isCompactMetricToken(const std::string& raw) {
    std::string t = stripOuterForCompare(trimAscii(raw));
    if (t.empty()) return false;
    size_t digits = 0;
    size_t i = 0;
    while (i < t.size()) {
        char c = t[i];
        if (isAsciiDigit(c)) { ++digits; ++i; continue; }
        if ((c == '.' || c == ',') && digits > 0 && i + 1 < t.size() && isAsciiDigit(t[i + 1])) { ++i; continue; }
        break;
    }
    if (digits == 0) return false;
    if (i == t.size()) return true;
    if (i + 1 == t.size()) {
        char suf = t[i];
        return suf == 'K' || suf == 'k' || suf == 'M' || suf == 'm' ||
               suf == 'B' || suf == 'b' || suf == '%' || suf == '+';
    }
    return false;
}

bool isRelativeAgeToken(const std::string& raw) {
    std::string t = stripOuterForCompare(trimAscii(raw));
    if (t.size() < 2 || t.size() > 4) return false;
    size_t i = 0;
    while (i < t.size() && isAsciiDigit(t[i])) ++i;
    if (i == 0 || i == t.size()) return false;
    std::string unit = toLowerAscii(t.substr(i));
    return unit == "s" || unit == "m" || unit == "h" || unit == "d" || unit == "w" || unit == "y" || unit == "mo";
}

bool isClockOrIsoDateToken(const std::string& raw) {
    std::string t = stripOuterForCompare(trimAscii(raw));
    if (t.size() < 4 || t.size() > 10) return false;
    // HH:MM or H:MM
    size_t col = t.find(':');
    if (col != std::string::npos && col >= 1 && col <= 2 && t.size() == col + 3) {
        bool ok = true;
        for (size_t i = 0; i < t.size(); ++i) if (i != col && !isAsciiDigit(t[i])) ok = false;
        if (ok) return true;
    }
    // YYYY-MM-DD or YYYY/MM/DD
    if (t.size() == 10 && (t[4] == '-' || t[4] == '/') && t[7] == t[4]) {
        bool ok = true;
        for (size_t i = 0; i < 10; ++i) if (i != 4 && i != 7 && !isAsciiDigit(t[i])) ok = false;
        if (ok) return true;
    }
    return false;
}

bool isMonthAbbrevToken(const std::string& raw) {
    std::string lo = toLowerAscii(stripOuterForCompare(trimAscii(raw)));
    static const std::set<std::string> kMonths = {
        "jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "sept", "oct", "nov", "dec"
    };
    return kMonths.count(lo) > 0;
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
    // Numbered list marker: "1.", "2.", "1)", "(1)"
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

bool lineLooksLikeUiChromeOrMetadata(const OcrLineBox& lb) {
    if (lb.words.empty()) return false;
    std::string lowJoined = toLowerAscii(trimAscii(joinLineWords(lb)));
    if (lowJoined.empty()) return false;

    // 1) Standalone web/social UI action links
    static const std::set<std::string> kUiActions = {
        "show more", "show less", "translate post", "show translation", "see more", "read more",
        "view more replies", "show this thread", "show replies", "reply", "repost", "like",
        "bookmark", "share", "copy link", "quote", "promoted", "sponsored", "ad",
        "follow", "following", "subscribe", "subscribed",
        "\xE6\x98\xBE\xE7\xA4\xBA\xE6\x9B\xB4\xE5\xA4\x9A", "\xE7\xBF\xBB\xE8\xAF\x91\xE5\xB8\x96\xE5\xAD\x90",
        "\xE6\x9F\xA5\xE7\x9C\x8B\xE7\xBF\xBB\xE8\xAF\x91", "\xE6\x9F\xA5\xE7\x9C\x8B\xE6\x9B\xB4\xE5\xA4\x9A"
    };
    if (kUiActions.count(lowJoined) > 0) return true;
    if (lowJoined.rfind("replying to @", 0) == 0) return true;

    bool hasAtHandle = false;
    bool hasMidSep = false;
    bool hasRelAge = false;
    bool hasClockOrDate = false;
    bool hasMonth = false;
    bool hasAmPm = false;
    int metricTokens = 0;
    int metricLabels = 0;
    int iconNoiseTokens = 0;
    int proseWordTokens = 0;

    static const std::set<std::string> kMetricLabels = {
        "views", "view", "likes", "like", "replies", "reply", "reposts", "repost",
        "retweets", "comments", "comment", "shares", "share", "bookmarks", "edited"
    };

    for (const auto& wb : lb.words) {
        const std::string& raw = wb.text;
        if (raw.empty()) continue;
        if (raw == "\xC2\xB7" || raw == "\xE2\x80\xA2" || raw == "|" || raw == "\xE2\x80\xA7") {
            hasMidSep = true;
            continue;
        }
        if (raw.find("\xC2\xB7") != std::string::npos || raw.find("\xE2\x80\xA2") != std::string::npos) {
            hasMidSep = true;
        }
        if (raw.size() >= 3 && raw[0] == '@' &&
            (isAsciiAlpha(raw[1]) || isAsciiDigit(raw[1]) || raw[1] == '_')) {
            hasAtHandle = true;
            continue;
        }
        if (isRelativeAgeToken(raw)) { hasRelAge = true; continue; }
        if (isClockOrIsoDateToken(raw)) { hasClockOrDate = true; continue; }
        std::string lo = toLowerAscii(stripOuterForCompare(trimAscii(raw)));
        if (lo == "am" || lo == "pm") { hasAmPm = true; continue; }
        if (isMonthAbbrevToken(raw)) { hasMonth = true; continue; }
        if (isCompactMetricToken(raw)) { ++metricTokens; continue; }
        if (kMetricLabels.count(lo) > 0) { ++metricLabels; continue; }

        size_t cps = countUtf8Codepoints(raw);
        if (cps == 1 && !isCjkIdeographCp(firstCodepoint(raw))) {
            ++iconNoiseTokens;
        } else {
            ++proseWordTokens;
        }
    }

    // 2) Social author / handle header line (e.g. "Alice @alice · 4h", "@handle · Dec 9")
    if (hasAtHandle && (hasMidSep || hasRelAge || hasMonth || hasClockOrDate || lb.words.size() == 1)) {
        return true;
    }
    // 3) Timestamp / date / views metadata bar (e.g. "2:15 PM · Dec 9, 2026 · 14.2K Views")
    if (hasClockOrDate && (hasMidSep || hasAmPm || hasMonth || metricLabels > 0 || proseWordTokens == 0)) {
        return true;
    }
    // 4) Engagement / metric counter bar (e.g. "12 45 230 15K", "Q 12 45 890 15K")
    if (metricTokens >= 2 && proseWordTokens == 0 && (metricTokens + metricLabels + iconNoiseTokens) <= 8) {
        return true;
    }
    return false;
}

} // namespace

bool textLooksLikeSentenceContext(const std::string& sentence, const std::string& word, bool checkOcrGarbled) {
    std::string trimmed = trimAscii(sentence);
    if (trimmed.empty() || (checkOcrGarbled && looksLikeGarbledOcrText(trimmed))) return false;

    std::string cleanSent = stripOuterForCompare(trimmed);
    std::string cleanWord = stripOuterForCompare(trimAscii(word));
    if (cleanSent.empty()) return false;
    if (!cleanWord.empty()) {
        const bool trMode = hasTurkishSpecificChars(cleanSent) || hasTurkishSpecificChars(cleanWord);
        if (toLowerUtf8(cleanSent, trMode) == toLowerUtf8(cleanWord, trMode)) return false;
    }

    bool hasCodeMathOp = false;
    bool hasParenPair = (trimmed.find('(') != std::string::npos && trimmed.find(')') != std::string::npos);
    for (size_t pos = 0; pos < trimmed.size(); ) {
        uint32_t cp = decodeUtf8Codepoint(trimmed, pos);
        if (cp == '=' || cp == ';' || isMathOperatorOrNotationCp(cp)) { hasCodeMathOp = true; break; }
    }
    if (hasCodeMathOp && (trimmed.size() >= 8 || hasParenPair)) return true;

    if (isCjkDominantUtf8(cleanSent)) {
        size_t nonWsCps = 0;
        bool hasCjkPunct = false;
        for (size_t pos = 0; pos < trimmed.size(); ) {
            uint32_t cp = decodeUtf8Codepoint(trimmed, pos);
            if (cp > 0x20 && cp != 0x3000) ++nonWsCps;
            if (cp == 0x3002 || cp == 0xFF01 || cp == 0xFF1F || cp == 0xFF0C || cp == 0xFF1B ||
                cp == '.' || cp == '!' || cp == '?' || cp == ',') hasCjkPunct = true;
        }
        if (hasCjkPunct && nonWsCps >= 5) return true;
        const size_t sentCps = countUtf8Codepoints(cleanSent);
        const size_t wordCps = countUtf8Codepoints(cleanWord);
        return nonWsCps >= 6 && sentCps >= wordCps + 3;
    }

    std::vector<std::string> toks;
    for (size_t i = 0; i < trimmed.size(); ) {
        while (i < trimmed.size() && static_cast<unsigned char>(trimmed[i]) <= 0x20) ++i;
        if (i >= trimmed.size()) break;
        size_t s = i;
        while (i < trimmed.size() && static_cast<unsigned char>(trimmed[i]) > 0x20) ++i;
        toks.push_back(trimmed.substr(s, i - s));
    }
    if (toks.size() <= 1) return false;

    bool hasEndPunct = false;
    size_t endIdx = trimmed.size();
    while (endIdx > 0 && (trimmed[endIdx - 1] == '"' || trimmed[endIdx - 1] == '\'' ||
                          trimmed[endIdx - 1] == ')' || trimmed[endIdx - 1] == ']')) --endIdx;
    if (endIdx > 0) {
        if (endIdx >= 2 && static_cast<unsigned char>(trimmed[endIdx - 2]) == 0xD8 &&
            static_cast<unsigned char>(trimmed[endIdx - 1]) == 0x9F) {
            hasEndPunct = true;
        } else if (trimmed[endIdx - 1] == '!' || trimmed[endIdx - 1] == '?') {
            hasEndPunct = true;
        } else if (trimmed[endIdx - 1] == '.' && !(endIdx >= 2 && trimmed[endIdx - 2] == '.') &&
                   !isAbbreviationEndingAt(trimmed, endIdx - 1)) {
            hasEndPunct = true;
        }
    }

    bool hasClausePunct = false;
    for (size_t i = 0; i < trimmed.size(); ++i) {
        if (trimmed[i] == ',' || trimmed[i] == ';' ||
            (trimmed[i] == ':' && i + 1 < trimmed.size() && trimmed[i + 1] == ' ')) {
            hasClausePunct = true;
            break;
        }
    }
    if (toks.size() == 2) return hasEndPunct;
    if (toks.size() == 3) return hasEndPunct || hasClausePunct;

    if (!hasEndPunct && !hasClausePunct) {
        int casedAlphaWords = 0, upperStartWords = 0;
        bool hasProseGrammarWord = false;
        static const std::set<std::string> kProseWords = {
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
            if (kProseWords.count(toLowerAscii(cl)) > 0) hasProseGrammarWord = true;
        }
        if (casedAlphaWords >= 4 && upperStartWords == casedAlphaWords && !hasProseGrammarWord) return false;
    }
    return true;
}

namespace ocr_detail {

void extractParagraphAndSentence(const std::vector<OcrLineBox>& lines,
                                 int bestLine, int bestWord, int cjkSpanStart, int cjkSpanEnd,
                                 bool groupedCjk, int cursorX, int cursorY,
                                 const WordExistsFn& isKnownWord, OcrHit& hit) {
    std::vector<int> order(lines.size());
    for (size_t i = 0; i < lines.size(); ++i) order[i] = static_cast<int>(i);
    std::sort(order.begin(), order.end(), [&](int a, int b) {
        int cyA = (lines[a].screenRect.top + lines[a].screenRect.bottom) / 2;
        int cyB = (lines[b].screenRect.top + lines[b].screenRect.bottom) / 2;
        int minH = std::max(8, std::min(lines[a].screenRect.height(), lines[b].screenRect.height()));
        return (std::abs(cyA - cyB) > minH / 2) ? (cyA < cyB) : (lines[a].screenRect.left < lines[b].screenRect.left);
    });

    int bestPos = 0;
    for (int i = 0; i < static_cast<int>(order.size()); ++i) if (order[i] == bestLine) { bestPos = i; break; }

    const int baseH = std::max(10, lines[bestLine].screenRect.height());
    RectI paraBounds = lines[bestLine].screenRect;
    std::vector<int> cluster{ bestLine };
    const bool baseIsMath = lineHasMathGlyphs(lines[bestLine]);
    const bool baseIsShortMenu = lineLooksLikeShortUiMenuItem(lines[bestLine]);
    const bool baseStartsBullet = lineStartsWithListBullet(lines[bestLine]);

    // Estimate the paragraph's tight intra-line spacing from the nearest compatible line directly
    // above or below `bestLine` so a sudden paragraph/header/footer gap jump stops expansion cleanly.
    int localLineGap = -1;
    for (int dir : { -1, +1 }) {
        for (int i = bestPos + dir; i >= 0 && i < static_cast<int>(order.size()); i += dir) {
            int idx = order[i];
            const RectI& r = lines[idx].screenRect;
            int vgap = (dir < 0) ? (lines[bestLine].screenRect.top - r.bottom)
                                 : (r.top - lines[bestLine].screenRect.bottom);
            if (vgap < -static_cast<int>(baseH * 0.30)) continue;
            if (vgap > static_cast<int>(baseH * 0.65)) break;
            double ratio = static_cast<double>(std::max(8, r.height())) / baseH;
            bool mathPair = baseIsMath || lineHasMathGlyphs(lines[idx]);
            if (ratio < (mathPair ? 0.52 : 0.65) || ratio > (mathPair ? 1.90 : 1.35)) continue;
            if (!linesHorizontallyCompatible(paraBounds, r, baseH)) continue;
            if (isGarbledOcrLine(lines[idx]) || lineLooksLikeUiChromeOrMetadata(lines[idx])) break;
            if (dir > 0 && lineStartsWithListBullet(lines[idx])) break;
            if (dir < 0 && baseStartsBullet) break;
            if (vgap >= 0 && (localLineGap < 0 || vgap < localLineGap)) localLineGap = vgap;
            break;
        }
    }

    auto expandDir = [&](int step, size_t maxCluster) {
        if (step < 0 && baseStartsBullet) return;
        RectI anchor = lines[bestLine].screenRect;
        for (int i = bestPos + step; i >= 0 && i < static_cast<int>(order.size()); i += step) {
            int idx = order[i];
            const RectI& r = lines[idx].screenRect;
            double ratio = static_cast<double>(std::max(8, r.height())) / baseH;
            bool mathPair = baseIsMath || lineHasMathGlyphs(lines[idx]);
            if (ratio < (mathPair ? 0.52 : 0.65) || ratio > (mathPair ? 1.90 : 1.35)) continue;

            int vgap = (step < 0) ? (anchor.top - r.bottom) : (r.top - anchor.bottom);
            const int maxVgap = static_cast<int>(baseH * (mathPair ? 1.25 : 1.05));
            if (vgap > maxVgap) break;
            if (vgap < -static_cast<int>(baseH * 0.30)) continue;
            if (!linesHorizontallyCompatible(paraBounds, r, baseH)) continue;
            if (!mathPair && localLineGap >= 0 &&
                vgap > std::max(static_cast<int>(baseH * 0.72), localLineGap * 2 + 4)) {
                break;
            }
            if (isGarbledOcrLine(lines[idx])) break;
            if (lineLooksLikeUiChromeOrMetadata(lines[idx])) break;
            if (baseIsShortMenu && vgap >= static_cast<int>(baseH * 0.35) && lineLooksLikeShortUiMenuItem(lines[idx])) break;

            const bool curStartsBullet = lineStartsWithListBullet(lines[idx]);
            if (step > 0 && curStartsBullet) break;

            if (step < 0) { cluster.insert(cluster.begin(), idx); paraBounds.top = std::min(paraBounds.top, r.top); }
            else          { cluster.push_back(idx);               paraBounds.bottom = std::max(paraBounds.bottom, r.bottom); }
            paraBounds.left = std::min(paraBounds.left, r.left);
            paraBounds.right = std::max(paraBounds.right, r.right);
            anchor = r;
            if (step < 0 && curStartsBullet) break;
            if (cluster.size() >= maxCluster) break;
        }
    };
    expandDir(-1, 10);
    expandDir(+1, 14);
    hit.paragraphRect = paraBounds;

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

    auto setTargetSpan = [&](size_t baseOff, const std::string& container) {
        size_t sub = container.find(hit.word);
        if (sub != std::string::npos) { targetStart = baseOff + sub; targetLen = hit.word.size(); }
        else { targetStart = baseOff; targetLen = container.size(); }
    };

    for (size_t ci = 0; ci < cluster.size(); ++ci) {
        int li = cluster[ci];
        const auto& line = lines[li];
        if (line.words.empty()) continue;
        const int lineH = std::max(8, line.screenRect.height());
        const bool curJoinsFromPrev = joins[ci].active;
        const bool nextJoins = (ci + 1 < cluster.size() && joins[ci + 1].active);

        for (int wi = 0; wi < static_cast<int>(line.words.size()); ++wi) {
            if (nextJoins && wi == joins[ci + 1].standaloneHyphenIdx) continue;
            if (curJoinsFromPrev && wi == 0) {
                if (joins[ci].keepHyphen) paragraph.push_back('-');
                paragraph += line.words[0].text;
                lastEmittedText = line.words[0].text; lastEmittedRect = line.words[0].screenRect;
                lastEmittedLine = li; lastWasDecimalDot = false;
                if (li == bestLine && wi == bestWord) joinedContainsTarget = true;
                if (joinedContainsTarget && joinedTokStart != std::string::npos) {
                    std::string combinedRaw = paragraph.substr(joinedTokStart);
                    if (joins[ci].isMultiPartCompound && !hit.word.empty()) {
                        setTargetSpan(joinedTokStart, combinedRaw);
                    } else {
                        std::string combinedClean = cleanLookupToken(combinedRaw);
                        if (!combinedClean.empty()) {
                            hit.rawToken = combinedRaw;
                            hit.word = combinedClean;
                            setTargetSpan(joinedTokStart, combinedRaw);
                        }
                    }
                    joinedContainsTarget = false;
                }
                joinedTokStart = std::string::npos;
                continue;
            }

            const std::string* nextPtr = (wi + 1 < static_cast<int>(line.words.size())) ? &line.words[wi + 1].text : nullptr;
            std::string emitTok = (nextJoins && wi == joins[ci + 1].prevWordIdx) ? joins[ci + 1].prevStem : line.words[wi].text;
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
            size_t tokStart = paragraph.size();
            if (crossedLine && !paragraph.empty()) {
                lineBreakMarks.push_back({ insertedSpace ? spacePos : tokStart, insertedSpace });
            }
            paragraph += emitTok;
            lastEmittedText = emitTok; lastEmittedRect = line.words[wi].screenRect;
            lastEmittedLine = li; lastWasDecimalDot = isDecimalDot;

            if (nextJoins && wi == joins[ci + 1].prevWordIdx) {
                joinedTokStart = tokStart;
                joinedContainsTarget = (li == bestLine && (wi == bestWord || bestWord == joins[ci + 1].standaloneHyphenIdx));
                continue;
            }
            if (li == bestLine) {
                if (groupedCjk) {
                    if (wi == cjkSpanStart) targetStart = tokStart;
                    if (wi == cjkSpanEnd && targetStart != std::string::npos) targetLen = paragraph.size() - targetStart;
                } else if (wi == bestWord) {
                    setTargetSpan(tokStart, emitTok);
                }
            }
        }
    }

    if (paragraph.empty() || targetStart == std::string::npos) {
        hit.sentence = hit.rawToken; hit.wordOffsetInSentence = 0; hit.wordLenInSentence = hit.word.size();
        return;
    }

    size_t sentStart = 0;
    for (size_t i = targetStart; i > 0; --i) {
        size_t idx = i - 1, tlen = sentenceTerminatorLen(paragraph, idx);
        if (tlen > 0 && idx + tlen <= targetStart) {
            size_t cand = idx + tlen;
            while (cand < targetStart && (paragraph[cand] == ' ' || paragraph[cand] == '"' ||
                   paragraph[cand] == '\'' || paragraph[cand] == ')' || paragraph[cand] == ']')) ++cand;
            sentStart = cand;
            break;
        }
    }
    size_t sentEnd = paragraph.size();
    for (size_t i = targetStart + targetLen; i < paragraph.size(); ++i) {
        size_t tlen = sentenceTerminatorLen(paragraph, i);
        if (tlen > 0) {
            sentEnd = i + tlen;
            if (sentEnd < paragraph.size() && (paragraph[sentEnd] == '"' || paragraph[sentEnd] == '\'')) ++sentEnd;
            break;
        }
    }

    // Strip a leading standalone list-bullet prefix (e.g. "• ", "- ", "* ") before `targetStart`
    if (sentStart == 0 && targetStart > 0) {
        size_t b = 0;
        uint32_t firstCp = decodeUtf8Codepoint(paragraph, b);
        const bool isBulletCp = (firstCp == '-' || firstCp == '*' || firstCp == 0x2022 || firstCp == 0x25AA ||
                                 firstCp == 0x25B8 || firstCp == 0x25E6 || firstCp == 0x25CF ||
                                 firstCp == 0x2023 || firstCp == 0x2043);
        if (isBulletCp && b < targetStart && paragraph[b] == ' ') {
            while (b < targetStart && paragraph[b] == ' ') ++b;
            if (b <= targetStart) sentStart = b;
        }
    }

    hit.sentenceTruncated = false;
    constexpr size_t kMaxSentenceChars = 340;
    if (sentEnd - sentStart > kMaxSentenceChars) {
        hit.sentenceTruncated = true;
        size_t newStart = (targetStart > 140) ? std::max(sentStart, targetStart - 140) : sentStart;
        while (newStart < targetStart && (static_cast<unsigned char>(paragraph[newStart]) & 0xC0) == 0x80) ++newStart;
        if (newStart > sentStart) {
            size_t sp = paragraph.find(' ', newStart);
            if (sp != std::string::npos && sp < targetStart) newStart = sp + 1;
        }
        size_t newEnd = std::min(sentEnd, newStart + kMaxSentenceChars);
        while (newEnd > targetStart + targetLen && newEnd < paragraph.size() &&
               (static_cast<unsigned char>(paragraph[newEnd]) & 0xC0) == 0x80) --newEnd;
        if (newEnd < sentEnd) {
            size_t sp = paragraph.rfind(' ', newEnd);
            if (sp != std::string::npos && sp > targetStart + targetLen) newEnd = sp;
        }
        sentStart = newStart; sentEnd = newEnd;
    }

    hit.sentence = paragraph.substr(sentStart, sentEnd - sentStart);
    hit.paragraphContext.clear();
    if (paragraph.size() > hit.sentence.size()) {
        constexpr size_t kMaxParaCtx = 640;
        if (paragraph.size() <= kMaxParaCtx) {
            hit.paragraphContext = paragraph;
        } else {
            size_t pStart = (targetStart > 260) ? (targetStart - 260) : 0;
            while (pStart < targetStart && (static_cast<unsigned char>(paragraph[pStart]) & 0xC0) == 0x80) ++pStart;
            if (pStart > 0) {
                size_t sp = paragraph.find(' ', pStart);
                if (sp != std::string::npos && sp < targetStart) pStart = sp + 1;
            }
            size_t pEnd = std::min(paragraph.size(), pStart + kMaxParaCtx);
            while (pEnd > targetStart + targetLen && pEnd < paragraph.size() &&
                   (static_cast<unsigned char>(paragraph[pEnd]) & 0xC0) == 0x80) --pEnd;
            if (pEnd < paragraph.size()) {
                size_t sp = paragraph.rfind(' ', pEnd);
                if (sp != std::string::npos && sp > targetStart + targetLen) pEnd = sp;
            }
            hit.paragraphContext = paragraph.substr(pStart, pEnd - pStart);
        }
    }
    hit.sentenceLines.clear();
    if (!lineBreakMarks.empty() && sentEnd > sentStart) {
        std::string withLines;
        withLines.reserve(sentEnd - sentStart + lineBreakMarks.size());
        size_t cursor = sentStart;
        bool hasAnyBreak = false;
        for (const auto& m : lineBreakMarks) {
            if (m.pos <= sentStart || m.pos >= sentEnd) continue;
            if (m.replacesSpace && m.pos + 1 >= sentEnd) continue;
            if (m.pos < cursor) continue;
            withLines.append(paragraph, cursor, m.pos - cursor);
            withLines.push_back('\n');
            cursor = m.replacesSpace ? (m.pos + 1) : m.pos;
            hasAnyBreak = true;
        }
        if (hasAnyBreak) {
            if (cursor < sentEnd) withLines.append(paragraph, cursor, sentEnd - cursor);
            hit.sentenceLines = std::move(withLines);
        }
    }
    hit.wordOffsetInSentence = targetStart - sentStart;
    hit.wordLenInSentence = targetLen;
    hit.hasSentenceContext = textLooksLikeSentenceContext(hit.sentence, hit.word);

    // Collect concise nearby UI/scene text clues outside the clustered paragraph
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
        if (clusterSet.count(li) > 0 || lines[li].words.empty() || isGarbledOcrLine(lines[li])) continue;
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

bool hasSuspiciousOcrSentenceBoundary(const OcrHit& hit) {
    if (!hit.hasSentenceContext || hit.sentence.empty()) return false;
    if (hit.sentenceTruncated) return true;

    const std::string s = trimAscii(hit.sentence);
    if (s.empty()) return false;

    // 1) Unbalanced parentheses or brackets (e.g. "... ratio ( o." or "truncated / salvaged JSON) plus ...")
    int paren = 0, square = 0, fullParen = 0, fullBracket = 0;
    for (size_t pos = 0; pos < s.size(); ) {
        const size_t b0 = pos;
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (cp == '(') ++paren;
        else if (cp == ')') {
            // Allow leading list-item markers like "1) ..." or "a) ..." at the very start
            if (paren == 0 && b0 >= 1 && b0 <= 2 &&
                (isAsciiDigit(s[0]) || (b0 == 1 && isAsciiAlpha(s[0]))) &&
                pos < s.size() && s[pos] == ' ') {
                continue;
            }
            if (--paren < 0) return true;
        } else if (cp == '[') ++square;
        else if (cp == ']') { if (--square < 0) return true; }
        else if (cp == 0xFF08) ++fullParen;
        else if (cp == 0xFF09) { if (--fullParen < 0) return true; }
        else if (cp == 0x3010) ++fullBracket;
        else if (cp == 0x3011) { if (--fullBracket < 0) return true; }
    }
    if (paren != 0 || square != 0 || fullParen != 0 || fullBracket != 0) return true;

    // 2) Dangling leading or trailing punctuation / connectors (clear mid-sentence chop)
    const char firstCh = s.front();
    if (firstCh == ')' || firstCh == ']' || firstCh == '}' || firstCh == ',' ||
        firstCh == ';' || firstCh == ':' || firstCh == '/') return true;

    const char lastCh = s.back();
    if (lastCh == '(' || lastCh == '[' || lastCh == '{' || lastCh == ',' ||
        lastCh == ';' || lastCh == ':' || lastCh == '/' || lastCh == '+') return true;
    if (s.size() >= 3 &&
        ((static_cast<unsigned char>(s[s.size() - 3]) == 0xE2 &&
          static_cast<unsigned char>(s[s.size() - 2]) == 0x86 &&
          static_cast<unsigned char>(s[s.size() - 1]) == 0x92) || // →
         (static_cast<unsigned char>(s[s.size() - 3]) == 0xE2 &&
          static_cast<unsigned char>(s[s.size() - 2]) == 0x80 &&
          static_cast<unsigned char>(s[s.size() - 1]) == 0x94))) { // —
        return true;
    }

    // 3) Dangling single-letter lowercase OCR fragment + '.' at end (e.g. "( o.", " l.")
    if (lastCh == '.' && s.size() >= 3 && isAsciiLower(s[s.size() - 2])) {
        char before = s[s.size() - 3];
        if (before == ' ' || before == '(' || before == '[') return true;
    }

    // 4) Paragraph context shows OCR sliced mid-sentence at front or back
    if (!hit.paragraphContext.empty() && hit.paragraphContext.size() > s.size()) {
        size_t posInPara = hit.paragraphContext.find(s);
        if (posInPara != std::string::npos) {
            bool hasPrefix = false;
            for (size_t i = 0; i < posInPara; ++i) {
                if (static_cast<unsigned char>(hit.paragraphContext[i]) > 0x20) { hasPrefix = true; break; }
            }
            if (hasPrefix && isAsciiLower(firstCh) && !(s.size() >= 2 && isAsciiUpper(s[1]))) {
                return true;
            }
            bool hasSuffix = false;
            for (size_t i = posInPara + s.size(); i < hit.paragraphContext.size(); ++i) {
                if (static_cast<unsigned char>(hit.paragraphContext[i]) > 0x20) { hasSuffix = true; break; }
            }
            if (hasSuffix) {
                size_t endIdx = s.size();
                while (endIdx > 0 && (s[endIdx - 1] == '"' || s[endIdx - 1] == '\'' ||
                                      s[endIdx - 1] == ')' || s[endIdx - 1] == ']')) --endIdx;
                bool endsClean = false;
                if (endIdx > 0) {
                    char ec = s[endIdx - 1];
                    if (ec == '.' || ec == '!' || ec == '?') endsClean = true;
                    else if (endIdx >= 3 &&
                             ((static_cast<unsigned char>(s[endIdx - 3]) == 0xE3 &&
                               static_cast<unsigned char>(s[endIdx - 2]) == 0x80 &&
                               static_cast<unsigned char>(s[endIdx - 1]) == 0x82) ||
                              (static_cast<unsigned char>(s[endIdx - 3]) == 0xEF &&
                               static_cast<unsigned char>(s[endIdx - 2]) == 0xBC &&
                               (static_cast<unsigned char>(s[endIdx - 1]) == 0x81 ||
                                static_cast<unsigned char>(s[endIdx - 1]) == 0x9F)))) {
                        endsClean = true;
                    }
                }
                if (!endsClean) return true;
            }
        }
    }
    return false;
}

} // namespace hoverdict
