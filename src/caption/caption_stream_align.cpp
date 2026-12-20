#include "caption/caption_stream_align.h"
#include "caption/caption_reconciler.h"
#include "common/utf8.h"

#include <algorithm>
#include <cstdlib>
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
        // Keep mid-sentence "3 p.m. tomorrow" together; allow sentence split before uppercase "3.14 p.m. Then..."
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

struct WordSpan {
    std::string norm;
    size_t endByte = 0;
};

std::vector<WordSpan> extractNormalizedWordSpans(const std::string& s) {
    std::vector<WordSpan> out;
    size_t i = 0;
    std::string cur;
    size_t lastEnd = 0;
    auto flush = [&]() {
        if (!cur.empty()) {
            out.push_back(WordSpan{ std::move(cur), lastEnd });
            cur.clear();
        }
    };
    while (i < s.size()) {
        const uint32_t cp = decodeUtf8Codepoint(s, i);
        if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) {
            cur.push_back(static_cast<char>(cp));
            lastEnd = i;
        } else if (cp >= 'A' && cp <= 'Z') {
            cur.push_back(static_cast<char>(cp - 'A' + 'a'));
            lastEnd = i;
        } else if (cp == '\'' && !cur.empty()) {
            lastEnd = i;
        } else if (cp >= 0x00C0u && !isCjkIdeographCp(cp) && !isKanaCp(cp) && !isHangulCp(cp) &&
                   isUnicodeLetterCp(cp)) {
            encodeUtf8Codepoint(toLowerCodepoint(cp), cur);
            lastEnd = i;
        } else {
            flush();
        }
    }
    flush();
    return out;
}

size_t skipLeadingPunctAndSpaces(const std::string& s, size_t pos) {
    while (pos < s.size()) {
        size_t next = pos;
        const uint32_t cp = decodeUtf8Codepoint(s, next);
        if (cp <= 0x20u || cp == '.' || cp == ',' || cp == ';' || cp == ':' ||
            cp == '!' || cp == '?' || isClosingQuoteOrBracketCp(cp) ||
            cp == 0x3002u || cp == 0xFF0Cu || cp == 0x3001u || cp == 0xFF1Bu ||
            cp == 0xFF1Au || cp == 0xFF1Fu || cp == 0xFF01u || cp == 0x2026u ||
            cp == 0x2014u || cp == 0x2013u || cp == 0x3000u) {
            pos = next;
            continue;
        }
        break;
    }
    return pos;
}

bool hasClauseOrSentencePunctAfter(const std::string& text, size_t bytePos) {
    if (bytePos >= text.size()) return false;
    size_t next = bytePos;
    const uint32_t cp = decodeUtf8Codepoint(text, next);
    return cp == '.' || cp == ',' || cp == ';' || cp == ':' || cp == '!' || cp == '?' ||
           cp == 0x3002u || cp == 0xFF0Cu || cp == 0x3001u || cp == 0xFF1Bu ||
           cp == 0xFF1Au || cp == 0xFF1Fu || cp == 0xFF01u || cp == 0x2014u || cp == 0x2013u;
}

bool hasTerminalSentencePunctAfter(const std::string& text, size_t bytePos) {
    if (bytePos >= text.size()) return false;
    size_t next = bytePos;
    const uint32_t cp = decodeUtf8Codepoint(text, next);
    return cp == '.' || cp == '!' || cp == '?' ||
           cp == 0x3002u || cp == 0xFF1Fu || cp == 0xFF01u;
}

bool isAnchorCjkDominant(const std::vector<std::string>& anchor) {
    if (anchor.empty()) return false;
    size_t cjkToks = 0;
    for (const auto& norm : anchor) {
        if (norm.empty()) continue;
        size_t p = 0;
        const uint32_t cp = decodeUtf8Codepoint(norm, p);
        if (p == norm.size() && (isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp))) {
            ++cjkToks;
        }
    }
    return cjkToks * 2u >= anchor.size();
}

