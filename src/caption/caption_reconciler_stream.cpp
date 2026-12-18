#include "caption/caption_reconciler.h"

#include <algorithm>
#include <cstring>

namespace hoverdict {

namespace {

std::string normalizeCompareKey(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const uint32_t cp = decodeUtf8Codepoint(s, i);
        if (cp >= 'A' && cp <= 'Z') {
            out.push_back(static_cast<char>(cp - 'A' + 'a'));
        } else if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) {
            out.push_back(static_cast<char>(cp));
        } else if (cp >= 0x00C0u && !isCjkIdeographCp(cp) && !isKanaCp(cp) && !isHangulCp(cp)) {
            if (isUnicodeLetterCp(cp)) encodeUtf8Codepoint(cp, out);
        } else if (isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp)) {
            encodeUtf8Codepoint(cp, out);
        }
    }
    return out;
}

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
    return false;
}

bool areWordsFuzzyEchoEqual(const std::string& a, const std::string& b) {
    if (a == b) return true;
    if (a.size() < 4 || b.size() < 4 || a[0] != b[0]) return false;
    const size_t minLen = std::min(a.size(), b.size());
    const size_t maxLen = std::max(a.size(), b.size());
    if (maxLen - minLen > 1) return false;
    size_t pref = 0;
    while (pref < minLen && a[pref] == b[pref]) ++pref;
    size_t suff = 0;
    while (suff < minLen - pref && a[a.size() - 1 - suff] == b[b.size() - 1 - suff]) ++suff;
    return (maxLen - pref - suff) <= 1;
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
        const size_t next = i;
        const uint32_t cp = decodeUtf8Codepoint(s, i);
        if (cp >= 'A' && cp <= 'Z') {
            cur.push_back(static_cast<char>(cp - 'A' + 'a'));
            lastEnd = i;
        } else if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) {
            cur.push_back(static_cast<char>(cp));
            lastEnd = i;
        } else if (cp == '\'' && !cur.empty()) {
            lastEnd = i;
        } else if (cp >= 0x00C0u && !isCjkIdeographCp(cp) && !isKanaCp(cp) && !isHangulCp(cp) && isUnicodeLetterCp(cp)) {
            encodeUtf8Codepoint(cp, cur);
            lastEnd = i;
        } else {
            flush();
            (void)next;
        }
    }
    flush();
    return out;
}

// Live streaming ASR models (notably gemini-transcribe-live-1) occasionally leak a 2-4 word acoustic
// overlap tail from Turn N at the start of Turn N+1's interimInputTranscription (often ending mid-word,
// e.g. "follows immediately with" from "...follows immediately without blocking.") before cleanly
// dropping it on finalized inputTranscription. Strip only high-confidence tail echoes on interim drafts.
std::string stripPreviousTurnTailEcho(const std::string& interim, const std::string& prevFinal) {
    if (interim.empty() || prevFinal.empty()) return interim;

    // 1. Word-based scripts (English, European, etc.)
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
                    matchedChars += curWords[exact].norm.size();
                    ++exact;
                } else if (fuzzyCount == 0 && areWordsFuzzyEchoEqual(curWords[exact].norm, prevWords[p + exact].norm)) {
                    matchedChars += curWords[exact].norm.size();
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
                if (cw.size() >= 3 && cw.size() < pw.size() && pw.compare(0, cw.size(), cw) == 0) {
                    hasPartialNext = true;
                    matchedChars += cw.size();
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
            size_t i = bestCutByte;
            while (i < interim.size() &&
                   (interim[i] == ' ' || interim[i] == '\t' || interim[i] == ',' ||
                    interim[i] == '.' || interim[i] == ';' || interim[i] == ':')) {
                ++i;
            }
            return trimAscii(interim.substr(i));
        }
    }

    // 2. CJK scripts: check if interim begins with >= 4 CJK chars matching inside the tail of prevFinal.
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
                if (k >= 4 && (p + k + 2 >= prevCjk.size()) && k > bestLen) {
                    bestLen = k;
                    bestCut = curCjk[k - 1].second;
                }
            }
            if (bestCut > 0 && bestCut <= interim.size()) {
                return trimAscii(interim.substr(bestCut));
            }
        }
    }
    return interim;
}

} // namespace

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
            while (i < t.size() && (t[i] == '"' || t[i] == '\'' || t[i] == ')' || t[i] == '!' || t[i] == '?')) {
                ++i;
            }
            if (i >= t.size() || t[i] == ' ' || t[i] == '\t' || t[i] == '\n') {
                isSplit = true;
            }
        } else if (cp == 0x3002u || cp == 0xFF1Fu || cp == 0xFF01u) { // 。？！
            while (i < t.size()) {
                size_t peek = i;
                const uint32_t ncp = decodeUtf8Codepoint(t, peek);
                if (ncp == 0x300Du || ncp == 0x201Du || ncp == 0xFF09u ||
                    ncp == 0x3002u || ncp == 0xFF1Fu || ncp == 0xFF01u) {
                    i = peek;
                } else {
                    break;
                }
            }
            isSplit = true;
        }
        if (isSplit) {
            std::string piece = trimAscii(t.substr(segStart, i - segStart));
            if (!piece.empty()) out.push_back(std::move(piece));
            while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\n')) ++i;
            segStart = i;
        }
    }
    if (segStart < t.size()) {
        std::string tail = trimAscii(t.substr(segStart));
        if (!tail.empty()) out.push_back(std::move(tail));
    }
    return out;
}

