#include "ocr/ocr_internal.h"

#include <algorithm>
#include <cstring>
#include <set>
#include <utility>
#include <vector>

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

// Disambiguates a standalone single uppercase ASCII letter + '.' (e.g. "J. R. R. Tolkien", "Arthur C. Clarke")
// from a sentence ending with a single-letter designator/grade/key/vitamin ("Vitamin C. It reduced...",
// "Appendix A. The proof...", "Grade B. Later...", "Press Q. This closes...").
bool isSingleUpperInitialAt(const std::string& s, size_t letterPos, size_t dotPos) {
    const size_t afterClose = skipClosingQuotesAndBrackets(s, dotPos + 1);
    size_t nextPos = afterClose;
    while (nextPos < s.size() && s[nextPos] == ' ') ++nextPos;
    // At the very end of text (or before non-space), a bare single capital letter + '.' terminates the clause.
    if (nextPos >= s.size() || nextPos == afterClose) return false;

    // Extract word immediately before `letterPos` (if any)
    std::string prevWordLow;
    bool prevEndedWithInitialDot = false;
    bool prevWasCapitalizedWord = false;
    if (letterPos > 0) {
        size_t p = letterPos;
        while (p > 0 && (s[p - 1] == ' ' || s[p - 1] == '\t' || s[p - 1] == '(' || s[p - 1] == '[')) --p;
        if (p > 0 && s[p - 1] == '.') {
            prevEndedWithInitialDot = true;
            --p;
        }
        size_t wEnd = p;
        while (p > 0 && isAsciiAlpha(s[p - 1])) --p;
        if (wEnd > p) {
            prevWasCapitalizedWord = isAsciiUpper(s[p]);
            prevWordLow = toLowerAscii(s.substr(p, wEnd - p));
        }
    }

    static const std::set<std::string> kTitlePrefixes = {
        "mr", "mrs", "ms", "dr", "prof", "sr", "jr", "st", "rev", "sir",
        "gen", "col", "maj", "capt", "lt", "sgt", "sen", "rep", "gov", "pres", "hon"
    };
    if (kTitlePrefixes.count(prevWordLow) > 0) return true;
    if (prevEndedWithInitialDot && prevWordLow.size() == 1) return true;
    if (letterPos > 0 && (s[letterPos - 1] == '+' || s[letterPos - 1] == '-')) return false;

    size_t nwEnd = nextPos;
    while (nwEnd < s.size() && isAsciiAlpha(s[nwEnd])) ++nwEnd;
    if (nwEnd <= nextPos) {
        size_t p = nextPos;
        uint32_t ncp = decodeUtf8Codepoint(s, p);
        return isUnicodeLetterCp(ncp) && isUnicodeUpperCp(ncp) && prevWasCapitalizedWord;
    }
    if (!isAsciiUpper(s[nextPos])) return false;
    // Followed by another single-letter initial (e.g. "A. M. Turing", "J. R. R. Tolkien")
    if (nwEnd - nextPos == 1 && nwEnd < s.size() && s[nwEnd] == '.') return true;

    return prevWasCapitalizedWord;
}

bool isAbbreviationEndingAt(const std::string& s, size_t dotPos) {
    if (dotPos == 0 || dotPos >= s.size() || s[dotPos] != '.') return false;
    if (dotPos + 1 < s.size() && isAsciiDigit(s[dotPos - 1]) && isAsciiDigit(s[dotPos + 1])) return true;
    // Non-final dots of ".." / "..." never split; let the final dot reach continuation/bracket checks.
    if (dotPos + 1 < s.size() && s[dotPos + 1] == '.') return true;
    if (s[dotPos - 1] == '.') return false;

    size_t start = dotPos;
    while (start > 0 && (isAsciiAlpha(s[start - 1]) || s[start - 1] == '.')) --start;
    std::string tok = toLowerAscii(s.substr(start, dotPos - start));
    if (tok.empty()) return false;
    if (tok.find('.') != std::string::npos) return true;
    // Number + unit at sentence end (e.g. "1.5s.", "10m.", "2x.") is NEVER a single-letter initial!
    if (start > 0 && isAsciiDigit(s[start - 1])) return false;
    if (tok.size() == 1 && isAsciiUpper(s[start])) {
        return isSingleUpperInitialAt(s, start, dotPos);
    }

    static const std::set<std::string> kAbbrevs = {
        "mr", "mrs", "ms", "dr", "prof", "sr", "jr", "st", "vs", "etc",
        "fig", "figs", "no", "nr", "vol", "vols", "pp", "al", "inc", "ltd", "corp", "co",
        "jan", "feb", "mar", "apr", "jun", "jul", "aug", "sep", "sept", "oct", "nov", "dec",
        "approx", "est", "dept", "govt", "min", "max", "sec", "tel", "ext", "eg", "ie",
        "esp", "mech", "cf", "eq", "eqs", "ch", "chap", "ref", "refs", "ed", "eds",
        "trans", "rev", "univ", "assn", "op", "cit", "viz", "ca", "fl",
        "tech", "phys", "chem", "biol", "math", "stat", "proc", "intl", "natl",
        // Turkish, German, French, Spanish, Italian common prose abbreviations
        "vb", "vd", "bkz", "yy",
        "bzw", "abb", "vgl", "kap", "abs", "abschn", "str", "mio", "mrd",
        "inkl", "exkl", "zzgl", "evtl", "ggf", "usw", "sog", "allg", "bd", "hrsg",
        "env", "av", "pag", "pags", "num", "art", "arts", "dir", "srta", "dra", "ver"
    };
    return kAbbrevs.count(tok) > 0;
}