bool matchSingleAnchorTokens(const std::vector<CaptionMatchToken>& textToks,
                             size_t startTi,
                             const std::vector<std::string>& anchorNorms,
                             size_t& outEndTi,
                             size_t* outMatchedCount = nullptr) {
    const size_t M = anchorNorms.size();
    if (outMatchedCount) *outMatchedCount = 0;
    if (M == 0) { outEndTi = startTi; return true; }
    if (startTi >= textToks.size()) return false;

    size_t ti = startTi;
    size_t ai = 0;
    size_t matched = 0;

    while (ai < M && ti < textToks.size()) {
        if (textToks[ti].norm == anchorNorms[ai] ||
            areCaptionWordsFuzzyEchoEqual(textToks[ti].norm, anchorNorms[ai])) {
            ++matched; ++ai; ++ti;
            continue;
        }
        bool synced = false;
        for (size_t d = 1; d <= 3 && ti + d < textToks.size(); ++d) {
            if (textToks[ti + d].norm == anchorNorms[ai]) {
                ti += d + 1; ++ai; ++matched; synced = true; break;
            }
        }
        if (synced) continue;
        for (size_t d = 1; d <= 3 && ai + d < M; ++d) {
            if (textToks[ti].norm == anchorNorms[ai + d]) {
                ai += d + 1; ++ti; ++matched; synced = true; break;
            }
        }
        if (synced) continue;
        ++ai; ++ti;
    }

    if (outMatchedCount) *outMatchedCount = matched;
    const bool ok = (M <= 2) ? (matched >= 1) : (matched * 10 >= M * 6);
    if (!ok) return false;
    outEndTi = ti;
    return true;
}

size_t estimateRewrittenAnchorEndTi(const std::string& text,
                                    const std::vector<CaptionMatchToken>& textToks,
                                    size_t baseTi,
                                    size_t expectedLen) {
    if (baseTi >= textToks.size()) return textToks.size();
    const size_t targetTi = std::min(textToks.size(), baseTi + std::max<size_t>(1, expectedLen));
    const size_t minProbe = std::min(textToks.size(), baseTi + std::max<size_t>(1, expectedLen / 2));
    const size_t maxProbe = std::min(textToks.size(), baseTi + expectedLen + 4);

    size_t bestPunctTi = 0;
    size_t bestDist = textToks.size() + 1;
    for (size_t k = minProbe; k <= maxProbe; ++k) {
        if (k > 0 && hasClauseOrSentencePunctAfter(text, textToks[k - 1].endByte)) {
            const size_t dist = (k > targetTi) ? (k - targetTi) : (targetTi - k);
            if (dist < bestDist) {
                bestDist = dist;
                bestPunctTi = k;
            }
        }
    }
    return (bestPunctTi > baseTi) ? bestPunctTi : targetTi;
}

bool isClauseStarterToken(const std::string& norm) {
    static const char* const kStarters[] = {
        "and", "but", "because", "so", "which", "that", "when", "while", "where",
        "although", "though", "however", "then", "if", "or", "yet", "since",
        "pero", "porque", "cuando", "aunque", "entonces", "que", "y",
        "mais", "parce", "quand", "aber", "weil", "und", "oder"
    };
    for (const char* w : kStarters) {
        if (norm == w) return true;
    }
    return false;
}

bool isCjkClauseStarterPair(const std::string& a, const std::string& b) {
    const std::string pair = a + b;
    static const char* const kCjkStarters[] = {
        "\xE4\xBD\x86\xE6\x98\xAF", "\xE5\x9B\xA0\xE4\xB8\xBA", "\xE6\x89\x80\xE4\xBB\xA5",
        "\xE7\x84\xB6\xE5\x90\x8E", "\xE8\x80\x8C\xE4\xB8\x94", "\xE4\xB8\x8D\xE8\xBF\x87",
        "\xE5\xA6\x82\xE6\x9E\x9C", "\xE8\x99\xBD\xE7\x84\xB6", "\xE5\x8F\xAF\xE6\x98\xAF",
        "\xE5\xB9\xB6\xE4\xB8\x94"
    };
    for (const char* w : kCjkStarters) {
        if (pair == w) return true;
    }
    return false;
}