struct MatchToken {
    std::string norm;
    size_t startByte = 0;
    size_t endByte = 0;
};

// Unified normalized token stream: one token per word for spaced scripts (Latin/Cyrillic/Arabic/Greek)
// and one token per codepoint for CJK/Kana/Hangul, completely ignoring punctuation & casing.
std::vector<MatchToken> extractMatchTokens(const std::string& s) {
    std::vector<MatchToken> out;
    size_t i = 0;
    std::string cur;
    size_t curStart = 0;
    size_t curEnd = 0;
    auto flush = [&]() {
        if (!cur.empty()) {
            out.push_back(MatchToken{ std::move(cur), curStart, curEnd });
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
            out.push_back(MatchToken{ std::move(tok), cpStart, i });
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
        } else if (cp >= 0x00C0u && isUnicodeLetterCp(cp)) {
            if (cur.empty()) curStart = cpStart;
            encodeUtf8Codepoint(cp, cur);
            curEnd = i;
        } else {
            flush();
        }
    }
    flush();
    return out;
}

std::vector<std::string> extractAnchorTokenNorms(const std::string& s) {
    const auto toks = extractMatchTokens(s);
    std::vector<std::string> norms;
    norms.reserve(toks.size());
    for (const auto& t : toks) norms.push_back(t.norm);
    return norms;
}

size_t skipLeadingPunctAndSpaces(const std::string& s, size_t pos) {
    while (pos < s.size()) {
        const char c = s[pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
            c == '.' || c == ',' || c == ';' || c == ':' || c == '!' || c == '?' ||
            c == '"' || c == '\'' || c == ')') {
            ++pos;
            continue;
        }
        if (pos + 3 <= s.size()) {
            const std::string s3 = s.substr(pos, 3);
            if (s3 == "\xE3\x80\x82" || s3 == "\xEF\xBC\x8C" || s3 == "\xE3\x80\x81" ||
                s3 == "\xEF\xBC\x9B" || s3 == "\xEF\xBC\x9A" || s3 == "\xEF\xBC\x9F" ||
                s3 == "\xEF\xBC\x81" || s3 == "\xE3\x80\x8D" || s3 == "\xE2\x80\x9D" ||
                s3 == "\xEF\xBC\x89") {
                pos += 3;
                continue;
            }
        }
        break;
    }
    return pos;
}

bool matchSingleAnchorTokens(const std::vector<MatchToken>& textToks,
                             size_t startTi,
                             const std::vector<std::string>& anchorNorms,
                             size_t& outEndTi) {
    const size_t M = anchorNorms.size();
    if (M == 0) { outEndTi = startTi; return true; }
    if (startTi >= textToks.size()) return false;

    size_t ti = startTi;
    size_t ai = 0;
    size_t matched = 0;

    while (ai < M && ti < textToks.size()) {
        if (textToks[ti].norm == anchorNorms[ai] ||
            areWordsFuzzyEchoEqual(textToks[ti].norm, anchorNorms[ai])) {
            ++matched; ++ai; ++ti;
            continue;
        }
        // Bounded lookahead (+1..3) for inserted words in textToks or deleted words in anchorNorms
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
        // 1-for-1 substitution (e.g. ASR auto-correction "vamos" -> "íbamos")
        ++ai; ++ti;
    }

    const bool ok = (M <= 2) ? (matched >= 1) : (matched * 10 >= M * 6);
    if (!ok) return false;
    outEndTi = ti;
    return true;
}