bool isNonSentenceContinuationAfterDot(const std::string& s, size_t termEndPos, size_t punctPos) {
    const size_t afterClose = skipClosingQuotesAndBrackets(s, termEndPos);
    const bool hadClosingWrapper = (afterClose > termEndPos);
    if (afterClose >= s.size() || s[afterClose] != ' ') return false;
    size_t nextPos = afterClose + 1;
    while (nextPos < s.size() && s[nextPos] == ' ') ++nextPos;
    if (nextPos >= s.size()) return false;

    const unsigned char nb = static_cast<unsigned char>(s[nextPos]);
    if (nb == '/' || nb == ',' || nb == ';' || nb == ':' || nb == ')' || nb == ']' ||
        nb == '}' || nb == '=' || nb == '+' || nb == '|') return true;
    if (nb == 0xE2 && nextPos + 2 < s.size() &&
        static_cast<unsigned char>(s[nextPos + 1]) == 0x86 &&
        static_cast<unsigned char>(s[nextPos + 2]) == 0x92) return true; // →

    size_t pStart = punctPos;
    while (pStart > 0 && s[pStart - 1] == '.') --pStart;
    const size_t tokEnd = pStart;
    while (pStart > 0 && (isAsciiAlpha(s[pStart - 1]) || isAsciiDigit(s[pStart - 1]) ||
                          s[pStart - 1] == '_' || s[pStart - 1] == '/' || s[pStart - 1] == '\\')) {
        --pStart;
    }
    const std::string prevTok = s.substr(pStart, tokEnd - pStart);

    if (!hadClosingWrapper && tokEnd == punctPos && isAsciiDigit(s[nextPos])) {
        if (tokEnd > 0 && static_cast<unsigned char>(s[tokEnd - 1]) >= 0x80) {
            size_t b = tokEnd - 1;
            while (b > 0 && (static_cast<unsigned char>(s[b]) & 0xC0) == 0x80) --b;
            size_t p = b;
            if (isUnicodeLetterCp(decodeUtf8Codepoint(s, p))) return false;
        }
        size_t prevAlpha = 0;
        for (char ch : prevTok) if (isAsciiAlpha(ch)) ++prevAlpha;
        return prevAlpha < 2;
    }

    if (!isAsciiLower(s[nextPos])) return false;

    size_t nwEnd = nextPos;
    while (nwEnd < s.size() && (isAsciiAlpha(s[nwEnd]) || isAsciiDigit(s[nwEnd]) || s[nwEnd] == '_')) ++nwEnd;
    const std::string nextWord = s.substr(nextPos, nwEnd - nextPos);
    if (nextWord.empty()) return false;

    static const std::set<std::string> kSplitExts = {
        "cpp", "hpp", "cc", "hh", "h", "c", "mm", "m", "py", "js", "ts", "tsx", "jsx",
        "json", "xml", "yaml", "yml", "toml", "ini", "md", "txt", "log", "exe", "dll",
        "so", "dylib", "png", "jpg", "jpeg", "wav", "pdf", "html", "css", "sh", "ps1",
        "bat", "inc", "hdict", "gguf", "com", "org", "net", "io", "dev", "ai", "gov", "edu"
    };
    if (!hadClosingWrapper && tokEnd == punctPos && !prevTok.empty() && kSplitExts.count(nextWord) > 0) return true;

    if (!hadClosingWrapper && tokEnd == punctPos && !prevTok.empty()) {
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

    if (nextWord.size() >= 2 && isAsciiUpper(nextWord[1])) return false;
    size_t clauseStart = afterClose;
    int groupDepth = 0;
    while (clauseStart > 0) {
        char ch = s[clauseStart - 1];
        if (ch == ')' || ch == ']') { ++groupDepth; --clauseStart; continue; }
        if ((ch == '(' || ch == '[') && groupDepth > 0) { --groupDepth; --clauseStart; continue; }
        if (groupDepth == 0) {
            if (ch == '!' || ch == '?' || ch == '\n') break;
            if (ch == '.' && clauseStart - 1 < punctPos &&
                !(punctPos >= clauseStart && s[clauseStart] == '.') &&
                !isAbbreviationEndingAt(s, clauseStart - 1)) {
                size_t closeCheck = skipClosingQuotesAndBrackets(s, clauseStart);
                if (closeCheck < punctPos && closeCheck < s.size() && s[closeCheck] == ' ') break;
            }
        }
        --clauseStart;
    }
    for (size_t k = clauseStart; k < punctPos; ) {
        uint32_t cp = decodeUtf8Codepoint(s, k);
        if (isLatinLetterCp(cp)) return isUnicodeUpperCp(cp);
    }
    return false;
}

bool isInsideInlineBrackets(const std::string& s, size_t idx, size_t afterTermIdx, bool allowBeforeCloseBracket = true) {
    if (idx >= s.size()) return false;
    if (allowBeforeCloseBracket && afterTermIdx < s.size()) {
        size_t peek = afterTermIdx;
        uint32_t nextCp = decodeUtf8Codepoint(s, peek);
        if (nextCp == ')' || nextCp == ']' || nextCp == 0xFF09 || nextCp == 0x3011) return false;
    }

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

    size_t p = openPos;
    while (p > 0 && (s[p - 1] == ' ' || s[p - 1] == '\t')) --p;
    if (p == 0) return false;
    size_t prevStart = p - 1;
    while (prevStart > 0 && (static_cast<unsigned char>(s[prevStart]) & 0xC0) == 0x80) --prevStart;
    size_t tmpPrev = prevStart;
    uint32_t prevCp = decodeUtf8Codepoint(s, tmpPrev);
    if (prevCp == '.' || prevCp == '!' || prevCp == '?' || prevCp == '\n' ||
        prevCp == 0x3002 || prevCp == 0xFF01 || prevCp == 0xFF1F ||
        prevCp == 0x061F || prevCp == 0x06D4 || prevCp == 0x0964 || prevCp == 0x0965) {
        return false;
    }

    int depth = 1;
    for (size_t pos = afterTermIdx; pos < s.size(); ) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (cp == openCp) ++depth;
        else if (cp == closeCp && --depth == 0) return true;
    }
    return (idx - openPos) <= 32;
}