bool isDanglingLeadWord(const std::string& norm) {
    static const char* const kDangling[] = {
        "the", "a", "an", "of", "to", "in", "on", "at", "for", "with", "from", "by", "as",
        "my", "your", "our", "their", "this", "that", "these", "those",
        "is", "are", "was", "were", "not", "no",
        "de", "del", "el", "la", "los", "las", "un", "una", "en", "por", "para", "con",
        "le", "les", "du", "des", "der", "die", "das",
        "\xE7\x9A\x84", "\xE4\xBA\x86", "\xE5\x9C\xA8", "\xE6\x8A\x8A", "\xE8\xA2\xAB",
        "\xE7\xBB\x99", "\xE5\x92\x8C", "\xE4\xB8\x8E", "\xE4\xB9\x9F", "\xE9\x83\xBD",
        "\xE5\xB0\xB1", "\xE5\xBE\x88", "\xE6\x9B\xB4", "\xE6\x9C\x80"
    };
    for (const char* w : kDangling) {
        if (norm == w) return true;
    }
    return false;
}

bool isSingleHangulToken(const std::string& norm) {
    if (norm.empty()) return false;
    size_t pos = 0;
    const uint32_t cp = decodeUtf8Codepoint(norm, pos);
    return pos == norm.size() && isHangulCp(cp);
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

    // Require >= 4 Unicode codepoints (prevents 2-letter 4-byte Cyrillic/Greek/Arabic collisions)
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
    auto flush = [&]() {
        if (!cur.empty()) {
            out.push_back(CaptionMatchToken{ std::move(cur), curStart, curEnd });
            cur.clear();
        }
    };
    while (i < s.size()) {
        const size_t cpStart = i;
        const uint32_t cp = decodeUtf8Codepoint(s, i);
        if (isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp)) {
            flush();
            std::string tok;
            encodeUtf8Codepoint(cp, tok);
            out.push_back(CaptionMatchToken{ std::move(tok), cpStart, i });
        } else if (cp >= 'A' && cp <= 'Z') {
            if (cur.empty()) curStart = cpStart;
            cur.push_back(static_cast<char>(cp - 'A' + 'a'));
            curEnd = i;
        } else if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) {
            if (cur.empty()) curStart = cpStart;
            cur.push_back(static_cast<char>(cp));
            curEnd = i;
        } else if (cp == '\'' && !cur.empty()) {
            curEnd = i;
        } else if (cp >= 0x0080u && isUnicodeLetterCp(cp)) {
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

std::vector<std::string> extractCaptionAnchorTokenNorms(const std::string& s) {
    const auto toks = extractCaptionMatchTokens(s);
    std::vector<std::string> norms;
    norms.reserve(toks.size());
    for (const auto& t : toks) norms.push_back(t.norm);
    return norms;
}

std::string stripPreviousTurnTailEcho(const std::string& interim, const std::string& prevFinal) {
    if (interim.empty() || prevFinal.empty()) return interim;

    // 1. Word-based scripts (English, European, Cyrillic, etc.)
    const auto prevWords = extractNormalizedWordSpans(prevFinal);
    const auto curWords = extractNormalizedWordSpans(interim);
    if (prevWords.size() >= 2 && !curWords.empty()) {
        const size_t tailStart = (prevWords.size() > 8) ? (prevWords.size() - 8) : 0;
        size_t bestCutByte = 0;
        size_t bestMatchedChars = 0;

        for (size_t p = tailStart; p < prevWords.size(); ++p) {
            size_t exact = 0;
            size_t fuzzyCount = 0;
            size_t matchedChars = 0;
            while (p + exact < prevWords.size() && exact < curWords.size()) {
                if (curWords[exact].norm == prevWords[p + exact].norm) {
                    matchedChars += countUtf8Codepoints(curWords[exact].norm);
                    ++exact;
                } else if (fuzzyCount == 0 && areCaptionWordsFuzzyEchoEqual(curWords[exact].norm, prevWords[p + exact].norm)) {
                    matchedChars += countUtf8Codepoints(curWords[exact].norm);
                    ++fuzzyCount;
                    ++exact;
                } else {
                    break;
                }
            }
            const size_t strictExact = exact - fuzzyCount;
            if (strictExact == 0) continue;

            bool hasPartialNext = false;
            size_t matchedWords = exact;
            if (p + exact < prevWords.size() && exact < curWords.size()) {
                const std::string& cw = curWords[exact].norm;
                const std::string& pw = prevWords[p + exact].norm;
                if (countUtf8Codepoints(cw) >= 3 && cw.size() < pw.size() && pw.compare(0, cw.size(), cw) == 0) {
                    hasPartialNext = true;
                    matchedChars += countUtf8Codepoints(cw);
                    matchedWords = exact + 1;
                }
            }

            const bool endsAtPrevTail = (p + matchedWords == prevWords.size());
            const bool endsNearPrevTail = (p + matchedWords + 2 >= prevWords.size());
            const bool singleWordTerminalEcho =
                (strictExact == 1 && fuzzyCount == 0 && !hasPartialNext && endsAtPrevTail &&
                 matchedChars >= 6 && curWords.size() >= 2 &&
                 curWords[0].endByte < interim.size() &&
                 (interim[curWords[0].endByte] == '.' || interim[curWords[0].endByte] == ',' ||
                  interim[curWords[0].endByte] == '!' || interim[curWords[0].endByte] == '?'));
            const bool confidentEcho =
                singleWordTerminalEcho ||
                (strictExact >= 2 && hasPartialNext && matchedChars >= 10) ||
                (strictExact >= 3 && matchedChars >= 12) ||
                (strictExact >= 2 && endsAtPrevTail && (fuzzyCount > 0 || matchedChars >= 10)) ||
                (strictExact >= 2 && fuzzyCount == 0 && endsNearPrevTail && matchedChars >= 12);

            if (confidentEcho && matchedChars > bestMatchedChars) {
                bestMatchedChars = matchedChars;
                bestCutByte = curWords[matchedWords - 1].endByte;
            }
        }

        if (bestCutByte > 0 && bestCutByte <= interim.size()) {
            const size_t i = skipLeadingPunctAndSpaces(interim, bestCutByte);
            return (i < interim.size()) ? trimAscii(interim.substr(i)) : std::string{};
        }
    }

    // 2. CJK/Kana/Hangul scripts: >= 4 characters matching inside the tail of prevFinal.
    std::vector<uint32_t> prevCjk;
    for (size_t i = 0; i < prevFinal.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(prevFinal, i);
        if (isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp)) prevCjk.push_back(cp);
    }
    if (prevCjk.size() >= 4) {
        std::vector<std::pair<uint32_t, size_t>> curCjk;
        for (size_t i = 0; i < interim.size(); ) {
            const uint32_t cp = decodeUtf8Codepoint(interim, i);
            if (isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp)) {
                curCjk.push_back({ cp, i });
            } else if (!curCjk.empty() && cp != ' ' && cp != 0x3001u && cp != 0xFF0Cu) {
                break;
            }
        }
        if (curCjk.size() >= 4) {
            const size_t tailStart = (prevCjk.size() > 14) ? (prevCjk.size() - 14) : 0;
            size_t bestLen = 0;
            size_t bestCut = 0;
            for (size_t p = tailStart; p < prevCjk.size(); ++p) {
                size_t k = 0;
                while (p + k < prevCjk.size() && k < curCjk.size() && prevCjk[p + k] == curCjk[k].first) {
                    ++k;
                }
                const bool confidentCjkEcho =
                    (k >= 6u && (p + k + 2u >= prevCjk.size())) ||
                    (k >= 4u && (p + k == prevCjk.size()) &&
                     hasTerminalSentencePunctAfter(interim, curCjk[k - 1].second));
                if (confidentCjkEcho && k > bestLen) {
                    bestLen = k;
                    bestCut = curCjk[k - 1].second;
                }
            }
            if (bestCut > 0 && bestCut <= interim.size()) {
                const size_t i = skipLeadingPunctAndSpaces(interim, bestCut);
                return (i < interim.size()) ? trimAscii(interim.substr(i)) : std::string{};
            }
        }
    }
    return interim;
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
        if (cp == '.' || cp == '?' || cp == '!') {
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
            if (i >= t.size() || t[i] == ' ' || t[i] == '\t' || t[i] == '\n') {
                isSplit = true;
            } else {
                size_t peek = i;
                const uint32_t nextCp = decodeUtf8Codepoint(t, peek);
                if (isCjkIdeographCp(nextCp) || isKanaCp(nextCp) || isHangulCp(nextCp)) {
                    isSplit = true;
                }
            }
        } else if (cp == 0x3002u || cp == 0xFF1Fu || cp == 0xFF01u) { // 。？！
            while (i < t.size()) {
                size_t peek = i;
                const uint32_t ncp = decodeUtf8Codepoint(t, peek);
                if (ncp == 0x3002u || ncp == 0xFF1Fu || ncp == 0xFF01u || isClosingQuoteOrBracketCp(ncp)) {
                    i = peek;
                } else {
                    break;
                }
            }
            isSplit = true;
        }
        if (isSplit) {
            std::string piece = trimAscii(t.substr(segStart, i - segStart));
            if (hasCaptionSpokenToken(piece)) out.push_back(std::move(piece));
            while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\n')) ++i;
            segStart = i;
        }
    }
    if (segStart < t.size()) {
        std::string tail = trimAscii(t.substr(segStart));
        if (hasCaptionSpokenToken(tail)) out.push_back(std::move(tail));
    }
    return out;
}