// Advances a byte cursor past ALL already-committed immutable sentences/clauses in the current turn.
// Immune to punctuation changes (. <-> ,), 1-3 word ASR corrections, AND sliding-window head drops!
bool stripCommittedTurnAnchors(const std::string& text,
                               const std::vector<std::vector<std::string>>& anchorList,
                               std::string& outRemaining) {
    outRemaining = text;
    if (anchorList.empty() || text.empty()) return true;

    const auto textToks = extractMatchTokens(text);
    if (textToks.empty()) {
        outRemaining.clear();
        return true;
    }

    // Try aligning sequentially from anchor 0; if Gemini's sliding window dropped earlier anchors,
    // fall back to aligning from anchor 1..K-1 so committed rows are NEVER duplicated or shifted!
    size_t bestEndTi = 0;
    bool matchedThroughLast = false;
    bool consumedAllTextInsideAnchors = false;

    for (size_t startA = 0; startA < anchorList.size(); ++startA) {
        size_t ti = 0;
        bool chainOk = true;
        for (size_t a = startA; a < anchorList.size(); ++a) {
            if (ti >= textToks.size()) {
                // Transient truncated interim containing only a prefix of already-committed anchors
                consumedAllTextInsideAnchors = true;
                chainOk = false;
                break;
            }
            size_t nextTi = ti;
            if (!matchSingleAnchorTokens(textToks, ti, anchorList[a], nextTi)) {
                chainOk = false;
                break;
            }
            ti = nextTi;
        }
        if (chainOk) {
            bestEndTi = ti;
            matchedThroughLast = true;
            break;
        }
        if (consumedAllTextInsideAnchors) {
            outRemaining.clear();
            return true;
        }
    }

    if (!matchedThroughLast) {
        // Fallback when server sliding window clipped the first half of an earlier anchor:
        // locate the LAST committed anchor anywhere inside textToks so we still advance cleanly.
        const auto& lastAnchor = anchorList.back();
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
        if (!matchedThroughLast) return false;
    }
    if (bestEndTi == 0) return true;
    if (bestEndTi >= textToks.size()) {
        outRemaining.clear();
        return true;
    }
    const size_t cutByte = skipLeadingPunctAndSpaces(text, textToks[bestEndTi - 1].endByte);
    outRemaining = (cutByte < text.size()) ? trimAscii(text.substr(cutByte)) : std::string{};
    return true;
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

// Peels a linguistically natural leading clause off an overly long run-on tail so continuous speakers
// smoothly produce readable subtitle lines without splitting right after dangling articles/prepositions.
bool tryPeelLongRunOnClause(const std::string& tail, std::string& outHead, std::string& outRest) {
    outHead.clear();
    outRest.clear();
    const auto toks = extractMatchTokens(tail);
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

    // Between softMin and hardMax, only peel when we found a strong natural linguistic boundary
    if (toks.size() < hardMax && bestScore < 20) return false;
    if (bestSplitByte == 0 || bestSplitByte >= tail.size()) return false;

    outHead = trimAscii(tail.substr(0, bestSplitByte));
    outRest = trimAscii(tail.substr(bestSplitByte));
    return !outHead.empty() && !outRest.empty();
}

std::string CaptionReconciler::findPriorSentenceContext(uint64_t excludeSegId) const {
    bool passedExcluded = (excludeSegId == 0);
    for (auto it = segments_.rbegin(); it != segments_.rend(); ++it) {
        if (!passedExcluded) {
            if (it->id == excludeSegId) passedExcluded = true;
            continue;
        }
        if (it->id == activeTailSegId_) continue;
        if (!it->original.empty()) return it->original;
    }
    return {};
}

bool CaptionReconciler::applyRealtimeInterim(const std::string& rawInterim,
                                             uint64_t nowMs,
                                             bool expectTranslation,
                                             std::vector<RealtimeSegmentAction>& outActions) {
    outActions.clear();
    const std::string cleanFull = sanitizeCaptionTranscript(rawInterim);
    if (cleanFull.empty()) return false;

    if (committedTurnAnchors_.empty() && activeTailSegId_ == 0) {
        turnPrevFinal_ = findPriorSentenceContext(0);
    }
    const std::string echoStripped = stripPreviousTurnTailEcho(cleanFull, turnPrevFinal_);
    if (echoStripped.empty()) return false;

    // 1) Advance word-stream cursor past all already-committed immutable sentences/clauses in this turn!
    std::string remaining = echoStripped;
    if (!committedTurnAnchors_.empty()) {
        std::vector<std::vector<std::string>> anchorNorms;
        anchorNorms.reserve(committedTurnAnchors_.size());
        for (const auto& a : committedTurnAnchors_) anchorNorms.push_back(a.tokens);
        stripCommittedTurnAnchors(echoStripped, anchorNorms, remaining);
        if (remaining.empty()) return false;
    }

    auto sentences = splitCaptionSentences(remaining);
    if (sentences.empty()) return false;

    // 2) Cross-turn duplicate prefix guard (protects against sessionResumption reconnect replays)
    if (committedTurnAnchors_.empty() && activeTailSegId_ == 0 && !segments_.empty()) {
        while (!sentences.empty()) {
            const std::string nCur = normalizeCompareKey(sentences.front());
            if (nCur.empty()) { sentences.erase(sentences.begin()); continue; }
            bool dup = false;
            size_t checked = 0;
            for (auto it = segments_.rbegin(); it != segments_.rend() && checked < 6; ++it, ++checked) {
                if (normalizeCompareKey(it->original) == nCur) { dup = true; break; }
            }
            if (!dup) break;
            sentences.erase(sentences.begin());
        }
        if (sentences.empty()) return false;
    }

    // 3) Auto-peel overly long unpunctuated run-on tail clauses into clean readable lines
    if (sentences.size() == 1) {
        std::string headClause, restTail;
        if (tryPeelLongRunOnClause(sentences[0], headClause, restTail)) {
            sentences[0] = std::move(headClause);
            sentences.push_back(std::move(restTail));
        }
    }

    bool changed = false;

    // Helper: lock a completed leading sentence/clause permanently (append-only, immutable!)
    auto commitImmutableRow = [&](const std::string& text) {
        if (text.empty()) return;
        uint64_t segId = 0;
        std::string prevTrans;
        if (activeTailSegId_ != 0) {
            if (CaptionSegment* cur = findById(activeTailSegId_)) {
                const size_t prevNormLen = normalizeCompareKey(cur->original).size();
                const size_t nextNormLen = normalizeCompareKey(text).size();
                const bool peeledShorter = (nextNormLen + 4 < prevNormLen);
                cur->original = text;
                cur->streaming = expectTranslation;
                cur->updatedAtMs = nowMs;
                segId = cur->id;
                // When a long run-on clause is peeled shorter, keep cur->translation visible on screen
                // until final completes, but omit the oversized multi-clause draft so the final translator
                // translates ONLY the clean peeled head clause without carrying over tail words!
                if (!peeledShorter) {
                    prevTrans = cur->translation;
                }
            }
            activeTailSegId_ = 0;
        }
        if (segId == 0) {
            CaptionSegment created;
            created.id = nextId_++;
            created.original = text;
            created.streaming = expectTranslation;
            created.updatedAtMs = nowMs;
            segId = created.id;
            segments_.push_back(std::move(created));
            trimToLimit();
        }
        committedTurnAnchors_.push_back(CommittedTurnAnchor{ segId, extractAnchorTokenNorms(text) });
        outActions.push_back(RealtimeSegmentAction{
            segId, text, findPriorSentenceContext(segId), std::move(prevTrans), true
        });
        changed = true;
    };

    // Lock all leading completed sentences/clauses permanently; ONLY the final element stays live!
    if (sentences.size() >= 2) {
        for (size_t j = 0; j + 1 < sentences.size(); ++j) {
            commitImmutableRow(sentences[j]);
        }
    }

    const std::string& activeTail = sentences.back();
    CaptionSegment* active = (activeTailSegId_ != 0) ? findById(activeTailSegId_) : nullptr;
    if (!active) {
        CaptionSegment created;
        created.id = nextId_++;
        created.original = activeTail;
        created.streaming = true;
        created.updatedAtMs = nowMs;
        activeTailSegId_ = created.id;
        segments_.push_back(std::move(created));
        trimToLimit();
        outActions.push_back(RealtimeSegmentAction{
            activeTailSegId_, activeTail, findPriorSentenceContext(activeTailSegId_), {}, false
        });
        changed = true;
    } else if (active->original != activeTail) {
        // Distinguish a transient ASR truncation flicker (same utterance prefix/substring briefly shortened)
        // from a brand-new utterance after a pause/silence/decoder rollover (disjoint wording)!
        const std::string oldNorm = normalizeCompareKey(active->original);
        const std::string newNorm = normalizeCompareKey(activeTail);
        const size_t oldNormLen = oldNorm.size();
        const size_t newNormLen = newNorm.size();
        if (oldNormLen >= 16 && newNormLen * 2 < oldNormLen) {
            const size_t prefCheck = std::min<size_t>(4, newNormLen);
            const bool sharesOldUtterance =
                (newNormLen == 0) ||
                (prefCheck >= 2 && oldNorm.compare(0, prefCheck, newNorm, 0, prefCheck) == 0) ||
                (newNormLen >= 4 && oldNorm.find(newNorm) != std::string::npos);
            if (sharesOldUtterance) {
                return changed; // Genuine transient truncation flicker within the same utterance
            }
            // Disjoint new utterance started without a prior FINAL (e.g. post-pause / silent turn rollover):
            // finalize the old active row cleanly in place and immediately open a fresh row for `activeTail`!
            active->streaming = expectTranslation;
            active->updatedAtMs = nowMs;
            outActions.push_back(RealtimeSegmentAction{
                active->id, active->original, findPriorSentenceContext(active->id), active->translation, true
            });
            committedTurnAnchors_.clear();
            turnPrevFinal_ = active->original;

            CaptionSegment created;
            created.id = nextId_++;
            created.original = activeTail;
            created.streaming = true;
            created.updatedAtMs = nowMs;
            activeTailSegId_ = created.id;
            segments_.push_back(std::move(created));
            trimToLimit();
            outActions.push_back(RealtimeSegmentAction{
                activeTailSegId_, activeTail, findPriorSentenceContext(activeTailSegId_), {}, false
            });
            changed = true;
            lastRawInterim_ = cleanFull;
            lastActivityMs_ = nowMs;
            return true;
        }
        active->original = activeTail;
        active->streaming = true;
        active->updatedAtMs = nowMs;
        outActions.push_back(RealtimeSegmentAction{
            active->id, activeTail, findPriorSentenceContext(active->id), active->translation, false
        });
        changed = true;
    }

    lastRawInterim_ = cleanFull;
    if (changed) lastActivityMs_ = nowMs;
    return changed;
}

std::vector<RealtimeSegmentAction> CaptionReconciler::commitRealtimeFinal(const std::string& rawFinal,
                                                                          uint64_t nowMs,
                                                                          bool expectTranslation) {
    std::vector<RealtimeSegmentAction> actions;
    const std::string cleanFull = sanitizeCaptionTranscript(rawFinal);

    // Strip all already-committed immutable sentences/clauses from this turn cleanly!
    std::string remaining = cleanFull;
    if (!committedTurnAnchors_.empty()) {
        std::vector<std::vector<std::string>> anchorNorms;
        anchorNorms.reserve(committedTurnAnchors_.size());
        for (const auto& a : committedTurnAnchors_) anchorNorms.push_back(a.tokens);
        stripCommittedTurnAnchors(cleanFull, anchorNorms, remaining);
    }

    auto sentences = splitCaptionSentences(remaining);

    // Cross-turn duplicate prefix guard when no committed anchors exist (e.g. reconnect replay)
    if (committedTurnAnchors_.empty() && activeTailSegId_ == 0 && !segments_.empty()) {
        while (!sentences.empty()) {
            const std::string nCur = normalizeCompareKey(sentences.front());
            if (nCur.empty()) { sentences.erase(sentences.begin()); continue; }
            bool dup = false;
            size_t checked = 0;
            for (auto it = segments_.rbegin(); it != segments_.rend() && checked < 6; ++it, ++checked) {
                if (normalizeCompareKey(it->original) == nCur) { dup = true; break; }
            }
            if (!dup) break;
            sentences.erase(sentences.begin());
        }
    }

    if (sentences.empty()) {
        // NEVER delete an already-visible active tail row! Finalize it cleanly in place if non-empty.
        if (activeTailSegId_ != 0) {
            if (CaptionSegment* cur = findById(activeTailSegId_)) {
                if (trimAscii(cur->original).empty()) {
                    discardSegment(activeTailSegId_);
                } else {
                    cur->streaming = expectTranslation;
                    cur->updatedAtMs = nowMs;
                    actions.push_back(RealtimeSegmentAction{
                        cur->id, cur->original, findPriorSentenceContext(cur->id), cur->translation, true
                    });
                }
            }
        }
        committedTurnAnchors_.clear();
        activeTailSegId_ = 0;
        turnPrevFinal_.clear();
        lastRawInterim_.clear();
        return actions;
    }

    for (size_t k = 0; k < sentences.size(); ++k) {
        const std::string& s = sentences[k];
        if (s.empty()) continue;

        uint64_t segId = 0;
        std::string prevTrans;
        if (k == 0 && activeTailSegId_ != 0) {
            if (CaptionSegment* cur = findById(activeTailSegId_)) {
                cur->original = s;
                cur->streaming = expectTranslation;
                cur->updatedAtMs = nowMs;
                segId = cur->id;
                prevTrans = cur->translation;
            }
            activeTailSegId_ = 0;
        }
        if (segId == 0) {
            CaptionSegment seg;
            seg.id = nextId_++;
            seg.original = s;
            seg.streaming = expectTranslation;
            seg.updatedAtMs = nowMs;
            segId = seg.id;
            segments_.push_back(std::move(seg));
            trimToLimit();
        }
        actions.push_back(RealtimeSegmentAction{
            segId, s, findPriorSentenceContext(segId), std::move(prevTrans), true
        });
    }

    committedTurnAnchors_.clear();
    activeTailSegId_ = 0;
    turnPrevFinal_.clear();
    lastRawInterim_.clear();
    lastActivityMs_ = nowMs;
    return actions;
}

std::vector<RealtimeSegmentAction> CaptionReconciler::sealOpenRealtimeTurn(uint64_t nowMs,
                                                                           bool expectTranslation) {
    std::vector<RealtimeSegmentAction> actions;
    if (activeTailSegId_ != 0) {
        CaptionSegment* seg = findById(activeTailSegId_);
        if (!seg || trimAscii(seg->original).empty()) {
            discardSegment(activeTailSegId_);
        } else {
            seg->streaming = expectTranslation;
            seg->updatedAtMs = nowMs;
            actions.push_back(RealtimeSegmentAction{
                seg->id, seg->original, findPriorSentenceContext(seg->id), seg->translation, true
            });
        }
    }
    committedTurnAnchors_.clear();
    activeTailSegId_ = 0;
    turnPrevFinal_.clear();
    lastRawInterim_.clear();
    return actions;
}

bool CaptionReconciler::updateSegmentTranslation(uint64_t segId,
                                                 const std::string& translationText,
                                                 bool isFinalTranslation,
                                                 uint64_t nowMs) {
    CaptionSegment* seg = findById(segId);
    if (!seg || translationText.empty()) return false;

    if (!isFinalTranslation && !seg->translation.empty()) {
        const std::string nOld = normalizeCompareKey(seg->translation);
        const std::string nNew = normalizeCompareKey(translationText);
        const bool extendsPrefix = !nOld.empty() && nNew.size() > nOld.size() &&
                                   nNew.compare(0, nOld.size(), nOld) == 0;
        // Hold existing translation rock-solid while a revised translation is still streaming shorter
        // than what is already shown — eliminates wipe-to-2-chars / row-height-collapse flicker!
        if (!extendsPrefix && nNew.size() < nOld.size()) {
            return false;
        }
    }

    const bool textChanged = (seg->translation != translationText);
    const bool nextStreaming = isFinalTranslation ? (segId == activeTailSegId_) : true;
    const bool streamChanged = (seg->streaming != nextStreaming);
    seg->translation = translationText;
    seg->sameLanguage = false;
    seg->streaming = nextStreaming;
    seg->updatedAtMs = nowMs;
    lastActivityMs_ = nowMs;
    return textChanged || streamChanged;
}

void CaptionReconciler::markSegmentTranslationDone(uint64_t segId) {
    CaptionSegment* seg = findById(segId);
    if (!seg) return;
    if (segId != activeTailSegId_) {
        seg->streaming = false;
    }
}

void CaptionReconciler::clearSegmentTranslationAndFinish(uint64_t segId) {
    CaptionSegment* seg = findById(segId);
    if (!seg) return;
    seg->translation.clear();
    seg->sameLanguage = true;
    if (segId != activeTailSegId_) {
        seg->streaming = false;
    }
}

std::vector<RealtimeSegmentAction> CaptionReconciler::collectUntranslatedRecent(size_t maxCount) const {
    std::vector<RealtimeSegmentAction> out;
    for (auto it = segments_.rbegin(); it != segments_.rend() && out.size() < maxCount; ++it) {
        if (!it->original.empty() && it->translation.empty()) {
            out.push_back(RealtimeSegmentAction{
                it->id, it->original, findPriorSentenceContext(it->id), {}, (it->id != activeTailSegId_)
            });
        }
    }
    std::reverse(out.begin(), out.end());
    return out;
}

} // namespace hoverdict