bool isExclamOrQuestCp(uint32_t cp) {
    return cp == '!' || cp == '?' || cp == 0xFF01 || cp == 0xFF1F || cp == 0x061F;
}

// Checks whether the character right after an ASCII `.`, `!`, `?`, or `…` allows a sentence break:
// permits whitespace, closing quotes/brackets (ASCII or Unicode), or direct transition into unspaced CJK/Brahmic text.
bool isValidFollowerAfterAsciiTerminator(const std::string& s, size_t nextIdx) {
    if (nextIdx >= s.size()) return true;
    const unsigned char nb = static_cast<unsigned char>(s[nextIdx]);
    if (nb == ' ' || nb == '\t' || nb == '\n' || nb == '\r') return true;
    size_t peek = nextIdx;
    const uint32_t cp = decodeUtf8Codepoint(s, peek);
    if (isClosingQuoteOrBracketCp(cp)) return true;
    if (isUnspacedScriptCp(cp) || cp == 0x300C || cp == 0x300E || cp == 0x3010 || cp == 0xFF08 ||
        cp == 0x201C || cp == 0x2018 || cp == 0x00AB) {
        return true;
    }
    return false;
}

} // namespace

namespace ocr_detail {

bool isClosingQuoteOrBracketCp(uint32_t cp, uint32_t* outMatchingOpen) {
    uint32_t open = 0;
    switch (cp) {
        case '"': case '\'': case 0x00BB: case 0x201D: case 0x2019:
            if (outMatchingOpen) *outMatchingOpen = 0;
            return true;
        case ')':    open = '('; break;
        case ']':    open = '['; break;
        case 0xFF09: open = 0xFF08; break; // （ ）
        case 0x3011: open = 0x3010; break; // 【 】
        case 0x300D: open = 0x300C; break; // 「 」
        case 0x300F: open = 0x300E; break; // 『 』
        case 0x300B: open = 0x300A; break; // 《 》
        case 0x3009: open = 0x3008; break; // 〈 〉
        case 0x3015: open = 0x3014; break; // 〔 〕
        default: return false;
    }
    if (outMatchingOpen) *outMatchingOpen = open;
    return true;
}

size_t skipClosingQuotesAndBrackets(const std::string& s, size_t pos) {
    while (pos < s.size()) {
        size_t next = pos;
        uint32_t cp = decodeUtf8Codepoint(s, next);
        if (!isClosingQuoteOrBracketCp(cp)) break;
        pos = next;
    }
    return pos;
}

size_t sentenceTerminatorLen(const std::string& s, size_t idx) {
    if (idx >= s.size()) return 0;
    const unsigned char b0 = static_cast<unsigned char>(s[idx]);
    if ((b0 & 0xC0) == 0x80) return 0;

    size_t nextIdx = idx;
    const uint32_t cp = decodeUtf8Codepoint(s, nextIdx);
    const size_t cpLen = nextIdx - idx;

    // Unambiguous non-ASCII sentence stops: 。 ｡ । ॥ ۔
    if (cp == 0x3002 || cp == 0xFF61 || cp == 0x0964 || cp == 0x0965 || cp == 0x06D4) {
        return isInsideInlineBrackets(s, idx, nextIdx, true) ? 0 : cpLen;
    }
    // Fullwidth period ． (skip decimal digits like 6．3)
    if (cp == 0xFF0E) {
        if (idx > 0 && nextIdx < s.size() && isAsciiDigit(s[idx - 1]) && isAsciiDigit(s[nextIdx])) return 0;
        return isInsideInlineBrackets(s, idx, nextIdx, true) ? 0 : cpLen;
    }
    // Unicode ellipsis …
    if (cp == 0x2026) {
        if (nextIdx < s.size()) {
            size_t peek = nextIdx;
            if (decodeUtf8Codepoint(s, peek) == 0x2026) return 0;
            if (!isValidFollowerAfterAsciiTerminator(s, nextIdx)) return 0;
        }
        if (isNonSentenceContinuationAfterDot(s, nextIdx, idx)) return 0;
        if (isInsideInlineBrackets(s, idx, nextIdx, true)) return 0;
        return cpLen;
    }
    // Exclamation / question marks (! ? ！ ？ ؟)
    if (isExclamOrQuestCp(cp)) {
        if (nextIdx < s.size()) {
            size_t peek = nextIdx;
            if (isExclamOrQuestCp(decodeUtf8Codepoint(s, peek))) return 0;
            if (cp < 0x80 && !isValidFollowerAfterAsciiTerminator(s, nextIdx)) return 0;
        }
        if (isInsideInlineBrackets(s, idx, nextIdx, false)) return 0;
        return cpLen;
    }
    if (cp == '.') {
        if (isAbbreviationEndingAt(s, idx)) return 0;
        if (!isValidFollowerAfterAsciiTerminator(s, nextIdx)) return 0;
        if (isNonSentenceContinuationAfterDot(s, nextIdx, idx)) return 0;
        if (isInsideInlineBrackets(s, idx, nextIdx, true)) return 0;
        return 1;
    }
    return 0;
}

namespace {

struct ActiveQuote {
    uint32_t openCp = 0;
    uint32_t closeCp = 0;
    size_t openPos = 0;
    bool openedMidSentence = false;
};

bool matchAsymmetricOpenQuote(uint32_t cp, uint32_t& outClose) {
    switch (cp) {
        case 0x300C: outClose = 0x300D; return true; // 「 」
        case 0x300E: outClose = 0x300F; return true; // 『 』
        case 0x201C: outClose = 0x201D; return true; // “ ”
        case 0x00AB: outClose = 0x00BB; return true; // « »
        default: return false;
    }
}

bool hasMatchingQuoteBeforeLineBreak(const std::string& s, size_t fromPos, uint32_t openCp, uint32_t closeCp) {
    int depth = 1;
    for (size_t p = fromPos; p < s.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(s, p);
        if (cp == '\n' || cp == '\r') return false;
        if (openCp != closeCp && cp == openCp) {
            ++depth;
        } else if (cp == closeCp) {
            if (--depth == 0) return true;
        }
    }
    return false;
}

// Determines whether text immediately following a sentence-terminated quote (e.g. `...。」` or `...!"`)
// continues the grammatical host sentence using language-agnostic structural cues.
bool isPostQuoteSameSentenceContinuation(const std::string& s,
                                         bool openedMidSentence,
                                         size_t afterQuotePos) {
    size_t nextPos = afterQuotePos;
    while (nextPos < s.size() && (s[nextPos] == ' ' || s[nextPos] == '\t')) ++nextPos;
    if (nextPos >= s.size() || s[nextPos] == '\n' || s[nextPos] == '\r') return false;

    size_t peek = nextPos;
    const uint32_t nextCp = decodeUtf8Codepoint(s, peek);

    // Inline clause punctuation or closing paren/bracket continuing the host sentence
    if (nextCp == ',' || nextCp == ';' || nextCp == ':' || nextCp == ')' || nextCp == ']' ||
        nextCp == 0x3001 || nextCp == 0xFF0C || nextCp == 0xFF1B || nextCp == 0xFF09 || nextCp == 0x3011) {
        return true;
    }
    // Cased scripts (Latin/Cyrillic/Greek): lowercase continuation (`"Stop!" he shouted.`)
    if (isCasedScriptCp(nextCp)) {
        return !isUnicodeUpperCp(nextCp);
    }
    // Uncased scripts: a quote opened mid-sentence (`Subject 「...。」 predicate。`) continues the host clause
    return openedMidSentence;
}

bool isHardLineBreakAt(const std::string& s, size_t sentStart, size_t nlPos, size_t& outAfterBreak) {
    const size_t n = s.size();
    size_t p = nlPos;
    if (p < n && s[p] == '\r') ++p;
    if (p < n && s[p] == '\n') ++p;
    while (p < n && (s[p] == ' ' || s[p] == '\t')) ++p;
    // Blank line (`\n\n` or `\r\n\r\n`) or end of text is always a hard paragraph boundary
    if (p >= n || s[p] == '\n' || s[p] == '\r') {
        while (p < n && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r' || s[p] == '\n')) ++p;
        outAfterBreak = p;
        return true;
    }
    outAfterBreak = p;

    // Next line starting with a list bullet (`- `, `* `, `• `, `1. `, `1) `) starts a new item
    {
        size_t bp = p;
        const uint32_t fcp = decodeUtf8Codepoint(s, bp);
        if ((fcp == '-' || fcp == '*' || fcp == 0x2022 || fcp == 0x25CF || fcp == 0x25AA) &&
            bp < n && (s[bp] == ' ' || s[bp] == '\t')) {
            return true;
        }
        if (fcp >= '0' && fcp <= '9') {
            size_t dp = bp;
            while (dp < n && s[dp] >= '0' && s[dp] <= '9' && (dp - p) <= 3) ++dp;
            if (dp < n && (s[dp] == '.' || s[dp] == ')') && dp + 1 < n && s[dp + 1] == ' ') {
                return true;
            }
        }
    }

    // Inspect the immediate line segment before `nlPos`
    size_t lineStart = nlPos;
    while (lineStart > sentStart && s[lineStart - 1] != '\n' && s[lineStart - 1] != '\r') --lineStart;
    const std::string prevLine = trimAscii(s.substr(lineStart, nlPos - lineStart));
    if (prevLine.empty()) return true;

    // Metadata / handle / timestamp bar (e.g. "Name @handle · 7h")
    if (prevLine.find('@') != std::string::npos &&
        (prevLine.find("\xC2\xB7") != std::string::npos || prevLine.find("\xE2\x80\xA2") != std::string::npos)) {
        return true;
    }
    return false;
}

std::vector<std::pair<size_t, size_t>> segmentParagraphIntoSentences(const std::string& paragraph) {
    std::vector<std::pair<size_t, size_t>> spans;
    const size_t n = paragraph.size();
    size_t curStart = 0;
    while (curStart < n && (paragraph[curStart] == ' ' || paragraph[curStart] == '\t' ||
                            paragraph[curStart] == '\r' || paragraph[curStart] == '\n')) {
        ++curStart;
    }
    if (curStart >= n) return spans;

    std::vector<ActiveQuote> quoteStack;
    bool seenContentInSentence = false;

    auto advanceNextSentenceStart = [&](size_t from) -> size_t {
        size_t p = from;
        while (p < n) {
            if (paragraph[p] == ' ' || paragraph[p] == '\t' || paragraph[p] == '\r' || paragraph[p] == '\n') {
                ++p;
                continue;
            }
            break;
        }
        quoteStack.clear();
        seenContentInSentence = false;
        return p;
    };

    for (size_t pos = curStart; pos < n; ) {
        const size_t b0 = pos;
        const unsigned char ch0 = static_cast<unsigned char>(paragraph[pos]);
        if (ch0 == '\n' || ch0 == '\r') {
            size_t afterBreak = b0 + 1;
            if (isHardLineBreakAt(paragraph, curStart, b0, afterBreak)) {
                if (b0 > curStart) spans.push_back({ curStart, b0 });
                curStart = advanceNextSentenceStart(afterBreak);
                pos = curStart;
            } else {
                pos = afterBreak;
            }
            continue;
        }

        const size_t tlen = ocr_detail::sentenceTerminatorLen(paragraph, b0);
        if (tlen > 0) {
            const size_t afterTerm = b0 + tlen;
            if (!quoteStack.empty()) {
                size_t scan = afterTerm;
                bool outerOpenedMid = false;
                while (!quoteStack.empty() && scan < n) {
                    size_t nextScan = scan;
                    const uint32_t ccp = decodeUtf8Codepoint(paragraph, nextScan);
                    if (ccp == quoteStack.back().closeCp) {
                        outerOpenedMid = quoteStack.back().openedMidSentence;
                        quoteStack.pop_back();
                        scan = nextScan;
                    } else {
                        break;
                    }
                }
                if (!quoteStack.empty() || scan == afterTerm) {
                    // Terminator is strictly inside an unclosed quotation (e.g. `「こんにちは。元気ですか。」`):
                    // keep the quotation intact.
                    pos = afterTerm;
                    continue;
                }
                if (isPostQuoteSameSentenceContinuation(paragraph, outerOpenedMid, scan)) {
                    seenContentInSentence = true;
                    pos = scan;
                    continue;
                }
                spans.push_back({ curStart, scan });
                curStart = advanceNextSentenceStart(scan);
                pos = curStart;
                continue;
            }

            size_t sentEnd = afterTerm;
            while (sentEnd < n) {
                size_t nextPos = sentEnd;
                uint32_t openCp = 0;
                const uint32_t closeCp = decodeUtf8Codepoint(paragraph, nextPos);
                if (!ocr_detail::isClosingQuoteOrBracketCp(closeCp, &openCp)) break;
                if (openCp == 0) {
                    sentEnd = nextPos;
                    continue;
                }
                int openCount = 0;
                for (size_t k = curStart; k < sentEnd; ) {
                    const uint32_t kcp = decodeUtf8Codepoint(paragraph, k);
                    if (kcp == openCp) ++openCount;
                    else if (kcp == closeCp && openCount > 0) --openCount;
                }
                if (openCount > 0) {
                    sentEnd = nextPos;
                    continue;
                }
                break;
            }
            spans.push_back({ curStart, sentEnd });
            // Skip any orphan closing brackets/quotes that belonged before `curStart`, plus whitespace
            size_t nextStart = ocr_detail::skipClosingQuotesAndBrackets(paragraph, sentEnd);
            while (nextStart < n && (paragraph[nextStart] == ' ' || paragraph[nextStart] == '\t')) {
                ++nextStart;
                nextStart = ocr_detail::skipClosingQuotesAndBrackets(paragraph, nextStart);
            }
            curStart = advanceNextSentenceStart(nextStart);
            pos = curStart;
            continue;
        }

        const uint32_t cp = decodeUtf8Codepoint(paragraph, pos);
        if (!quoteStack.empty() && cp == quoteStack.back().closeCp) {
            quoteStack.pop_back();
            continue;
        }
        uint32_t closeCp = 0;
        if (matchAsymmetricOpenQuote(cp, closeCp)) {
            if (hasMatchingQuoteBeforeLineBreak(paragraph, pos, cp, closeCp)) {
                quoteStack.push_back({ cp, closeCp, b0, seenContentInSentence });
            }
            continue;
        }
        if (cp == '"') {
            bool canOpen = (b0 == curStart);
            if (!canOpen && b0 > 0) {
                size_t prevB = b0 - 1;
                while (prevB > 0 && (static_cast<unsigned char>(paragraph[prevB]) & 0xC0) == 0x80) --prevB;
                size_t tmp = prevB;
                const uint32_t pcp = decodeUtf8Codepoint(paragraph, tmp);
                canOpen = (pcp == ' ' || pcp == '\t' || pcp == '(' || pcp == '[' ||
                           pcp == ',' || pcp == ':' || pcp == 0x3001 || pcp == 0xFF0C ||
                           pcp == 0xFF1A || pcp == 0xFF08 || isUnspacedScriptCp(pcp) || isHangulCp(pcp));
            }
            if (canOpen && hasMatchingQuoteBeforeLineBreak(paragraph, pos, '"', '"')) {
                quoteStack.push_back({ '"', '"', b0, seenContentInSentence });
                continue;
            }
        }

        if (isUnicodeLetterCp(cp) || (cp < 0x80 && ocr_detail::isAsciiDigit(static_cast<char>(cp)))) {
            seenContentInSentence = true;
        }
    }

    if (curStart < n) {
        size_t endTrim = n;
        while (endTrim > curStart && (paragraph[endTrim - 1] == ' ' || paragraph[endTrim - 1] == '\t' ||
                                      paragraph[endTrim - 1] == '\r' || paragraph[endTrim - 1] == '\n')) {
            --endTrim;
        }
        if (endTrim > curStart) spans.push_back({ curStart, endTrim });
    }
    return spans;
}

} // namespace

void findSentenceSpanAroundTarget(const std::string& paragraph,
                                  size_t targetStart,
                                  size_t targetLen,
                                  size_t& outSentStart,
                                  size_t& outSentEnd) {
    const auto spans = segmentParagraphIntoSentences(paragraph);
    if (spans.empty()) {
        outSentStart = 0;
        outSentEnd = paragraph.size();
        return;
    }
    const size_t targetEnd = std::min(paragraph.size(), targetStart + std::max<size_t>(1, targetLen));
    for (const auto& [s0, s1] : spans) {
        if (targetStart >= s0 && targetStart < s1) {
            outSentStart = s0;
            outSentEnd = s1;
            return;
        }
        if (targetStart < s0 && targetEnd > s0) {
            outSentStart = s0;
            outSentEnd = s1;
            return;
        }
    }
    // Fallback: closest sentence span to `targetStart`
    size_t bestIdx = 0;
    size_t bestDist = static_cast<size_t>(-1);
    for (size_t i = 0; i < spans.size(); ++i) {
        const size_t d = (targetStart < spans[i].first)
            ? (spans[i].first - targetStart)
            : (targetStart >= spans[i].second ? (targetStart - spans[i].second) : 0);
        if (d < bestDist) {
            bestDist = d;
            bestIdx = i;
        }
    }
    outSentStart = spans[bestIdx].first;
    outSentEnd = spans[bestIdx].second;
}

bool clampParagraphSpanByVisualUnits(const std::string& paragraph,
                                     size_t targetStart,
                                     size_t targetLen,
                                     size_t& ioStart,
                                     size_t& ioEnd,
                                     size_t maxUnits,
                                     size_t leadUnits) {
    auto cpUnits = [](uint32_t cp) -> size_t {
        if (isUnicodeCombiningMarkCp(cp)) return 0;
        return isEastAsianWideCp(cp) ? 2u : 1u;
    };
    auto measureUnits = [&](size_t b0, size_t b1) -> size_t {
        size_t u = 0;
        for (size_t p = b0; p < b1; ) u += cpUnits(decodeUtf8Codepoint(paragraph, p));
        return u;
    };
    const size_t totalU = measureUnits(ioStart, ioEnd);
    if (totalU <= maxUnits) return false;

    size_t newStart = targetStart, accBack = 0;
    while (newStart > ioStart && accBack < leadUnits) {
        size_t prev = newStart - 1;
        while (prev > ioStart && (static_cast<unsigned char>(paragraph[prev]) & 0xC0) == 0x80) --prev;
        size_t tmp = prev;
        accBack += cpUnits(decodeUtf8Codepoint(paragraph, tmp));
        newStart = prev;
    }
    if (newStart > ioStart) {
        size_t nl = paragraph.find('\n', newStart);
        const size_t maxLeadSnapU = std::min<size_t>(48, (accBack * 2) / 3);
        if (nl != std::string::npos && nl < targetStart && measureUnits(newStart, nl) <= maxLeadSnapU) {
            newStart = nl + 1;
            while (newStart < targetStart && (paragraph[newStart] == '\r' || paragraph[newStart] == ' ')) ++newStart;
        } else {
            size_t sp = paragraph.find(' ', newStart);
            if (sp != std::string::npos && sp < targetStart && measureUnits(newStart, sp) <= 24) newStart = sp + 1;
        }
    }
    size_t newEnd = newStart, accFwd = 0;
    while (newEnd < ioEnd) {
        size_t nxt = newEnd;
        size_t u = cpUnits(decodeUtf8Codepoint(paragraph, nxt));
        if (accFwd + u > maxUnits && newEnd >= targetStart + targetLen) break;
        accFwd += u;
        newEnd = nxt;
    }
    if (newEnd < ioEnd) {
        const size_t targetEnd = targetStart + targetLen;
        size_t nl = paragraph.rfind('\n', newEnd);
        const size_t trailU = (newEnd > targetEnd) ? measureUnits(targetEnd, newEnd) : 0;
        const size_t maxTrailSnapU = std::min<size_t>(48, (trailU * 2) / 3);
        if (nl != std::string::npos && nl > targetEnd && measureUnits(nl + 1, newEnd) <= maxTrailSnapU) {
            newEnd = (nl > 0 && paragraph[nl - 1] == '\r') ? (nl - 1) : nl;
        } else {
            size_t sp = paragraph.rfind(' ', newEnd);
            if (sp != std::string::npos && sp > targetEnd && measureUnits(sp + 1, newEnd) <= 24) newEnd = sp;
        }
    }
    ioStart = newStart;
    ioEnd = newEnd;
    return true;
}

} // namespace ocr_detail

void extractSentenceAroundSpan(const std::string& paragraph,
                               size_t targetStart,
                               size_t targetLen,
                               std::string& outSentence,
                               size_t& outOffsetInSentence,
                               bool* outTruncated) {
    if (paragraph.empty() || targetStart >= paragraph.size()) {
        outSentence = paragraph;
        outOffsetInSentence = 0;
        if (outTruncated) *outTruncated = false;
        return;
    }
    targetLen = std::min(targetLen, paragraph.size() - targetStart);
    size_t sStart = 0, sEnd = paragraph.size();
    ocr_detail::findSentenceSpanAroundTarget(paragraph, targetStart, targetLen, sStart, sEnd);
    const bool trunc = ocr_detail::clampParagraphSpanByVisualUnits(
        paragraph, targetStart, targetLen, sStart, sEnd, 280, 115);
    if (outTruncated) *outTruncated = trunc;

    const std::string rawSlice = paragraph.substr(sStart, sEnd - sStart);
    const size_t rawTargetOff = (targetStart >= sStart) ? (targetStart - sStart) : 0;
    if (rawSlice.find('\n') == std::string::npos && rawSlice.find('\r') == std::string::npos) {
        outSentence = rawSlice;
        outOffsetInSentence = rawTargetOff;
        return;
    }

    // Flatten soft line wraps cleanly (inserting a space only when not joining two unspaced CJK/Kana/Brahmic chars)
    // while tracking the exact mapped byte offset of `targetStart`.
    outSentence.clear();
    outSentence.reserve(rawSlice.size());
    outOffsetInSentence = std::string::npos;
    for (size_t i = 0; i < rawSlice.size(); ) {
        if (outOffsetInSentence == std::string::npos && i >= rawTargetOff) {
            outOffsetInSentence = outSentence.size();
        }
        if (rawSlice[i] == '\r' || rawSlice[i] == '\n') {
            while (i < rawSlice.size() &&
                   (rawSlice[i] == '\r' || rawSlice[i] == '\n' || rawSlice[i] == ' ' || rawSlice[i] == '\t')) {
                if (outOffsetInSentence == std::string::npos && i >= rawTargetOff) {
                    outOffsetInSentence = outSentence.size();
                }
                ++i;
            }
            if (!outSentence.empty() && i < rawSlice.size() && outSentence.back() != ' ') {
                const uint32_t prevCp = ocr_detail::lastCodepoint(outSentence);
                size_t tmpNext = i;
                const uint32_t nextCp = decodeUtf8Codepoint(rawSlice, tmpNext);
                const bool bothUnspaced = (isUnspacedScriptCp(prevCp) || ocr_detail::isCjkOrFullwidthPunct(prevCp)) &&
                                          (isUnspacedScriptCp(nextCp) || ocr_detail::isCjkOrFullwidthPunct(nextCp));
                if (!bothUnspaced) outSentence.push_back(' ');
            }
        } else {
            outSentence.push_back(rawSlice[i++]);
        }
    }
    if (outOffsetInSentence == std::string::npos) outOffsetInSentence = 0;
}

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