bool stripCommittedTurnAnchors(const std::string& text,
                               const std::vector<const std::vector<std::string>*>& anchorList,
                               std::string& outRemaining) {
    outRemaining = text;
    if (anchorList.empty() || text.empty()) return true;

    const auto textToks = extractCaptionMatchTokens(text);
    if (textToks.empty()) {
        outRemaining.clear();
        return true;
    }

    size_t bestEndTi = 0;
    bool matchedThroughLast = false;

    for (size_t startA = 0; startA < anchorList.size(); ++startA) {
        size_t ti = 0;
        size_t matchedAnchorsInChain = 0;
        bool chainOk = true;

        for (size_t a = startA; a < anchorList.size(); ++a) {
            const auto& curAnchor = *anchorList[a];
            if (ti >= textToks.size()) {
                // Transient truncated interim containing only a prefix of already-committed anchors
                if (matchedAnchorsInChain > 0) {
                    outRemaining.clear();
                    return true;
                }
                chainOk = false;
                break;
            }
            size_t nextTi = ti;
            if (matchSingleAnchorTokens(textToks, ti, curAnchor, nextTi)) {
                ti = nextTi;
                ++matchedAnchorsInChain;
                continue;
            }

            // If at least one earlier anchor in this chain matched cleanly, NEVER regress to 0 and
            // re-duplicate earlier anchors! Try resyncing on anchor `a + 1` or advance past rewritten `a`.
            if (matchedAnchorsInChain > 0) {
                bool resyncedNext = false;
                if (a + 1 < anchorList.size()) {
                    const auto& nextAnchor = *anchorList[a + 1];
                    const size_t maxProbe = std::min(textToks.size(), ti + curAnchor.size() * 2 + 4);
                    for (size_t probeTi = ti + 1; probeTi < maxProbe; ++probeTi) {
                        size_t afterNextTi = probeTi;
                        if (matchSingleAnchorTokens(textToks, probeTi, nextAnchor, afterNextTi)) {
                            ti = afterNextTi;
                            ++a;
                            ++matchedAnchorsInChain;
                            resyncedNext = true;
                            break;
                        }
                    }
                }
                if (resyncedNext) continue;

                // Remaining trailing anchor(s) `a .. K-1` were heavily rewritten by ASR: advance past their span.
                for (size_t remA = a; remA < anchorList.size(); ++remA) {
                    ti = estimateRewrittenAnchorEndTi(text, textToks, ti, anchorList[remA]->size());
                }
                bestEndTi = ti;
                matchedThroughLast = true;
                chainOk = false;
                break;
            }

            chainOk = false;
            break;
        }
        if (chainOk) {
            bestEndTi = ti;
            matchedThroughLast = true;
            break;
        }
        if (matchedThroughLast) break;
    }

    if (!matchedThroughLast) {
        // Fallback 1: server sliding window clipped the first half of an earlier anchor -> locate last anchor
        const auto& lastAnchor = *anchorList.back();
        if (lastAnchor.size() >= 3) {
            for (size_t startTi = 1; startTi < textToks.size(); ++startTi) {
                size_t nextTi = startTi;
                if (matchSingleAnchorTokens(textToks, startTi, lastAnchor, nextTi)) {
                    bestEndTi = nextTi;
                    matchedThroughLast = true;
                    break;
                }
            }
        }
    }

    if (!matchedThroughLast && anchorList.size() == 1) {
        // Fallback 2: single committed anchor heavily revised in-place while turn continues past it.
        // Require `textToks.size() > M` and script-appropriate overlap so a brand-new Chinese sentence
        // sharing 2-3 common characters (e.g. 我/们/的/是) with a prior anchor is NEVER eaten.
        const auto& onlyAnchor = *anchorList[0];
        const size_t M = onlyAnchor.size();
        const bool cjkAnchor = isAnchorCjkDominant(onlyAnchor);
        if (M >= 4u && textToks.size() > M) {
            size_t dummyEnd = 0, matched = 0;
            matchSingleAnchorTokens(textToks, 0, onlyAnchor, dummyEnd, &matched);
            const bool enoughOverlap = cjkAnchor
                ? (matched >= 4u && matched * 20u >= M * 9u)
                : (matched >= 3u && matched * 10u >= M * 4u);
            if (enoughOverlap) {
                bestEndTi = estimateRewrittenAnchorEndTi(text, textToks, 0, M);
                matchedThroughLast = true;
            }
        }
    }

    if (!matchedThroughLast) {
        // Fallback 3: audio sliding window (Gemini Live or local rolling Qwen3-ASR) clipped the front
        // of `lastAnchor`, leaving a high-confidence trailing suffix of `lastAnchor` at `textToks[0]`.
        const auto& lastAnchor = *anchorList.back();
        const size_t M = lastAnchor.size();
        if (M >= 4 && textToks.size() >= 2) {
            const bool cjkAnchor = isAnchorCjkDominant(lastAnchor);
            const size_t minSuffixToks = cjkAnchor ? 4u : 2u;

            size_t bestSufEnd = 0;
            size_t bestSufScore = 0;
            for (size_t startA = 1; startA + minSuffixToks <= M; ++startA) {
                size_t ai = startA;
                size_t ti = 0;
                size_t exact = 0;
                size_t fuzzy = 0;
                size_t matchedCps = 0;
                while (ai < M && ti < textToks.size()) {
                    if (textToks[ti].norm == lastAnchor[ai]) {
                        ++exact;
                        matchedCps += countUtf8Codepoints(textToks[ti].norm);
                        ++ai;
                        ++ti;
                    } else if (fuzzy == 0 && areCaptionWordsFuzzyEchoEqual(textToks[ti].norm, lastAnchor[ai])) {
                        ++fuzzy;
                        matchedCps += countUtf8Codepoints(textToks[ti].norm);
                        ++ai;
                        ++ti;
                    } else {
                        break;
                    }
                }
                if (ai != M || ti == 0) continue; // Must consume cleanly to the very end of `lastAnchor`
                const bool endedWithPunct = hasClauseOrSentencePunctAfter(text, textToks[ti - 1].endByte);
                const bool confident = cjkAnchor
                    ? (exact >= 4u)
                    : ((exact >= 3u && matchedCps >= 10u) ||
                       (exact >= 2u && fuzzy == 0 && matchedCps >= 10u && endedWithPunct));
                if (confident && matchedCps > bestSufScore) {
                    bestSufScore = matchedCps;
                    bestSufEnd = ti;
                }
            }
            if (bestSufEnd > 0) {
                bestEndTi = bestSufEnd;
                matchedThroughLast = true;
            }
        }
    }

    if (!matchedThroughLast) return false;
    if (bestEndTi == 0) return true;
    if (bestEndTi >= textToks.size()) {
        outRemaining.clear();
        return true;
    }
    const size_t cutByte = skipLeadingPunctAndSpaces(text, textToks[bestEndTi - 1].endByte);
    outRemaining = (cutByte < text.size()) ? trimAscii(text.substr(cutByte)) : std::string{};
    return true;
}

bool tryPeelLongRunOnClause(const std::string& tail, std::string& outHead, std::string& outRest) {
    outHead.clear();
    outRest.clear();
    const auto toks = extractCaptionMatchTokens(tail);
    const bool cjk = isCjkDominantUtf8(tail);
    const size_t softMin = cjk ? 28u : 16u;
    const size_t hardMax = cjk ? 44u : 24u;
    const size_t minLead = cjk ? 14u : 8u;
    const size_t minRem  = cjk ? 6u  : 4u;
    if (toks.size() < softMin) return false;

    const int idealIdx = cjk ? 24 : 13;
    int bestScore = -100000;
    size_t bestSplitByte = 0;

    for (size_t k = minLead; k + minRem <= toks.size(); ++k) {
        const size_t b = toks[k - 1].endByte;
        if (b >= tail.size()) continue;

        int score = -std::abs(static_cast<int>(k) - idealIdx) * 2;
        size_t cutByte = b;
        bool hasClausePunct = false;

        if (tail[b] == ',' || tail[b] == ';' || tail[b] == ':') {
            hasClausePunct = true;
            cutByte = b + 1;
        } else if (b + 3 <= tail.size()) {
            const std::string s3 = tail.substr(b, 3);
            if (s3 == "\xEF\xBC\x8C" || s3 == "\xE3\x80\x81" || s3 == "\xEF\xBC\x9B" ||
                s3 == "\xEF\xBC\x9A" || s3 == "\xE2\x80\x94" || s3 == "\xE2\x80\x93") {
                hasClausePunct = true;
                cutByte = b + 3;
            }
        }
        if (hasClausePunct) {
            score += 120;
        } else {
            bool hasWhitespaceGap = false;
            for (size_t p = b; p < toks[k].startByte && p < tail.size(); ++p) {
                if (tail[p] == ' ' || tail[p] == '\t') { hasWhitespaceGap = true; break; }
            }
            if (!hasWhitespaceGap && b + 3 <= toks[k].startByte && tail.compare(b, 3, "\xE3\x80\x80") == 0) {
                hasWhitespaceGap = true;
            }

            if (cjk) {
                const bool midHangulWord = !hasWhitespaceGap &&
                                           isSingleHangulToken(toks[k - 1].norm) &&
                                           isSingleHangulToken(toks[k].norm);
                if (midHangulWord) {
                    score -= 95; // Never slice a space-delimited Korean eojeol in half when spaces exist
                } else if (hasWhitespaceGap) {
                    score += 38; // Snap cleanly to Korean word spaces or CJK conversational breath spaces
                }
            }

            const bool startsClause = isClauseStarterToken(toks[k].norm) ||
                (cjk && k + 1 < toks.size() && isCjkClauseStarterPair(toks[k].norm, toks[k + 1].norm));
            if (startsClause) score += 48;
            if (isDanglingLeadWord(toks[k - 1].norm)) score -= 65;
        }

        if (score > bestScore) {
            bestScore = score;
            bestSplitByte = cutByte;
        }
    }

    if (toks.size() < hardMax && bestScore < 20) return false;
    if (bestSplitByte == 0 || bestSplitByte >= tail.size()) return false;

    outHead = trimAscii(tail.substr(0, bestSplitByte));
    outRest = trimAscii(tail.substr(bestSplitByte));
    return !outHead.empty() && !outRest.empty();
}