    auto countBaseWordCps = [](const std::string& str) {
        size_t n = 0;
        for (size_t p = 0; p < str.size(); ) {
            uint32_t cp = decodeUtf8Codepoint(str, p);
            if ((isUnicodeLetterCp(cp) && !isUnicodeCombiningMarkCp(cp)) ||
                (cp < 0x80 && isAsciiDigit(static_cast<char>(cp)))) {
                ++n;
            }
        }
        return n;
    };

    if (isUnspacedDominantUtf8(cleanSent)) {
        bool hasSentPunct = false;
        for (size_t pos = 0; pos < trimmed.size(); ) {
            uint32_t cp = decodeUtf8Codepoint(trimmed, pos);
            if (cp == 0x3002 || cp == 0xFF01 || cp == 0xFF1F || cp == 0xFF0C || cp == 0xFF1B ||
                cp == 0xFF1A || cp == 0x3001 || cp == 0xFF0E || cp == 0xFF61 ||
                cp == '.' || cp == '!' || cp == '?' || cp == ',') {
                hasSentPunct = true;
                break;
            }
        }
        const size_t sentCps = countBaseWordCps(cleanSent);
        const size_t wordCps = countBaseWordCps(cleanWord);
        if (hasSentPunct && sentCps >= 5) return true;
        return sentCps >= 6 && sentCps >= wordCps + 3;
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
    bool hasEllipsisEnd = false;
    size_t endIdx = trimmed.size();
    while (endIdx > 0) {
        size_t prevPos = endIdx - 1;
        while (prevPos > 0 && (static_cast<unsigned char>(trimmed[prevPos]) & 0xC0) == 0x80) --prevPos;
        size_t p = prevPos;
        uint32_t cp = decodeUtf8Codepoint(trimmed, p);
        if (!isClosingQuoteOrBracketCp(cp)) break;
        endIdx = prevPos;
    }
    if (endIdx > 0) {
        size_t lastPos = endIdx - 1;
        while (lastPos > 0 && (static_cast<unsigned char>(trimmed[lastPos]) & 0xC0) == 0x80) --lastPos;
        size_t p = lastPos;
        const uint32_t lastCp = decodeUtf8Codepoint(trimmed, p);
        if (lastCp == '!' || lastCp == '?' || lastCp == 0x3002 || lastCp == 0xFF01 || lastCp == 0xFF1F ||
            lastCp == 0xFF0E || lastCp == 0xFF61 || lastCp == 0x061F || lastCp == 0x06D4 ||
            lastCp == 0x0964 || lastCp == 0x0965) {
            hasEndPunct = true;
        } else if (lastCp == 0x2026) {
            hasEllipsisEnd = true;
        } else if (lastCp == '.') {
            if (lastPos > 0 && trimmed[lastPos - 1] == '.') hasEllipsisEnd = true;
            else if (!isAbbreviationEndingAt(trimmed, lastPos)) hasEndPunct = true;
        }
    }

    bool hasClausePunct = false;
    for (size_t pos = 0; pos < trimmed.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(trimmed, pos);
        if (cp == ',' || cp == ';' || cp == 0xFF0C || cp == 0xFF1B || cp == 0xFF1A ||
            cp == 0x3001 || cp == 0x060C || cp == 0x061B ||
            (cp == ':' && pos < trimmed.size() && trimmed[pos] == ' ')) {
            hasClausePunct = true;
            break;
        }
    }

    int casedWords = 0, titleCaseWords = 0, lowerStartWords = 0, uncasedSpacedWords = 0;
    for (const auto& t : toks) {
        std::string cl = stripOuterForCompare(t);
        if (cl.empty()) continue;
        size_t p = 0;
        uint32_t fcp = decodeUtf8Codepoint(cl, p);
        if (isCasedScriptCp(fcp)) {
            ++casedWords;
            if (isUnicodeUpperCp(fcp)) {
                bool hasLowerRest = false;
                while (p < cl.size()) {
                    uint32_t rcp = decodeUtf8Codepoint(cl, p);
                    if (isCasedScriptCp(rcp) && !isUnicodeUpperCp(rcp)) {
                        hasLowerRest = true;
                        break;
                    }
                }
                if (hasLowerRest) ++titleCaseWords;
            } else {
                ++lowerStartWords;
            }
        } else if (isHangulCp(fcp) || isArabicCp(fcp) || isHebrewCp(fcp) || isSpacedIndicCp(fcp)) {
            ++uncasedSpacedWords;
        }
    }
    const bool isProseEllipsis = hasEllipsisEnd &&
        ((casedWords > 0 && lowerStartWords >= 1) || (casedWords == 0 && uncasedSpacedWords >= 2));
    if (toks.size() == 2) return hasEndPunct || (isProseEllipsis && (casedWords == 0 || toks[0].size() <= 4));
    if (toks.size() == 3) {
        return hasEndPunct || hasClausePunct || isProseEllipsis ||
               (casedWords == 0 && uncasedSpacedWords >= 3 && countBaseWordCps(cleanSent) >= 7);
    }
    if (!hasEndPunct && !hasClausePunct && casedWords >= 4 && titleCaseWords == casedWords) return false;
    return true;
}

} // namespace hoverdict