void peelRunOnCaptionClauses(std::vector<std::string>& sentences,
                             bool hardMaxOnly,
                             size_t maxPeels) {
    if (sentences.empty() || maxPeels == 0) return;

    if (!hardMaxOnly) {
        size_t peels = 0;
        while (peels < maxPeels && !sentences.empty()) {
            std::string head, rest;
            if (!tryPeelLongRunOnClause(sentences.back(), head, rest)) break;
            sentences.back() = std::move(head);
            sentences.push_back(std::move(rest));
            ++peels;
        }
        return;
    }

    std::vector<std::string> expanded;
    expanded.reserve(sentences.size() + 2);
    for (auto& s : sentences) {
        std::string cur = std::move(s);
        size_t peels = 0;
        while (peels < maxPeels) {
            const bool cjk = isCjkDominantUtf8(cur);
            const size_t hardMax = cjk ? 44u : 24u;
            if (extractCaptionMatchTokens(cur).size() < hardMax) break;
            std::string head, rest;
            if (!tryPeelLongRunOnClause(cur, head, rest)) break;
            expanded.push_back(std::move(head));
            cur = std::move(rest);
            ++peels;
        }
        if (hasCaptionSpokenToken(cur)) expanded.push_back(std::move(cur));
    }
    sentences = std::move(expanded);
}

} // namespace hoverdict
