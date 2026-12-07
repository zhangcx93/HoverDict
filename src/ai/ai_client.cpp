#include "ai/ai_client.h"
#include "ai/http_client.h"
#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "common/i18n.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"
#include "dict/lemmatizer.h"
#include "ocr/sentence_extractor.h"

#include <chrono>

namespace hoverdict {

namespace {

bool matchPrefixAt(const std::string& s, size_t pos, const char* tok, size_t& tokLen) {
    tokLen = std::char_traits<char>::length(tok);
    return pos + tokLen <= s.size() && s.compare(pos, tokLen, tok) == 0;
}

bool matchSuffixAt(const std::string& s, size_t endPos, const char* tok, size_t& tokLen) {
    tokLen = std::char_traits<char>::length(tok);
    return endPos >= tokLen && s.compare(endPos - tokLen, tokLen, tok) == 0;
}

void trimHighlightSpanBounds(const std::string& s, size_t& start, size_t& end) {
    auto isSpaceAt = [&](size_t p, size_t& len) -> bool {
        if (p >= end) return false;
        unsigned char c = static_cast<unsigned char>(s[p]);
        if (c <= 0x20) { len = 1; return true; }
        if (matchPrefixAt(s, p, "\xC2\xA0", len)) return true;       // NBSP
        if (matchPrefixAt(s, p, "\xE3\x80\x80", len)) return true;   // Ideographic space
        return false;
    };
    auto isSpaceBefore = [&](size_t e, size_t& len) -> bool {
        if (e <= start) return false;
        unsigned char c = static_cast<unsigned char>(s[e - 1]);
        if (c <= 0x20) { len = 1; return true; }
        if (matchSuffixAt(s, e, "\xC2\xA0", len)) return true;
        if (matchSuffixAt(s, e, "\xE3\x80\x80", len)) return true;
        return false;
    };

    size_t step = 0;
    while (start < end && isSpaceAt(start, step)) start += step;
    while (end > start && isSpaceBefore(end, step)) end -= step;

    // Also strip stray outer quotes/punctuation if wrapped accidentally inside [[...]]
    const size_t wsStart = start;
    const size_t wsEnd = end;

    static const char* kLeadPunct[] = {
        "\"", "'", "(", "[", "{",
        "\xE2\x80\x9C", "\xE2\x80\x98", // “ ‘
        "\xEF\xBC\x88", "\xE3\x80\x8C", "\xE3\x80\x8E", "\xE3\x80\x8A" // （ 「 『 《
    };
    static const char* kTrailPunct[] = {
        ".", ",", ";", ":", "!", "?", "\"", "'", ")", "]", "}",
        "\xE2\x80\x9D", "\xE2\x80\x99", // ” ’
        "\xEF\xBC\x89", "\xE3\x80\x8D", "\xE3\x80\x8F", "\xE3\x80\x8B", // ） 」 』 》
        "\xE3\x80\x82", "\xEF\xBC\x8C", "\xEF\xBC\x9B", "\xEF\xBC\x9A", "\xEF\xBC\x81", "\xEF\xBC\x9F" // 。 ， ； ： ！ ？
    };

    bool changed = true;
    while (changed && start < end) {
        changed = false;
        while (start < end && isSpaceAt(start, step)) { start += step; changed = true; }
        for (const char* p : kLeadPunct) {
            if (matchPrefixAt(s, start, p, step) && start + step <= end) {
                start += step;
                changed = true;
                break;
            }
        }
    }
    changed = true;
    while (changed && end > start) {
        changed = false;
        while (end > start && isSpaceBefore(end, step)) { end -= step; changed = true; }
        for (const char* p : kTrailPunct) {
            if (matchSuffixAt(s, end, p, step) && end - step >= start) {
                end -= step;
                changed = true;
                break;
            }
        }
    }

    if (start >= end) {
        start = wsStart;
        end = wsEnd;
    }
}

bool isLemmaOfToken(const std::string& candidateBase, const std::string& surfaceToken) {
    std::string lowBase = toLowerAscii(trimAscii(candidateBase));
    std::string lowSurf = toLowerAscii(trimAscii(surfaceToken));
    if (lowBase.empty() || lowSurf.empty() || lowBase == lowSurf) return false;
    auto cands = generateLemmaCandidates(lowSurf);
    for (size_t i = 1; i < cands.size(); ++i) {
        if (cands[i] == lowBase) return true;
    }
    return false;
}

bool isNonCjkWordLetter(uint32_t cp) {
    return isUnicodeLetterCp(cp) && !isCjkIdeographCp(cp) && !isKanaCp(cp) && !isHangulCp(cp);
}

bool isUnicodeWordCharBefore(const std::string& s, size_t bytePos) {
    if (bytePos == 0 || bytePos > s.size()) return false;
    size_t p = bytePos - 1;
    while (p > 0 && (static_cast<unsigned char>(s[p]) & 0xC0) == 0x80) --p;
    size_t tmp = p;
    uint32_t cp = decodeUtf8Codepoint(s, tmp);
    return isNonCjkWordLetter(cp);
}

bool isUnicodeWordCharAt(const std::string& s, size_t bytePos) {
    if (bytePos >= s.size()) return false;
    size_t tmp = bytePos;
    uint32_t cp = decodeUtf8Codepoint(s, tmp);
    return isNonCjkWordLetter(cp);
}

bool tokenHasCjkOrKana(const std::string& s) {
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (isCjkIdeographCp(cp) || isKanaCp(cp)) return true;
    }
    return false;
}

size_t utf8CharCount(const std::string& s) {
    size_t n = 0;
    size_t pos = 0;
    while (pos < s.size()) {
        decodeUtf8Codepoint(s, pos);
        ++n;
    }
    return n;
}

// Finds all occurrences of `needle` inside `haystack` using Unicode case-folding.
std::vector<TextSpan> findAllWordSpansUnicode(const std::string& haystack,
                                              const std::string& needle,
                                              bool wholeWord) {
    std::vector<TextSpan> spans;
    if (haystack.empty() || needle.empty()) return spans;

    const bool trMode = hasTurkishSpecificChars(haystack) || hasTurkishSpecificChars(needle);
    std::string lowNeedle = toLowerUtf8(needle, trMode);
    if (lowNeedle.empty()) return spans;

    // Build lowered haystack while mapping each lowered byte offset back to original haystack byte offset
    std::string lowHay;
    lowHay.reserve(haystack.size() + 8);
    std::vector<size_t> origOffs;
    origOffs.reserve(haystack.size() + 9);

    size_t pos = 0;
    while (pos < haystack.size()) {
        size_t origStart = pos;
        uint32_t cp = decodeUtf8Codepoint(haystack, pos);
        if (cp == 'I' && pos + 1 < haystack.size() &&
            static_cast<unsigned char>(haystack[pos]) == 0xCC &&
            static_cast<unsigned char>(haystack[pos + 1]) == 0x87) {
            pos += 2;
            origOffs.push_back(origStart);
            lowHay.push_back('i');
            continue;
        }
        std::string enc;
        encodeUtf8Codepoint(toLowerCodepoint(cp, trMode), enc);
        for (size_t k = 0; k < enc.size(); ++k) {
            origOffs.push_back(origStart);
            lowHay.push_back(enc[k]);
        }
    }
    origOffs.push_back(haystack.size());

    const bool cjkSubstr = tokenHasCjkOrKana(lowNeedle);
    size_t searchPos = 0;
    while ((searchPos = lowHay.find(lowNeedle, searchPos)) != std::string::npos) {
        size_t endPos = searchPos + lowNeedle.size();
        size_t origS = origOffs[searchPos];
        size_t origE = origOffs[endPos];
        bool ok = true;
        if (wholeWord && !cjkSubstr) {
            bool leftOk = (origS == 0) || !isUnicodeWordCharBefore(haystack, origS);
            bool rightOk = (origE >= haystack.size()) || !isUnicodeWordCharAt(haystack, origE);
            ok = leftOk && rightOk;
        }
        if (ok && origE > origS) {
            spans.push_back({ origS, origE - origS });
        }
        searchPos += std::max<size_t>(1, lowNeedle.size());
    }
    return spans;
}

TextSpan pickBestSpanByRelPos(const std::vector<TextSpan>& spans,
                              size_t textSize,
                              double preferredRelPos) {
    if (spans.size() == 1 || preferredRelPos < 0.0 || textSize == 0) {
        return spans.front();
    }
    double bestDist = 1e9;
    size_t bestIdx = 0;
    for (size_t i = 0; i < spans.size(); ++i) {
        double mid = (static_cast<double>(spans[i].start) + spans[i].length * 0.5) /
                     static_cast<double>(textSize);
        double d = std::fabs(mid - preferredRelPos);
        if (d < bestDist) {
            bestDist = d;
            bestIdx = i;
        }
    }
    return spans[bestIdx];
}

// Finds `needle` inside `haystack` using Unicode case-folding, returning the exact byte span in `haystack`.
bool findWordSpanUnicode(const std::string& haystack,
                         const std::string& needle,
                         bool wholeWord,
                         size_t& outStart,
                         size_t& outLen,
                         double preferredRelPos = -1.0) {
    auto spans = findAllWordSpansUnicode(haystack, needle, wholeWord);
    if (spans.empty()) return false;
    TextSpan best = pickBestSpanByRelPos(spans, haystack.size(), preferredRelPos);
    outStart = best.start;
    outLen = best.length;
    return true;
}

bool containsWholeWordUnicode(const std::string& sentence, const std::string& word) {
    size_t s = 0, l = 0;
    return findWordSpanUnicode(sentence, word, true, s, l);
}

bool isSingleCjkChar(const std::string& s) {
    size_t pos = 0;
    if (s.empty()) return false;
    uint32_t cp = decodeUtf8Codepoint(s, pos);
    return pos == s.size() && isCjkIdeographCp(cp);
}

bool isFlexibleSeparatorCp(uint32_t cp) {
    return cp <= 0x20 || cp == 0x00A0 || cp == 0x3000 ||
           cp == '-' || cp == 0x2010 || cp == 0x2011 || cp == 0x2012 ||
           cp == 0x2013 || cp == 0x2014 || cp == 0x00B7 || cp == 0x30FB;
}

// Strips trailing CJK adjective/adverb modifier particle (的/地/得) when >= 3 CJK chars
// so dictionary glosses like "转瞬即逝的" / "选择性的" align naturally with "转瞬即逝" / "选择性".
std::string stripTrailingCjkModifier(const std::string& s) {
    if (s.size() < 9) return s; // Need at least 3 UTF-8 CJK chars (9 bytes)
    static const char* kSuffixes[] = { "\xE7\x9A\x84", "\xE5\x9C\xB0", "\xE5\xBE\x97" }; // 的 地 得
    for (const char* suf : kSuffixes) {
        if (s.compare(s.size() - 3, 3, suf) == 0) {
            std::string stem = s.substr(0, s.size() - 3);
            // Count CJK/word chars in stem
            size_t pos = 0, cjk = 0;
            while (pos < stem.size()) {
                uint32_t cp = decodeUtf8Codepoint(stem, pos);
                if (isCjkIdeographCp(cp) || isKanaCp(cp) || isUnicodeLetterCp(cp)) ++cjk;
            }
            if (cjk >= 2) return stem;
        }
    }
    return s;
}

std::string buildCompactNormalizedKey(const std::string& s, bool stripCjkMod = true) {
    std::string trimmed = trimAscii(s);
    if (trimmed.empty()) return {};
    size_t hs = 0, he = trimmed.size();
    trimHighlightSpanBounds(trimmed, hs, he);
    trimmed = trimmed.substr(hs, he - hs);
    if (trimmed.empty()) return {};

    const bool trMode = hasTurkishSpecificChars(trimmed);
    const bool isCjk = tokenHasCjkOrKana(trimmed);
    std::string out;
    out.reserve(trimmed.size());
    size_t pos = 0;
    while (pos < trimmed.size()) {
        uint32_t cp = decodeUtf8Codepoint(trimmed, pos);
        if (isFlexibleSeparatorCp(cp)) {
            if (!isCjk && !out.empty() && out.back() != ' ') out.push_back(' ');
            continue;
        }
        encodeUtf8Codepoint(toLowerCodepoint(cp, trMode), out);
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    if (stripCjkMod && isCjk) {
        out = stripTrailingCjkModifier(out);
    }
    return out;
}

// Finds `needle` in `haystack`, tolerating spacing/hyphen variations like "任务结果" <-> "任务 - 结果"
// and "task-outcome" <-> "task outcome", returning exact original byte span in `haystack`.
bool findFlexibleSpanInText(const std::string& haystack,
                            const std::string& needle,
                            double preferredRelPos,
                            TextSpan& outSpan) {
    if (haystack.empty() || needle.empty()) return false;
    const bool isCjk = tokenHasCjkOrKana(needle);

    // 1) Exact Unicode match first
    size_t s = 0, l = 0;
    if (findWordSpanUnicode(haystack, needle, !isCjk, s, l, preferredRelPos)) {
        outSpan = { s, l };
        return true;
    }

    // 2) Flexible whitespace/hyphen-normalized match
    const bool trMode = hasTurkishSpecificChars(haystack) || hasTurkishSpecificChars(needle);
    std::string normNeedle;
    normNeedle.reserve(needle.size());
    {
        size_t p = 0;
        while (p < needle.size()) {
            uint32_t cp = decodeUtf8Codepoint(needle, p);
            if (isFlexibleSeparatorCp(cp)) {
                if (!isCjk && !normNeedle.empty() && normNeedle.back() != ' ') normNeedle.push_back(' ');
                continue;
            }
            encodeUtf8Codepoint(toLowerCodepoint(cp, trMode), normNeedle);
        }
        while (!normNeedle.empty() && normNeedle.back() == ' ') normNeedle.pop_back();
    }
    if (normNeedle.empty()) return false;

    std::string normHay;
    normHay.reserve(haystack.size() + 8);
    std::vector<size_t> origStarts;
    std::vector<size_t> origEnds;
    origStarts.reserve(haystack.size() + 8);
    origEnds.reserve(haystack.size() + 8);

    size_t pos = 0;
    while (pos < haystack.size()) {
        size_t b0 = pos;
        uint32_t cp = decodeUtf8Codepoint(haystack, pos);
        size_t b1 = pos;
        if (isFlexibleSeparatorCp(cp)) {
            if (!isCjk && !normHay.empty() && normHay.back() != ' ') {
                normHay.push_back(' ');
                origStarts.push_back(b0);
                origEnds.push_back(b1);
            }
            continue;
        }
        std::string enc;
        encodeUtf8Codepoint(toLowerCodepoint(cp, trMode), enc);
        for (char c : enc) {
            normHay.push_back(c);
            origStarts.push_back(b0);
            origEnds.push_back(b1);
        }
    }

    std::vector<TextSpan> matches;
    size_t searchPos = 0;
    while ((searchPos = normHay.find(normNeedle, searchPos)) != std::string::npos) {
        size_t endIdx = searchPos + normNeedle.size() - 1;
        size_t origS = origStarts[searchPos];
        size_t origE = origEnds[endIdx];
        bool ok = true;
        if (!isCjk) {
            bool leftOk = (origS == 0) || !isUnicodeWordCharBefore(haystack, origS);
            bool rightOk = (origE >= haystack.size()) || !isUnicodeWordCharAt(haystack, origE);
            ok = leftOk && rightOk;
        }
        if (ok && origE > origS) {
            matches.push_back({ origS, origE - origS });
        }
        searchPos += std::max<size_t>(1, normNeedle.size());
    }
    if (!matches.empty()) {
        outSpan = pickBestSpanByRelPos(matches, haystack.size(), preferredRelPos);
        return true;
    }

    // 3) For non-CJK single-word inflections (e.g. "facilitate" <-> "facilitating")
    if (!isCjk && needle.find(' ') == std::string::npos) {
        HighlightedText hl = highlightWordInSentence(haystack, needle, preferredRelPos);
        if (!hl.highlights.empty()) {
            outSpan = hl.highlights[0];
            return true;
        }
    }
    return false;
}

struct PrimaryGloss {
    std::string text;
    bool isStem = false;
};

size_t countWordTokens(const std::string& s) {
    size_t n = 0, i = 0;
    while (i < s.size()) {
        while (i < s.size() && static_cast<unsigned char>(s[i]) <= 0x20) ++i;
        if (i >= s.size()) break;
        ++n;
        while (i < s.size() && static_cast<unsigned char>(s[i]) > 0x20) ++i;
    }
    return n;
}

size_t countMeaningfulCps(const std::string& s) {
    size_t n = 0, pos = 0;
    while (pos < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (!isFlexibleSeparatorCp(cp)) ++n;
    }
    return n;
}

// Extracts concise lexical glosses from the head of `context_meaning` (before parenthetical notes).
// Example: "任务 - 结果（此处指与特定任务执行相关的神经活动结果）" -> ["任务 - 结果"]
// Example: "有韧性的；不屈不挠的（此处指面对挫折依然坚强）" -> ["有韧性的", "不屈不挠的", "有韧性", "不屈不挠"]
std::vector<PrimaryGloss> extractPrimaryGlosses(const std::string& contextMeaning) {
    std::vector<PrimaryGloss> exacts;
    std::vector<PrimaryGloss> stems;
    if (contextMeaning.empty()) return exacts;

    // Truncate before explanatory parenthetical notes '(' / '（' / '—'
    size_t headEnd = contextMeaning.size();
    for (size_t i = 0; i < contextMeaning.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(contextMeaning[i]);
        if (c == '(') { headEnd = i; break; }
        if (c == 0xEF && i + 2 < contextMeaning.size() &&
            static_cast<unsigned char>(contextMeaning[i + 1]) == 0xBC &&
            static_cast<unsigned char>(contextMeaning[i + 2]) == 0x88) { // （
            headEnd = i;
            break;
        }
        if (c == 0xE2 && i + 2 < contextMeaning.size() &&
            static_cast<unsigned char>(contextMeaning[i + 1]) == 0x80 &&
            static_cast<unsigned char>(contextMeaning[i + 2]) == 0x94) { // —
            headEnd = i;
            break;
        }
    }
    std::string head = trimAscii(contextMeaning.substr(0, headEnd));
    if (head.empty()) return exacts;

    auto stripPosPrefix = [](std::string s) -> std::string {
        s = trimAscii(s);
        static const char* kPos[] = {
            "n.", "v.", "vt.", "vi.", "adj.", "adv.", "prep.", "conj.", "pron.", "a.", "num.", "int."
        };
        std::string low = toLowerAscii(s);
        for (const char* p : kPos) {
            size_t plen = std::strlen(p);
            if (low.size() > plen && low.compare(0, plen, p) == 0 &&
                (s[plen] == ' ' || static_cast<unsigned char>(s[plen]) >= 0x80)) {
                return trimAscii(s.substr(plen));
            }
        }
        return s;
    };

    auto isCommonStopWord = [](const std::string& low) -> bool {
        static const char* kStop[] = {
            "the", "and", "for", "with", "from", "that", "this", "are", "was", "were",
            "has", "have", "had", "not", "into", "onto", "over", "under", "can", "will"
        };
        for (const char* sw : kStop) {
            if (low == sw) return true;
        }
        return false;
    };

    std::vector<std::string> seenKeys;
    auto addGloss = [&](std::string tok, bool isStem) {
        tok = stripPosPrefix(tok);
        if (tok.empty()) return;
        size_t hs = 0, he = tok.size();
        trimHighlightSpanBounds(tok, hs, he);
        tok = tok.substr(hs, he - hs);
        if (tok.empty()) return;

        const bool isCjk = tokenHasCjkOrKana(tok);
        if (isCjk) {
            size_t cps = countMeaningfulCps(tok);
            if (cps < 2 || cps > 12) return;
        } else {
            size_t wcnt = countWordTokens(tok);
            if (wcnt == 0 || wcnt > 4) return;
            size_t letters = 0, p = 0;
            while (p < tok.size()) {
                if (isUnicodeLetterCp(decodeUtf8Codepoint(tok, p))) ++letters;
            }
            if (letters < 3) return;
            if (wcnt == 1 && isCommonStopWord(toLowerAscii(tok))) return;
        }

        std::string key = buildCompactNormalizedKey(tok, false);
        if (key.empty()) return;
        for (const auto& k : seenKeys) {
            if (k == key) return;
        }
        seenKeys.push_back(std::move(key));
        if (isStem) stems.push_back({ std::move(tok), true });
        else exacts.push_back({ std::move(tok), false });
    };

    // Split head by gloss separators: ';', '；', ',', '，', '/', '、', '|'
    std::string cur;
    auto flushCur = [&]() {
        if (cur.empty()) return;
        std::string piece = trimAscii(cur);
        cur.clear();
        if (piece.empty()) return;
        addGloss(piece, false);
        if (tokenHasCjkOrKana(piece)) {
            std::string stripped = stripTrailingCjkModifier(stripPosPrefix(piece));
            if (stripped != stripPosPrefix(piece)) {
                addGloss(stripped, true);
            }
        }
    };

    for (size_t i = 0; i < head.size(); ) {
        unsigned char c = static_cast<unsigned char>(head[i]);
        if (c == ';' || c == ',' || c == '/' || c == '|') {
            flushCur();
            ++i;
        } else if (c == 0xEF && i + 2 < head.size() &&
                   static_cast<unsigned char>(head[i + 1]) == 0xBC &&
                   (static_cast<unsigned char>(head[i + 2]) == 0x9B || // ；
                    static_cast<unsigned char>(head[i + 2]) == 0x8C)) { // ，
            flushCur();
            i += 3;
        } else if (c == 0xE3 && i + 2 < head.size() &&
                   static_cast<unsigned char>(head[i + 1]) == 0x80 &&
                   static_cast<unsigned char>(head[i + 2]) == 0x81) { // 、
            flushCur();
            i += 3;
        } else {
            cur.push_back(head[i]);
            ++i;
        }
    }
    flushCur();

    exacts.insert(exacts.end(), stems.begin(), stems.end());
    return exacts;
}

bool isHighlightSupportedByGlosses(const std::string& hlText,
                                   const std::vector<PrimaryGloss>& primaryGlosses,
                                   const std::string& sourceWord) {
    std::string hlKey = buildCompactNormalizedKey(hlText, true);
    if (hlKey.empty()) return false;

    if (!sourceWord.empty()) {
        std::string swKey = buildCompactNormalizedKey(sourceWord, true);
        if (!swKey.empty() && (hlKey == swKey || isLemmaOfToken(swKey, hlKey) || isLemmaOfToken(hlKey, swKey))) {
            return true;
        }
    }

    const bool hlIsCjk = tokenHasCjkOrKana(hlKey);
    const size_t hlCps = countMeaningfulCps(hlKey);

    for (const auto& g : primaryGlosses) {
        std::string gKey = buildCompactNormalizedKey(g.text, true);
        if (gKey.empty()) continue;
        if (hlKey == gKey) return true;

        if (hlIsCjk && tokenHasCjkOrKana(gKey)) {
            if (hlCps >= 2 && (gKey.find(hlKey) != std::string::npos || hlKey.find(gKey) != std::string::npos)) {
                return true;
            }
            // Count distinct shared CJK ideographs
            std::vector<uint32_t> hlChars;
            size_t p = 0;
            while (p < hlKey.size()) {
                uint32_t cp = decodeUtf8Codepoint(hlKey, p);
                if (isCjkIdeographCp(cp)) hlChars.push_back(cp);
            }
            size_t shared = 0;
            std::vector<uint32_t> counted;
            p = 0;
            while (p < gKey.size()) {
                uint32_t cp = decodeUtf8Codepoint(gKey, p);
                if (!isCjkIdeographCp(cp)) continue;
                bool inHl = false;
                for (uint32_t hc : hlChars) if (hc == cp) { inHl = true; break; }
                bool already = false;
                for (uint32_t cc : counted) if (cc == cp) { already = true; break; }
                if (inHl && !already) {
                    counted.push_back(cp);
                    ++shared;
                }
            }
            if (shared >= 2) return true;
        } else if (!hlIsCjk && !tokenHasCjkOrKana(gKey)) {
            if (hlCps >= 3 && (gKey.find(hlKey) != std::string::npos || hlKey.find(gKey) != std::string::npos)) {
                return true;
            }
            if (isLemmaOfToken(gKey, hlKey) || isLemmaOfToken(hlKey, gKey)) {
                return true;
            }
        }
    }
    return false;
}

// Cross-validates & repairs translated-sentence highlight spans against `highlight_in_translation`,
// `context_meaning` primary glosses, and `sourceWord` so word-order inversion mistakes (e.g. highlighting
// adjacent "选择性" instead of "任务 - 结果") and bloated multi-word spans are corrected automatically
// while preserving valid contextual synonyms (e.g. "遍布" for "ubiquitous").
void reconcileTranslationHighlight(HighlightedText& trans,
                                   const std::string& hlField,
                                   const std::string& contextMeaning,
                                   const std::string& sourceWord,
                                   double srcRelPos) {
    if (trans.text.empty()) return;

    auto primaryGlosses = extractPrimaryGlosses(contextMeaning);

    bool hasGlossSpan = false;
    TextSpan glossSpan{};
    for (const auto& g : primaryGlosses) {
        TextSpan sp{};
        if (findFlexibleSpanInText(trans.text, g.text, srcRelPos, sp)) {
            glossSpan = sp;
            hasGlossSpan = true;
            break;
        }
    }

    bool hasHlFieldSpan = false;
    TextSpan hlFieldSpan{};
    std::string cleanHlField;
    if (!hlField.empty()) {
        cleanHlField = parseHighlightMarkers(hlField).text;
        size_t hs = 0, he = cleanHlField.size();
        trimHighlightSpanBounds(cleanHlField, hs, he);
        cleanHlField = cleanHlField.substr(hs, he - hs);
        if (!cleanHlField.empty()) {
            hasHlFieldSpan = findFlexibleSpanInText(trans.text, cleanHlField, srcRelPos, hlFieldSpan);
        }
    }

    bool hasSrcWordSpan = false;
    TextSpan srcWordSpan{};
    if (!sourceWord.empty()) {
        bool srcEligible = tokenHasCjkOrKana(sourceWord)
            ? (countMeaningfulCps(sourceWord) >= 2)
            : (countMeaningfulCps(sourceWord) >= 3);
        if (srcEligible) {
            hasSrcWordSpan = findFlexibleSpanInText(trans.text, sourceWord, srcRelPos, srcWordSpan);
        }
    }

    auto spanText = [&](const TextSpan& sp) -> std::string {
        if (sp.start >= trans.text.size()) return {};
        return trans.text.substr(sp.start, std::min(sp.length, trans.text.size() - sp.start));
    };

    auto isBloatedWrapper = [&](const TextSpan& outer, const TextSpan& inner) -> bool {
        if (inner.start < outer.start || inner.start + inner.length > outer.start + outer.length) return false;
        if (inner.start == outer.start && inner.length == outer.length) return false;
        std::string oTxt = spanText(outer);
        std::string iTxt = spanText(inner);
        if (tokenHasCjkOrKana(oTxt)) {
            return countMeaningfulCps(oTxt) >= countMeaningfulCps(iTxt) + 2;
        }
        return countWordTokens(oTxt) >= countWordTokens(iTxt) + 2;
    };

    // Case 0: Model produced multiple [[...]] spans (e.g. split "[[任务]] - [[结果]]" or accidental neighbor)
    if (trans.highlights.size() > 1) {
        if (hasGlossSpan) {
            trans.highlights = { glossSpan };
            return;
        }
        std::vector<TextSpan> supported;
        for (const auto& sp : trans.highlights) {
            if (isHighlightSupportedByGlosses(spanText(sp), primaryGlosses, sourceWord)) {
                supported.push_back(sp);
            }
        }
        if (!supported.empty()) {
            trans.highlights = std::move(supported);
        }
        return;
    }

    // Case 1: Model produced a single inline [[...]] span — validate & repair if misaligned or bloated
    if (trans.highlights.size() == 1) {
        const TextSpan inlineSpan = trans.highlights[0];
        const std::string inlineTxt = spanText(inlineSpan);
        const bool inlineSup = isHighlightSupportedByGlosses(inlineTxt, primaryGlosses, sourceWord);
        const bool hlFieldSup = hasHlFieldSpan &&
            isHighlightSupportedByGlosses(spanText(hlFieldSpan), primaryGlosses, sourceWord);

        if (!inlineSup) {
            if (hlFieldSup) {
                trans.highlights = { hlFieldSpan };
            } else if (hasGlossSpan) {
                trans.highlights = { glossSpan };
            } else if (hasSrcWordSpan) {
                trans.highlights = { srcWordSpan };
            }
            return;
        }

        // Tighten bloated span (e.g. "[[具有任务 - 结果的选择性]]" -> "[[任务 - 结果]]")
        if (hasGlossSpan && isBloatedWrapper(inlineSpan, glossSpan)) {
            trans.highlights = { glossSpan };
        } else if (hlFieldSup && isBloatedWrapper(inlineSpan, hlFieldSpan)) {
            trans.highlights = { hlFieldSpan };
        }
        return;
    }

    // Case 2: Model omitted [[...]] markers altogether
    if (hasHlFieldSpan) {
        if (isHighlightSupportedByGlosses(spanText(hlFieldSpan), primaryGlosses, sourceWord) || !hasGlossSpan) {
            trans.highlights = { hlFieldSpan };
        } else {
            trans.highlights = { glossSpan };
        }
    } else if (hasGlossSpan) {
        trans.highlights = { glossSpan };
    } else if (hasSrcWordSpan) {
        trans.highlights = { srcWordSpan };
    }
}

} // namespace

HighlightedText parseHighlightMarkers(const std::string& markedText) {
    HighlightedText res;
    if (markedText.empty()) return res;

    auto parsePair = [&](const std::string& openTag, const std::string& closeTag) -> bool {
        if (markedText.find(openTag) == std::string::npos) return false;
        res.text.clear();
        res.highlights.clear();
        size_t pos = 0;
        bool foundAny = false;
        while (pos < markedText.size()) {
            size_t s = markedText.find(openTag, pos);
            if (s == std::string::npos) {
                res.text.append(markedText, pos, markedText.size() - pos);
                break;
            }
            res.text.append(markedText, pos, s - pos);
            size_t contentStart = s + openTag.size();
            size_t e = markedText.find(closeTag, contentStart);
            if (e == std::string::npos) {
                // Unmatched tag: keep remainder raw
                res.text.append(markedText, s, markedText.size() - s);
                break;
            }
            std::string inner = markedText.substr(contentStart, e - contentStart);
            size_t afterClose = e + closeTag.size();

            // Deduplicate accidental double spaces when model writes "word [[ target ]] next"
            if (!res.text.empty() && res.text.back() == ' ') {
                size_t skip = 0;
                while (skip < inner.size() && inner[skip] == ' ') ++skip;
                if (skip > 0) inner.erase(0, skip);
            }
            if (afterClose < markedText.size() && markedText[afterClose] == ' ') {
                while (!inner.empty() && inner.back() == ' ') inner.pop_back();
            }

            size_t spanStart = res.text.size();
            res.text.append(inner);

            size_t hlStart = 0;
            size_t hlEnd = inner.size();
            trimHighlightSpanBounds(inner, hlStart, hlEnd);
            if (hlEnd > hlStart) {
                res.highlights.push_back({ spanStart + hlStart, hlEnd - hlStart });
                foundAny = true;
            }
            pos = afterClose;
        }
        return foundAny;
    };

    if (parsePair("[[", "]]")) return res;
    if (parsePair("<<", ">>")) return res;
    if (parsePair("**", "**")) return res;

    res.text = markedText;
    return res;
}

HighlightedText highlightWordInSentence(const std::string& sentence,
                                        const std::string& word,
                                        double preferredRelPos) {
    HighlightedText res;
    res.text = sentence;
    if (sentence.empty() || word.empty()) return res;

    std::string cleanW = trimAscii(word);
    size_t ws = 0;
    size_t we = cleanW.size();
    trimHighlightSpanBounds(cleanW, ws, we);
    cleanW = cleanW.substr(ws, we - ws);
    if (cleanW.empty()) return res;

    // Pass 1: Unicode-aware whole-word match (selecting occurrence closest to preferredRelPos if repeated)
    size_t matchS = 0, matchL = 0;
    if (findWordSpanUnicode(sentence, cleanW, true, matchS, matchL, preferredRelPos)) {
        res.highlights.push_back({ matchS, matchL });
        return res;
    }

    // Pass 2: English inflection / lemma-aware whole-word match
    std::string lowSent = toLowerAscii(sentence);
    std::string lowWord = toLowerAscii(cleanW);
    if (res.highlights.empty()) {
        std::vector<TextSpan> lemmaMatches;
        size_t i = 0;
        while (i < lowSent.size()) {
            if (!isAsciiAlpha(lowSent[i])) {
                ++i;
                continue;
            }
            size_t start = i;
            while (i < lowSent.size() && (isAsciiAlpha(lowSent[i]) || lowSent[i] == '\'' || lowSent[i] == '-')) {
                ++i;
            }
            size_t end = i;
            while (end > start && !isAsciiAlpha(lowSent[end - 1])) --end;
            if (end > start) {
                std::string tok = lowSent.substr(start, end - start);
                if (isLemmaOfToken(lowWord, tok)) {
                    lemmaMatches.push_back({ start, end - start });
                }
            }
        }
        if (!lemmaMatches.empty()) {
            res.highlights.push_back(pickBestSpanByRelPos(lemmaMatches, sentence.size(), preferredRelPos));
        }
    }

    // Pass 3: Unicode prefix fallback (handles Turkish agglutinative suffixes like "güneş" in "güneşli"
    // or English over-stemmed "represent" in "representations")
    if (res.highlights.empty() && utf8CharCount(cleanW) >= 3) {
        size_t pS = 0, pL = 0;
        if (findWordSpanUnicode(sentence, cleanW, false, pS, pL, preferredRelPos) &&
            (pS == 0 || !isUnicodeWordCharBefore(sentence, pS))) {
            size_t end = pS + pL;
            if (!tokenHasCjkOrKana(cleanW)) {
                while (end < sentence.size() && isUnicodeWordCharAt(sentence, end)) {
                    size_t tmp = end;
                    decodeUtf8Codepoint(sentence, tmp);
                    end = tmp;
                }
            }
            res.highlights.push_back({ pS, end - pS });
        }
    }
    return res;
}

std::string sanitizeAiWord(const std::string& rawWord) {
    std::string s = trimAscii(rawWord);
    if (s.empty()) return {};

    // Normalize smart quotes / unicode hyphens / soft hyphens
    std::string norm;
    norm.reserve(s.size());
    for (size_t i = 0; i < s.size(); ) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == 0xC2 && i + 1 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0xAD) {
            i += 2; // Strip U+00AD soft hyphen
        } else if (c == 0xE2 && i + 2 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0x80) {
            unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
            if (b2 == 0x98 || b2 == 0x99) {
                norm.push_back('\'');
                i += 3;
                continue;
            }
            if (b2 == 0x90 || b2 == 0x91 || b2 == 0x93 || b2 == 0x94) {
                norm.push_back('-');
                i += 3;
                continue;
            }
            norm.push_back(s[i]);
            ++i;
        } else {
            norm.push_back(s[i]);
            ++i;
        }
    }
    s = std::move(norm);

    // Strip accidental inline highlight markers like [[Protenix]] or **Protenix**
    if (s.find("[[") != std::string::npos ||
        s.find("<<") != std::string::npos ||
        s.find("**") != std::string::npos) {
        s = trimAscii(parseHighlightMarkers(s).text);
    }
    if (s.empty()) return {};

    size_t start = 0;
    size_t end = s.size();
    trimHighlightSpanBounds(s, start, end);
    s = s.substr(start, end - start);
    if (s.empty() || s.size() > 64) return {};

    int spaceCount = 0;
    bool hasWordChar = false;
    for (unsigned char c : s) {
        if (c == '\r' || c == '\n' || c == '\t') return {};
        if (c == ' ') {
            ++spaceCount;
            if (spaceCount > 2) return {}; // Reject full-sentence hallucinations
        } else if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                   (c >= '0' && c <= '9') || c >= 0x80) {
            hasWordChar = true;
        }
    }
    if (!hasWordChar) return {};
    return s;
}

bool shouldReplaceOcrWordWithAiWord(const std::string& ocrWord,
                                    const DictEntry& initialDict,
                                    const std::string& aiWord,
                                    const std::string& aiSentence) {
    std::string cleanAi = sanitizeAiWord(aiWord);
    if (cleanAi.empty()) return false;

    std::string cleanOcr = trimAscii(ocrWord);
    if (cleanOcr.empty()) return true;

    // Provisional single CJK character -> always let VLM expand to the full Chinese compound word!
    if (isSingleCjkChar(cleanOcr) && cleanAi != cleanOcr && cleanAi.find(cleanOcr) != std::string::npos) {
        return true;
    }

    const bool trMode = hasTurkishSpecificChars(cleanAi) || hasTurkishSpecificChars(cleanOcr);
    std::string lowAi = toLowerUtf8(cleanAi, trMode);
    std::string lowOcr = toLowerUtf8(cleanOcr, trMode);

    if (lowAi == lowOcr) {
        return !initialDict.found && cleanAi != cleanOcr;
    }

    if (initialDict.found) {
        if (!initialDict.lemma.empty() && toLowerUtf8(initialDict.lemma, trMode) == lowAi) {
            return false;
        }
        if (isLemmaOfToken(lowAi, cleanOcr)) {
            return false;
        }
        if (!aiSentence.empty() &&
            containsWholeWordUnicode(aiSentence, cleanOcr) &&
            !containsWholeWordUnicode(aiSentence, cleanAi)) {
            return false;
        }
    }

    return true;
}

std::string extractJsonFromLlmOutput(const std::string& llmText) {
    std::string s = llmText;

    // Strip optional reasoning block <think>...</think> emitted by some local reasoning models
    while (true) {
        size_t t0 = s.find("<think>");
        if (t0 == std::string::npos) break;
        size_t t1 = s.find("</think>", t0);
        if (t1 == std::string::npos) {
            s.erase(t0);
            break;
        }
        s.erase(t0, (t1 + 8) - t0);
    }

    // Locate outermost balanced JSON object { ... }
    size_t start = s.find('{');
    if (start == std::string::npos) return {};

    int depth = 0;
    bool inStr = false;
    bool esc = false;
    for (size_t i = start; i < s.size(); ++i) {
        char c = s[i];
        if (inStr) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') inStr = false;
        } else {
            if (c == '"') inStr = true;
            else if (c == '{') ++depth;
            else if (c == '}') {
                if (--depth == 0) {
                    return s.substr(start, i - start + 1);
                }
            }
        }
    }
    return {};
}

namespace {

bool callChatCompletion(const std::string& endpoint,
                        const std::string& model,
                        const std::string& apiKey,
                        const std::string& systemPrompt,
                        const std::string& userText,
                        const std::vector<uint8_t>* jpegImage,
                        int maxTokens,
                        int timeoutMs,
                        const std::atomic<bool>* cancelFlag,
                        std::string& outAssistantText,
                        std::string& outError,
                        bool requireJson = true) {
    JsonValue payload = JsonValue::object();
    payload["model"] = model;
    payload["temperature"] = requireJson ? 0.1 : 0.3;
    payload["max_tokens"] = maxTokens;
    if (requireJson) {
        // Enforce valid JSON via grammar-constrained sampling on llama-server, Ollama, OpenAI, Gemini, DeepSeek!
        JsonValue respFmt = JsonValue::object();
        respFmt["type"] = "json_object";
        payload["response_format"] = std::move(respFmt);
    }

    JsonValue messages = JsonValue::array();

    if (!systemPrompt.empty()) {
        JsonValue sysMsg = JsonValue::object();
        sysMsg["role"] = "system";
        sysMsg["content"] = systemPrompt;
        messages.push_back(std::move(sysMsg));
    }

    JsonValue userMsg = JsonValue::object();
    userMsg["role"] = "user";
    if (jpegImage && !jpegImage->empty()) {
        JsonValue parts = JsonValue::array();

        JsonValue textPart = JsonValue::object();
        textPart["type"] = "text";
        textPart["text"] = userText;
        parts.push_back(std::move(textPart));

        JsonValue imgPart = JsonValue::object();
        imgPart["type"] = "image_url";
        JsonValue imgUrl = JsonValue::object();
        imgUrl["url"] = "data:image/jpeg;base64," + base64Encode(jpegImage->data(), jpegImage->size());
        imgPart["image_url"] = std::move(imgUrl);
        parts.push_back(std::move(imgPart));

        userMsg["content"] = std::move(parts);
    } else {
        userMsg["content"] = userText;
    }
    messages.push_back(std::move(userMsg));
    payload["messages"] = std::move(messages);

    HttpResponse resp = httpPostJson(endpoint, payload.dump(), apiKey, timeoutMs, cancelFlag);
    // Graceful fallback if a custom OpenAI-compatible server rejects response_format with HTTP 400/422
    if (requireJson && (resp.statusCode == 400 || resp.statusCode == 422)) {
        payload.asObjectMut().erase("response_format");
        resp = httpPostJson(endpoint, payload.dump(), apiKey, timeoutMs, cancelFlag);
    }
    if (!resp.ok()) {
        outError = resp.error.empty()
            ? ("HTTP " + std::to_string(resp.statusCode))
            : resp.error;
        return false;
    }

    JsonValue root;
    if (!JsonValue::parse(resp.body, root) || !root.isObject()) {
        outError = "Invalid JSON response from model endpoint";
        return false;
    }
    const auto& choices = root.get("choices");
    if (!choices.isArray() || choices.asArray().empty()) {
        outError = "Model response missing choices";
        return false;
    }
    const auto& msg = choices.asArray()[0].get("message");
    outAssistantText = msg.get("content").asString();
    if (outAssistantText.empty()) {
        outError = "Empty content from model";
        return false;
    }
    return true;
}

std::string stripThinkBlocks(std::string s) {
    while (true) {
        size_t t0 = s.find("<think>");
        if (t0 == std::string::npos) break;
        size_t t1 = s.find("</think>", t0);
        if (t1 == std::string::npos) {
            s.erase(t0);
            break;
        }
        s.erase(t0, (t1 + 8) - t0);
    }
    return trimAscii(s);
}

std::string wrapWordWithBrackets(const std::string& sentence,
                                 const std::string& word,
                                 double preferredRelPos = -1.0) {
    HighlightedText hl = highlightWordInSentence(sentence, word, preferredRelPos);
    if (hl.highlights.empty()) return sentence;
    const auto& sp = hl.highlights[0];
    if (sp.start + sp.length > hl.text.size()) return sentence;
    return hl.text.substr(0, sp.start) + "[[" + hl.text.substr(sp.start, sp.length) + "]]" +
           hl.text.substr(sp.start + sp.length);
}

bool containsCjkChars(const std::string& utf8) {
    for (size_t i = 0; i + 2 < utf8.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(utf8[i]);
        if (c >= 0xE4 && c <= 0xE9) return true;
    }
    return false;
}

} // namespace

std::string formatScreenContextForPrompt(const ScreenContext* screenCtx,
                                         const std::vector<std::string>& nearbyUiTexts) {
    std::string out;
    if (screenCtx && !screenCtx->empty()) {
        out += "Screen context: ";
        if (screenCtx->surfaceKind == "desktop") {
            out += "Windows Desktop (explorer.exe)";
        } else if (screenCtx->surfaceKind == "taskbar") {
            out += "Windows Taskbar (explorer.exe)";
        } else {
            out += (screenCtx->surfaceKind == "fullscreen") ? "Fullscreen app" : "App window";
            if (!screenCtx->windowTitle.empty()) {
                out += " title=\"" + screenCtx->windowTitle + "\"";
            }
            if (!screenCtx->processName.empty()) {
                out += " (process: " + screenCtx->processName + ")";
            }
        }
    }
    if (!nearbyUiTexts.empty()) {
        std::string joined;
        for (const auto& s : nearbyUiTexts) {
            std::string t = trimAscii(s);
            if (t.empty()) continue;
            if (!joined.empty()) joined += " | ";
            if (joined.size() + t.size() > 240) break;
            joined += t;
        }
        if (!joined.empty()) {
            if (!out.empty()) out += "\n";
            out += "Nearby visible UI/screen text: " + joined;
        }
    }
    return out;
}

bool parseAiExplainJson(const std::string& rawLlm,
                        const OcrHit& ocrHit,
                        AiExplainResult& out) {
    std::string jsonText = extractJsonFromLlmOutput(rawLlm);
    if (jsonText.empty()) return false;

    JsonValue obj;
    if (!JsonValue::parse(jsonText, obj) || !obj.isObject()) return false;

    bool hasWordField = obj.has("word") && obj.get("word").isString();
    std::string rawWord = hasWordField ? obj.get("word").asString() : ocrHit.word;
    std::string word = sanitizeAiWord(rawWord);

    bool hasInSentenceField = obj.has("in_sentence") && obj.get("in_sentence").isBool();
    bool inSentence = hasInSentenceField ? obj.get("in_sentence").asBool(true) : true;

    bool hasSentenceField = obj.has("sentence");
    std::string sent;
    if (hasSentenceField) {
        sent = obj.get("sentence").isString() ? trimAscii(obj.get("sentence").asString()) : "";
    } else {
        sent = trimAscii(ocrHit.sentence);
    }

    std::string trans = trimAscii(obj.get("translation").asString());
    std::string hlTrans = trimAscii(obj.get("highlight_in_translation").asString());
    std::string ctx = trimAscii(obj.get("context_meaning").asString());

    // If the model explicitly returned empty "word" when OCR also had no word (blank area),
    // keep out.word empty so Vision fallback won't show a bogus popup.
    if (!word.empty()) {
        out.word = word;
    } else if (hasWordField && trimAscii(rawWord).empty() && ocrHit.word.empty()) {
        out.word.clear();
    } else {
        out.word = ocrHit.word;
    }

    // Never force sentence extraction / translation components when the hovered word is NOT inside a real sentence:
    //  1) Model explicitly reported `"in_sentence": false`
    //  2) Model left `"sentence"` empty
    //  3) In word-lookup mode (`!out.word.empty()`), the returned `"sentence"` is just a standalone word echo
    //     or short non-sentence UI label (e.g. "Play", "Load Game", "Adobe Acrobat", "File Edit View")
    bool suppressSentence = false;
    if (hasInSentenceField && !inSentence) {
        suppressSentence = true;
    } else if (sent.empty()) {
        suppressSentence = true;
    } else if (!out.word.empty()) {
        std::string plainSent = trimAscii(parseHighlightMarkers(sent).text);
        if (!textLooksLikeSentenceContext(plainSent, out.word, false)) {
            suppressSentence = true;
        }
    }

    if (suppressSentence) {
        // Safety net: if a model put the contextual meaning into `translation` while leaving `context_meaning` blank,
        // promote it to `context_meaning` so the user still gets the answer without a bogus sentence box!
        if (ctx.empty() && !trans.empty()) {
            ctx = trimAscii(parseHighlightMarkers(trans).text);
        }
        sent.clear();
        trans.clear();
        hlTrans.clear();
    }

    if (sent.empty() && trans.empty() && ctx.empty()) return false;

    out.sentence = HighlightedText{};
    out.translation = HighlightedText{};

    double ocrRelPos = -1.0;
    if (!ocrHit.sentence.empty() &&
        ocrHit.wordOffsetInSentence != std::string::npos &&
        ocrHit.wordOffsetInSentence < ocrHit.sentence.size()) {
        ocrRelPos = (static_cast<double>(ocrHit.wordOffsetInSentence) + ocrHit.wordLenInSentence * 0.5) /
                    static_cast<double>(ocrHit.sentence.size());
    }

    if (!sent.empty()) {
        if (sent.find("[[") != std::string::npos) {
            out.sentence = parseHighlightMarkers(sent);
            // If the model highlighted the true word in `sentence` while echoing a wrong OCR hint in `word`,
            // recover the highlighted word when `out.word` doesn't even appear in `sentence`.
            if (out.sentence.highlights.size() == 1 && !out.word.empty()) {
                size_t dummyS = 0, dummyL = 0;
                if (!findWordSpanUnicode(out.sentence.text, out.word, false, dummyS, dummyL)) {
                    const auto& sp = out.sentence.highlights[0];
                    if (sp.start + sp.length <= out.sentence.text.size()) {
                        std::string hlWord = sanitizeAiWord(out.sentence.text.substr(sp.start, sp.length));
                        if (!hlWord.empty()) out.word = hlWord;
                    }
                }
            }
            // Validate that inline [[...]] in `sentence` actually matches `out.word` (or its inflection/prefix);
            // if the model accidentally bracketed a different word while `out.word` is present, repair it cleanly.
            if (!out.word.empty() && !out.sentence.highlights.empty()) {
                const auto& sp = out.sentence.highlights[0];
                std::string hlTok = (sp.start + sp.length <= out.sentence.text.size())
                    ? out.sentence.text.substr(sp.start, sp.length)
                    : "";
                std::string kHl = buildCompactNormalizedKey(hlTok, false);
                std::string kW = buildCompactNormalizedKey(out.word, false);
                bool matchesWord = (!kHl.empty() && !kW.empty()) &&
                    (kHl == kW || isLemmaOfToken(kW, kHl) || isLemmaOfToken(kHl, kW) ||
                     (utf8CharCount(kW) >= 3 && kHl.size() > kW.size() && kHl.compare(0, kW.size(), kW) == 0));
                if (!matchesWord || out.sentence.highlights.size() > 1) {
                    auto reHl = highlightWordInSentence(out.sentence.text, out.word, ocrRelPos);
                    if (!reHl.highlights.empty()) {
                        out.sentence = std::move(reHl);
                    }
                }
            }
            if (out.sentence.highlights.empty() && !out.word.empty()) {
                out.sentence = highlightWordInSentence(out.sentence.text, out.word, ocrRelPos);
            }
        } else {
            out.sentence = highlightWordInSentence(sent, out.word, ocrRelPos);
        }

        // Reconcile `out.word` with the exact surface token highlighted in `out.sentence` when
        // the model lemmatized (e.g. "facilitate" for "facilitating", "representation" for
        // "representations") or over-stemmed ("represent" for "representations"), so downstream
        // dictionary lookup and lemmatization UI behave identically to direct OCR word picking.
        const bool isSyntheticMainWord = (!ocrHit.word.empty() && ocrHit.sentence == ocrHit.word &&
                                          toLowerUtf8(out.word) == toLowerUtf8(ocrHit.word));
        if (!isSyntheticMainWord && !out.word.empty() && out.sentence.highlights.size() == 1 &&
            !containsWholeWordUnicode(out.sentence.text, out.word)) {
            const auto& sp = out.sentence.highlights[0];
            if (sp.start + sp.length <= out.sentence.text.size()) {
                std::string hlWord = sanitizeAiWord(out.sentence.text.substr(sp.start, sp.length));
                if (!hlWord.empty() && toLowerUtf8(hlWord) != toLowerUtf8(out.word)) {
                    std::string lowW = toLowerUtf8(out.word);
                    std::string lowHl = toLowerUtf8(hlWord);
                    bool isInflection = isLemmaOfToken(lowW, hlWord);
                    bool isOverStemmedPrefix = (utf8CharCount(lowW) >= 4 && lowHl.size() > lowW.size() &&
                                                lowHl.compare(0, lowW.size(), lowW) == 0);
                    if (isInflection || isOverStemmedPrefix) {
                        out.word = hlWord;
                    }
                }
            }
        }
    }
    if (!trans.empty()) {
        out.translation = parseHighlightMarkers(trans);
        double srcRelPos = ocrRelPos;
        if (!out.sentence.text.empty() && !out.sentence.highlights.empty()) {
            const auto& sp = out.sentence.highlights[0];
            srcRelPos = (static_cast<double>(sp.start) + sp.length * 0.5) /
                        static_cast<double>(out.sentence.text.size());
        }
        reconcileTranslationHighlight(out.translation, hlTrans, ctx, out.word, srcRelPos);
    }
    out.contextMeaning = ctx;
    out.ok = true;
    return true;
}

namespace {

size_t countUtf8Codepoints(const std::string& s) {
    size_t pos = 0, count = 0;
    while (pos < s.size()) {
        decodeUtf8Codepoint(s, pos);
        ++count;
    }
    return count;
}

std::string buildPromptExamplesForHover(const std::string& targetLang) {
    std::string low = toLowerAscii(targetLang);
    if (low.find("traditional") != std::string::npos || low == "zh-hant" || low == "zh-tw") {
        return "Example 1 (word inside a sentence — note [[...]] highlights ONLY the target word's translation, even when word order reverses):\n"
               "{\"word\":\"resilient\",\"context_meaning\":\"有韌性的；堅韌的（此處指面對挫折依然堅強）\",\"in_sentence\":true,"
               "\"sentence\":\"She remained [[resilient]] despite the setback.\","
               "\"translation\":\"儘管遭遇挫折，她依然保持[[堅韌]]。\","
               "\"highlight_in_translation\":\"堅韌\"}\n"
               "Example 2 (game main menu button — NOT in a sentence):\n"
               "{\"word\":\"Play\",\"context_meaning\":\"開始遊戲（遊戲主選單中用於啟動遊戲的按鈕）\",\"in_sentence\":false,"
               "\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\"}\n"
               "Example 3 (music/media app button — NOT in a sentence):\n"
               "{\"word\":\"Play\",\"context_meaning\":\"播放（音樂播放器中的播放控制按鈕）\",\"in_sentence\":false,"
               "\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\"}";
    }
    if (low.find("chinese") != std::string::npos || low == "zh" || low == "zh-hans" || low == "zh-cn") {
        return "Example 1 (word inside a sentence — note [[...]] highlights ONLY the target word's translation, even when word order reverses):\n"
               "{\"word\":\"resilient\",\"context_meaning\":\"有韧性的；坚韧的（此处指面对挫折依然坚强）\",\"in_sentence\":true,"
               "\"sentence\":\"She remained [[resilient]] despite the setback.\","
               "\"translation\":\"尽管遭遇挫折，她依然保持[[坚韧]]。\","
               "\"highlight_in_translation\":\"坚韧\"}\n"
               "Example 2 (game main menu button — NOT in a sentence):\n"
               "{\"word\":\"Play\",\"context_meaning\":\"开始游戏（游戏主菜单中用于启动游戏的按钮）\",\"in_sentence\":false,"
               "\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\"}\n"
               "Example 3 (music/media app button — NOT in a sentence):\n"
               "{\"word\":\"Play\",\"context_meaning\":\"播放（音乐播放器中的播放控制按钮）\",\"in_sentence\":false,"
               "\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\"}";
    }
    if (low.find("turkish") != std::string::npos || low == "tr") {
        return "Example 1 (word inside a sentence — note [[...]] highlights ONLY the target word's translation, even when word order changes):\n"
               "{\"word\":\"resilient\",\"context_meaning\":\"dirençli; zorluklara karşı dayanıklı\",\"in_sentence\":true,"
               "\"sentence\":\"She remained [[resilient]] despite the setback.\","
               "\"translation\":\"Aksiliğe rağmen [[dirençli]] kaldı.\","
               "\"highlight_in_translation\":\"dirençli\"}\n"
               "Example 2 (game main menu button — NOT in a sentence):\n"
               "{\"word\":\"Play\",\"context_meaning\":\"Oyunu Başlat (oyun ana menüsündeki başlatma düğmesi)\",\"in_sentence\":false,"
               "\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\"}\n"
               "Example 3 (music/media app button — NOT in a sentence):\n"
               "{\"word\":\"Play\",\"context_meaning\":\"Oynat (müzik çalardaki oynatma düğmesi)\",\"in_sentence\":false,"
               "\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\"}";
    }
    if (low.find("english") != std::string::npos || low == "en") {
        return "Example 1 (word inside a sentence — note [[...]] highlights ONLY the target word's translation, even when word order changes):\n"
               "{\"word\":\"dayanıklı\",\"context_meaning\":\"resilient; able to withstand or recover quickly from difficulties\",\"in_sentence\":true,"
               "\"sentence\":\"Zorluklara rağmen oldukça [[dayanıklı]] kaldı.\","
               "\"translation\":\"Despite the difficulties, she remained quite [[resilient]].\","
               "\"highlight_in_translation\":\"resilient\"}\n"
               "Example 2 (game main menu button — NOT in a sentence):\n"
               "{\"word\":\"Oyna\",\"context_meaning\":\"Start Game (main menu button to launch the game)\",\"in_sentence\":false,"
               "\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\"}\n"
               "Example 3 (music/media app button — NOT in a sentence):\n"
               "{\"word\":\"Oynat\",\"context_meaning\":\"Play (playback control button in a music/media player)\",\"in_sentence\":false,"
               "\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\"}";
    }
    return "Example 1 (word inside a sentence):\n"
           "{\"word\":\"<exact source word>\",\"context_meaning\":\"<concise 1-line contextual meaning in " + targetLang + ">\",\"in_sentence\":true,"
           "\"sentence\":\"<complete source sentence with [[exact hovered word]]>\",\"translation\":\"<natural translation in " + targetLang + " with [[translated target phrase ONLY]]>\","
           "\"highlight_in_translation\":\"<verbatim translated target phrase without brackets>\"}\n"
           "Example 2 (standalone UI/game/desktop label — NOT in a sentence):\n"
           "{\"word\":\"<exact source word>\",\"context_meaning\":\"<domain-specific meaning in " + targetLang + " based on the visual scene and app UI>\",\"in_sentence\":false,"
           "\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\"}";
}

std::string buildPromptExampleJson(const std::string& targetLang) {
    std::string low = toLowerAscii(targetLang);
    if (low.find("traditional") != std::string::npos || low == "zh-hant" || low == "zh-tw") {
        return "{\"word\":\"resilient\",\"context_meaning\":\"有韌性的；堅韌的（此處指面對挫折依然堅強）\","
               "\"sentence\":\"She remained [[resilient]] despite the setback.\","
               "\"translation\":\"儘管遭遇挫折，她依然保持[[堅韌]]。\","
               "\"highlight_in_translation\":\"堅韌\"}";
    }
    if (low.find("chinese") != std::string::npos || low == "zh" || low == "zh-hans" || low == "zh-cn") {
        return "{\"word\":\"resilient\",\"context_meaning\":\"有韧性的；坚韧的（此处指面对挫折依然坚强）\","
               "\"sentence\":\"She remained [[resilient]] despite the setback.\","
               "\"translation\":\"尽管遭遇挫折，她依然保持[[坚韧]]。\","
               "\"highlight_in_translation\":\"坚韧\"}";
    }
    if (low.find("turkish") != std::string::npos || low == "tr") {
        return "{\"word\":\"resilient\",\"context_meaning\":\"dirençli; zorluklara karşı dayanıklı\","
               "\"sentence\":\"She remained [[resilient]] despite the setback.\","
               "\"translation\":\"Aksiliğe rağmen [[dirençli]] kaldı.\","
               "\"highlight_in_translation\":\"dirençli\"}";
    }
    if (low.find("english") != std::string::npos || low == "en") {
        return "{\"word\":\"dayanıklı\",\"context_meaning\":\"resilient; able to withstand or recover quickly from difficulties\","
               "\"sentence\":\"Zorluklara rağmen oldukça [[dayanıklı]] kaldı.\","
               "\"translation\":\"Despite the difficulties, she remained quite [[resilient]].\","
               "\"highlight_in_translation\":\"resilient\"}";
    }
    return "{\"word\":\"<exact source word>\",\"context_meaning\":\"<concise 1-line contextual meaning in " + targetLang + ">\","
           "\"sentence\":\"<complete source sentence with [[exact target word]]>\",\"translation\":\"<natural translation in " + targetLang + " with [[translated target phrase ONLY]]>\","
           "\"highlight_in_translation\":\"<verbatim translated target phrase without brackets>\"}";
}

std::string buildSourceHintLine(const AppConfig& cfg) {
    std::string preferred = formatSourceLanguagesForPrompt(cfg.sourceLanguages);
    return "User commonly reads " + preferred +
           " (soft hint only — the text at the red ring may be in ANY language such as English, Chinese, Turkish, Arabic, Japanese, etc., or mixed languages, or surrounded by code/math formulas).";
}

bool inputLooksLikeSentence(const std::string& trimmed) {
    if (trimmed.empty()) return false;
    for (unsigned char c : trimmed) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') return true;
        if (c == '.' || c == '?' || c == '!' || c == ',' || c == ';' || c == ':') return true;
    }
    if (trimmed.find("\xE3\x80\x82") != std::string::npos || // 。
        trimmed.find("\xEF\xBC\x8C") != std::string::npos || // ，
        trimmed.find("\xEF\xBC\x9F") != std::string::npos || // ？
        trimmed.find("\xEF\xBC\x81") != std::string::npos || // ！
        trimmed.find("\xEF\xBC\x9B") != std::string::npos || // ；
        trimmed.find("\xD8\x9F") != std::string::npos) {     // ؟
        return true;
    }
    if (isCjkDominantUtf8(trimmed)) {
        return countUtf8Codepoints(trimmed) > 4;
    }
    return false;
}

std::string pickAlternateTargetForSameLangInput(const AppConfig& cfg, const std::string& targetLang) {
    std::string lowTarget = toLowerAscii(targetLang);
    for (const auto& code : cfg.sourceLanguages) {
        std::string name = sourceLanguageEnglishName(code);
        std::string lowName = toLowerAscii(name);
        if (lowTarget.find(lowName) == std::string::npos &&
            !(lowName == "chinese" && isChineseTargetLanguage(targetLang))) {
            return (lowName == "chinese") ? "Simplified Chinese" : name;
        }
    }
    return (lowTarget.find("english") != std::string::npos) ? "Simplified Chinese" : "English";
}

bool inputProbablyMatchesTargetLang(const std::string& text, const std::string& targetLang) {
    std::string low = toLowerAscii(targetLang);
    if (isChineseTargetLanguage(targetLang)) {
        return isCjkDominantUtf8(text);
    }
    if (low.find("turkish") != std::string::npos) {
        return hasTurkishSpecificChars(text);
    }
    if (low.find("arabic") != std::string::npos) {
        size_t pos = 0, ar = 0, total = 0;
        while (pos < text.size()) {
            uint32_t cp = decodeUtf8Codepoint(text, pos);
            if (isUnicodeLetterCp(cp)) {
                ++total;
                if (isArabicCp(cp)) ++ar;
            }
        }
        return total > 0 && ar * 2 >= total;
    }
    if (low.find("russian") != std::string::npos) {
        size_t pos = 0, cyr = 0, total = 0;
        while (pos < text.size()) {
            uint32_t cp = decodeUtf8Codepoint(text, pos);
            if (isUnicodeLetterCp(cp)) {
                ++total;
                if (isCyrillicCp(cp)) ++cyr;
            }
        }
        return total > 0 && cyr * 2 >= total;
    }
    if (low.find("japanese") != std::string::npos) {
        size_t pos = 0;
        while (pos < text.size()) {
            if (isKanaCp(decodeUtf8Codepoint(text, pos))) return true;
        }
        return false;
    }
    if (low.find("korean") != std::string::npos) {
        size_t pos = 0;
        while (pos < text.size()) {
            if (isHangulCp(decodeUtf8Codepoint(text, pos))) return true;
        }
        return false;
    }
    return false;
}

} // namespace

AiExplainResult AiClient::explainAndTranslate(const AppConfig& cfg,
                                              const OcrHit& ocrHit,
                                              const std::vector<uint8_t>& markedRoiJpeg,
                                              const std::atomic<bool>* cancelFlag,
                                              const ScreenContext* screenCtx) {
    auto t0 = std::chrono::steady_clock::now();
    AiExplainResult res;

    const AiProvider prov = cfg.ai.effectiveProvider();
    if (prov == AiProvider::Off) {
        res.errorMessage = "AI disabled";
        return res;
    }

    const std::string targetLang = cfg.targetLanguage.empty() ? "Simplified Chinese" : cfg.targetLanguage;
    const std::string hoverExamples = buildPromptExamplesForHover(targetLang);
    const std::string exampleJson = buildPromptExampleJson(targetLang);
    const std::string sourceHintLine = buildSourceHintLine(cfg);
    const std::string screenContextBlock = formatScreenContextForPrompt(screenCtx, ocrHit.nearbyUiTexts);
    const bool ocrHasSafeSentence =
        ocrHit.hasSentenceContext && !ocrHit.sentence.empty() && !looksLikeGarbledOcrText(ocrHit.sentence);

    // Resolve exclusively from the active provider
    bool isCloud = (prov == AiProvider::CloudApi);
    bool isExternal = (prov == AiProvider::ExternalLocal);
    bool isSplit = cfg.ai.effectiveIsSplit();

    std::string primaryEndpoint = cfg.ai.effectivePrimaryEndpoint();
    std::string primaryModel    = cfg.ai.effectivePrimaryModel();
    std::string primaryKey      = cfg.ai.effectivePrimaryApiKey();
    bool useVision              = cfg.ai.effectiveVisionEnabled();

    std::string transEndpoint   = cfg.ai.effectiveTranslateEndpoint();
    std::string transModel      = cfg.ai.effectiveTranslateModel();
    std::string transKey        = cfg.ai.effectiveTranslateApiKey();

    std::string sourceTag = isCloud ? "API"
                          : (isExternal ? inferExternalServerLabel(primaryEndpoint) : "Built-in");

    if (primaryEndpoint.empty() || primaryModel.empty()) {
        res.errorMessage = "AI endpoint/model not configured";
        return res;
    }

    const std::vector<uint8_t>* imgPtr = (useVision && !markedRoiJpeg.empty()) ? &markedRoiJpeg : nullptr;

    if (isSplit && !transEndpoint.empty() && !transModel.empty()) {
        // ---- TWO-STAGE LOCAL PIPELINE ----
        // Stage 1: Vision model inspects cursor-marked scene image + app metadata to identify the exact word/term,
        // give a rich scene-aware contextual meaning, and decide whether the word sits inside a real sentence.
        OcrHit refined = ocrHit;
        if (!ocrHasSafeSentence) {
            refined.sentence.clear();
        }
        std::string stage1ContextMeaning;
        bool stage1InSentence = ocrHasSafeSentence;
        bool stage1Succeeded = false;

        if (imgPtr) {
            const std::string visionSys =
                "You analyze a screenshot for a visual hover dictionary. A red hollow ring marks the exact mouse cursor position. " +
                sourceHintLine + " "
                "Use EVERYTHING visible in the screenshot and screen metadata — game visuals/menus/HUDs, music/video players, desktop icons/taskbar, web UI/buttons/tabs, IDE/code, surrounding labels, and window title/process — not just the isolated word. "
                "Tasks: "
                "(1) Identify the exact word or compound term under the red ring in whatever language it is written (for CJK extract the natural 1-4 character word/term; for Latin/Turkish/Arabic/Cyrillic keep all diacritics/accents and exact surface form without reducing derived forms; in code/math extract only the meaningful identifier/word without operators/brackets; rejoin hyphenated line breaks; never mistake the red ring for 'O' or '0'; set \"word\" to \"\" if no readable word is at the red ring). "
                "(2) Write a concise 1-line `context_meaning` in " + targetLang + " giving the exact domain-specific meaning right here (e.g., differentiate a game menu button vs music player button vs desktop app icon vs web action vs prose usage). "
                "(3) Set `in_sentence` to true ONLY if the hovered word is genuinely part of a complete prose sentence, dialogue line, tooltip sentence, or code/math statement (note: technical terms, acronyms, and gene/protein/vector codes inside a prose sentence STILL have `in_sentence`: true), and extract that complete sentence into `sentence` (wrapping the hovered occurrence in [[...]]). "
                "If the word is an isolated UI label, button, menu item, tab, desktop icon, app/game title, or HUD tag (NOT in a sentence), you MUST set `\"in_sentence\":false` and `\"sentence\":\"\"` — never echo the single word or glue adjacent menu buttons into a fake sentence. "
                "Output ONLY valid minified JSON with keys in this exact order: {\"word\":\"...\",\"context_meaning\":\"...\",\"in_sentence\":true/false,\"sentence\":\"...\"}";

            std::string visionUser = "Inspect the red ring AND the full visible UI/game/desktop scene. Return the exact hovered word, a scene-accurate " + targetLang + " contextual meaning, and (only if inside a real sentence) the complete sentence.";
            if (!screenContextBlock.empty()) {
                visionUser += "\n" + screenContextBlock;
            }
            if (!ocrHit.word.empty()) {
                visionUser += "\nFast OCR hint (may be wrong, truncated, or missing diacritics — always trust the image pixels): word=\"" + ocrHit.word + "\"";
                if (ocrHasSafeSentence) {
                    visionUser += ", draft_sentence=\"" + ocrHit.sentence + "\"";
                }
            }

            std::string vOut, vErr;
            if (callChatCompletion(primaryEndpoint, primaryModel, primaryKey,
                                   visionSys, visionUser, imgPtr, 280,
                                   cfg.ai.timeoutMs, cancelFlag, vOut, vErr)) {
                std::string vj = extractJsonFromLlmOutput(vOut);
                JsonValue vo;
                if (!vj.empty() && JsonValue::parse(vj, vo) && vo.isObject()) {
                    stage1Succeeded = true;
                    bool hasW = vo.has("word") && vo.get("word").isString();
                    std::string rawW = hasW ? vo.get("word").asString() : "";
                    std::string w = sanitizeAiWord(rawW);
                    std::string s = vo.get("sentence").isString() ? trimAscii(vo.get("sentence").asString()) : "";
                    stage1ContextMeaning = trimAscii(vo.get("context_meaning").asString());
                    if (!w.empty()) refined.word = w;
                    else if (hasW && trimAscii(rawW).empty() && ocrHit.word.empty()) refined.word.clear();

                    bool hasInSent = vo.has("in_sentence") && vo.get("in_sentence").isBool();
                    std::string plainS = trimAscii(parseHighlightMarkers(s).text);
                    bool modelInSent = hasInSent ? vo.get("in_sentence").asBool(true) : !plainS.empty();
                    if (!modelInSent || plainS.empty() || !textLooksLikeSentenceContext(plainS, refined.word, false)) {
                        stage1InSentence = false;
                        refined.sentence.clear();
                    } else {
                        stage1InSentence = true;
                        refined.sentence = s;
                    }
                }
            }
        }
        if (cancelFlag && cancelFlag->load()) return res;

        // If Vision confirmed empty blank area, stop without bogus translation
        if (refined.word.empty() && refined.sentence.empty() && stage1ContextMeaning.empty()) {
            res.errorMessage = "No readable word at cursor";
            return res;
        }

        // Fast-path for non-sentence UI/game/desktop words: Stage 1 already understood the full visual scene
        // and produced `context_meaning` — skip Stage 2 completely so we neither force a fake sentence translation
        // nor waste a second LLM call!
        const std::string plainRefinedSentence = trimAscii(parseHighlightMarkers(refined.sentence).text);
        const bool hasRealSentence = stage1InSentence && !plainRefinedSentence.empty() &&
                                     textLooksLikeSentenceContext(plainRefinedSentence, refined.word, false);
        if (!hasRealSentence && stage1Succeeded && !stage1ContextMeaning.empty()) {
            res.ok = true;
            res.word = refined.word;
            res.contextMeaning = stage1ContextMeaning;
            res.providerLabel = sourceTag + " · " + primaryModel;
            if (res.providerLabel.size() > 28) {
                res.providerLabel = imgPtr ? (sourceTag + " VLM") : sourceTag;
            }
            auto t1 = std::chrono::steady_clock::now();
            res.elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
            return res;
        }

        const bool useDedicatedMt = (!isExternal && cfg.ai.translateIsDedicatedMt) || isDedicatedMtModelName(transModel);
        std::string splitLabel = sourceTag + " Split · " + transModel;
        if (splitLabel.size() > 28) splitLabel = sourceTag + " Split";

        if (!hasRealSentence) {
            // Vision was off or Stage 1 returned no context_meaning on a non-sentence UI label:
            // ask generalist translator (or primary LLM if Stage 2 is a dedicated MT model) for a concise
            // scene/app-aware explanation WITHOUT forcing a sentence or sentence translation!
            std::string ep = useDedicatedMt ? primaryEndpoint : transEndpoint;
            std::string md = useDedicatedMt ? primaryModel : transModel;
            std::string key = useDedicatedMt ? primaryKey : transKey;

            const std::string ctxOnlySys =
                "You are a concise, ultra-accurate multilingual contextual dictionary. "
                "The user hovered over a standalone UI label, button, menu item, icon, or heading (NOT inside a sentence). "
                "Use the Screen context (window title, app process, desktop/fullscreen state) and Nearby visible UI/screen text to infer the exact domain-specific meaning of the hovered word right here in " + targetLang + ". "
                "Do NOT invent or force a sentence or sentence translation: keep `in_sentence` false and `sentence`/`translation` empty.\n" +
                hoverExamples + "\n"
                "Output ONLY valid minified JSON with keys in this exact order: word, context_meaning, in_sentence, sentence, translation, highlight_in_translation.";

            std::string ctxOnlyUser = "Target word: " + refined.word + "\nContext type: Standalone UI label / menu / icon (not in a sentence).";
            if (!screenContextBlock.empty()) {
                ctxOnlyUser += "\n" + screenContextBlock;
            }

            std::string tOut, tErr;
            if (callChatCompletion(ep, md, key, ctxOnlySys, ctxOnlyUser, nullptr, 240,
                                   cfg.ai.timeoutMs, cancelFlag, tOut, tErr, true)) {
                if (parseAiExplainJson(tOut, refined, res)) {
                    res.providerLabel = useDedicatedMt ? (sourceTag + " · " + md) : splitLabel;
                    if (res.providerLabel.size() > 28) res.providerLabel = sourceTag;
                } else {
                    res.errorMessage = "Could not parse context JSON";
                }
            } else {
                res.errorMessage = tErr;
            }
        } else if (useDedicatedMt) {
            // Stage 2A: Native delimiter-preserving prompt for dedicated MT models (e.g. Hy-MT3 1.8B / 7B / 30B-A3B)
            double ocrRelPos = -1.0;
            if (!ocrHit.sentence.empty() &&
                ocrHit.wordOffsetInSentence != std::string::npos &&
                ocrHit.wordOffsetInSentence < ocrHit.sentence.size()) {
                ocrRelPos = (static_cast<double>(ocrHit.wordOffsetInSentence) + ocrHit.wordLenInSentence * 0.5) /
                            static_cast<double>(ocrHit.sentence.size());
            }
            const std::string& srcSentence = plainRefinedSentence;
            std::string markedSrc = (refined.sentence.find("[[") != std::string::npos)
                ? refined.sentence
                : wrapWordWithBrackets(srcSentence, refined.word, ocrRelPos);
            std::string mtUser =
                "Please accurately translate the following text into " + targetLang + ".\n"
                "The text may be in any language, mixed languages, or contain inline math formulas or code identifiers (keep math symbols/code syntax intact while translating prose naturally). "
                "You must retain the exact same [[...]] delimiters around ONLY the exact translated word or phrase corresponding to the [[...]] target word in the source (never shift [[...]] onto an adjacent word even when word order changes). "
                "Translate naturally and completely with zero untranslated common words (preserve only proper nouns, code symbols, or acronyms). "
                "Output ONLY the translated result without any additional explanation:\n\n" +
                markedSrc;

            std::string tOut, tErr;
            if (callChatCompletion(transEndpoint, transModel, transKey,
                                   "", mtUser, nullptr, 640,
                                   cfg.ai.timeoutMs, cancelFlag, tOut, tErr, false)) {
                std::string cleanTrans = stripThinkBlocks(tOut);
                if (cleanTrans.size() >= 2 && cleanTrans.front() == '"' && cleanTrans.back() == '"') {
                    cleanTrans = trimAscii(cleanTrans.substr(1, cleanTrans.size() - 2));
                }
                if (!cleanTrans.empty()) {
                    res.ok = true;
                    res.word = refined.word;
                    res.sentence = (refined.sentence.find("[[") != std::string::npos)
                        ? parseHighlightMarkers(refined.sentence)
                        : highlightWordInSentence(srcSentence, refined.word, ocrRelPos);
                    if (res.sentence.highlights.empty()) {
                        res.sentence = highlightWordInSentence(srcSentence, refined.word, ocrRelPos);
                    }
                    res.translation = parseHighlightMarkers(cleanTrans);
                    res.contextMeaning = stage1ContextMeaning;

                    double srcRelPos = ocrRelPos;
                    if (!res.sentence.text.empty() && !res.sentence.highlights.empty()) {
                        const auto& sp = res.sentence.highlights[0];
                        srcRelPos = (static_cast<double>(sp.start) + sp.length * 0.5) /
                                    static_cast<double>(res.sentence.text.size());
                    }
                    reconcileTranslationHighlight(res.translation, "", stage1ContextMeaning, refined.word, srcRelPos);
                    res.providerLabel = splitLabel;
                } else {
                    res.errorMessage = "Empty translation from dedicated MT model";
                }
            } else {
                res.errorMessage = tErr;
            }
        } else {
            // Stage 2B: Generalist LLM translator (e.g. Qwen3 14B, Qwen3.5 9B, Ollama)
            double ocrRelPos = -1.0;
            if (!ocrHit.sentence.empty() &&
                ocrHit.wordOffsetInSentence != std::string::npos &&
                ocrHit.wordOffsetInSentence < ocrHit.sentence.size()) {
                ocrRelPos = (static_cast<double>(ocrHit.wordOffsetInSentence) + ocrHit.wordLenInSentence * 0.5) /
                            static_cast<double>(ocrHit.sentence.size());
            }
            const std::string markedSrc = (refined.sentence.find("[[") != std::string::npos)
                ? refined.sentence
                : wrapWordWithBrackets(plainRefinedSentence, refined.word, ocrRelPos);
            const std::string transSys =
                "You are a concise, ultra-accurate multilingual dictionary & translator. "
                "The source text may be in any language, mixed languages, or contain inline math equations or code identifiers. "
                "First give a concise 1-line `context_meaning` of the [[target word]] in " + targetLang + " considering both the sentence and any Screen/App context. "
                "Then translate the ENTIRE sentence into natural, idiomatic " + targetLang + " with ZERO untranslated common words (preserve only proper nouns, math expressions, code identifiers, or technical acronyms; if the sentence is already in " + targetLang + ", keep or lightly clarify it in " + targetLang + "). "
                "Inside `translation`, wrap ONLY the exact translated phrase for the [[target word]] (matching your `context_meaning`) in [[...]] — NEVER highlight a neighboring modifier, verb, or noun even when word order reverses between languages. "
                "Copy that exact translated substring (without brackets) into `highlight_in_translation`.\n"
                "Example output: " + exampleJson + "\n"
                "Output ONLY valid minified JSON with keys in this exact order: word, context_meaning, sentence, translation, highlight_in_translation.";

            std::string transUser = "Target word: " + refined.word + "\nSentence: " + markedSrc;
            if (!screenContextBlock.empty()) {
                transUser += "\n" + screenContextBlock;
            }

            std::string tOut, tErr;
            if (callChatCompletion(transEndpoint, transModel, transKey,
                                   transSys, transUser, nullptr, 640,
                                   cfg.ai.timeoutMs, cancelFlag, tOut, tErr, true)) {
                refined.sentence = plainRefinedSentence;
                if (parseAiExplainJson(tOut, refined, res)) {
                    if (res.contextMeaning.empty() && !stage1ContextMeaning.empty()) {
                        res.contextMeaning = stage1ContextMeaning;
                    }
                    res.providerLabel = splitLabel;
                } else {
                    logWarn("Unparseable translator output: " + tOut.substr(0, 240));
                    res.errorMessage = "Could not parse translation JSON";
                }
            } else {
                res.errorMessage = tErr;
            }
        }
    } else {
        // ---- UNIFIED SINGLE-PASS MODE (Local VLM, Local Text LLM, or Cloud OpenAI-Compatible API) ----
        std::string sysPrompt;
        std::string userPrompt;

        if (imgPtr) {
            sysPrompt =
                "You are a fast, precise multilingual visual hover dictionary that understands the FULL screen context — "
                "not just the hovered word, but everything visible on screen (game menus/HUDs/artwork, music/video players, "
                "desktop icons/taskbar, web UI/buttons/tabs, IDEs/code, documents, and app window metadata).\n"
                "A small red hollow ring with outer cross ticks on the screenshot marks the user's cursor. " +
                sourceHintLine + "\n"
                "Tasks:\n"
                "1) Identify the exact word or compound term at the red ring in whatever language it is written (verify against pixels; preserve all diacritics/accents such as Turkish ç/ğ/ı/İ/ö/ş/ü; for Chinese/Japanese/Korean extract the natural 1-4 character word/term around the cursor; if surrounded by math equations or code, extract only the meaningful word/identifier at the red ring without surrounding operators/brackets; if split across a line break with a hyphen, join both halves; keep the exact surface word without reducing derived forms; never mistake the red ring itself for 'O' or '0'; if no readable word is at the red ring, set \"word\" to \"\").\n"
                "2) Give a concise 1-line `context_meaning` in " + targetLang + " grounded in EVERYTHING you can understand from the visual scene, icons, layout, surrounding controls, and Screen/App metadata — put the exact domain-specific equivalent for THIS scene first (never give generic dictionary lists when the game/app/web/desktop context clearly determines the exact meaning).\n"
                "3) Decide whether the hovered word is genuinely inside a complete prose sentence, dialogue line, tooltip sentence, or code/math statement (`in_sentence`: true — note: technical terms, acronyms, and gene/protein/vector/code identifiers appearing inside a prose sentence STILL have `in_sentence`: true), OR is an isolated UI element — such as a button, menu item, tab, navigation label, desktop icon, app/game title, HUD stat label, or standalone heading (`in_sentence`: false).\n"
                "4) ONLY when `in_sentence` is true: extract the COMPLETE source sentence into `sentence` wrapping the exact hovered word occurrence in [[...]], then translate the ENTIRE sentence naturally into " + targetLang + " with ZERO untranslated common words (preserve proper nouns, math formulas, code identifiers, or technical acronyms; if already in " + targetLang + ", keep or clarify naturally). Inside `translation`, wrap ONLY the exact translated phrase corresponding to [[word]] (consistent with your `context_meaning`) inside [[...]] — NEVER highlight an adjacent modifier, verb, or noun even when word order reverses between languages — and copy that exact translated substring (without brackets) into `highlight_in_translation`.\n"
                "5) When `in_sentence` is false (word is NOT inside a sentence): you MUST set `\"in_sentence\":false`, `\"sentence\":\"\"`, `\"translation\":\"\"`, `\"highlight_in_translation\":\"\"`. NEVER force a single word, short button label, or adjacent menu items into a fake sentence, and NEVER invent an example sentence that is not on screen.\n" +
                hoverExamples + "\n"
                "Output ONLY valid minified JSON with keys in this exact order: word, context_meaning, in_sentence, sentence, translation, highlight_in_translation.";

            userPrompt = "Look at the red ring AND the entire visible scene (game/app/web/desktop UI, icons, surrounding labels, and screen context). Identify the hovered word, explain its exact meaning right here in " + targetLang + ", and ONLY extract/translate a sentence if the word is genuinely inside a sentence (otherwise set in_sentence=false and leave sentence/translation empty).";
            if (!screenContextBlock.empty()) {
                userPrompt += "\n" + screenContextBlock;
            }
            if (!ocrHit.word.empty()) {
                userPrompt += "\nFast OCR hint (may be wrong, truncated, or missing diacritics — always trust the image pixels at the red ring): word=\"" + ocrHit.word + "\"";
                if (ocrHasSafeSentence) {
                    userPrompt += ", draft_sentence=\"" + ocrHit.sentence + "\"";
                }
            }
        } else {
            sysPrompt =
                "You are a fast, precise multilingual hover dictionary that understands app, game, desktop, web UI, and prose context. "
                "The input may be in any language, mixed languages, or contain inline math formulas or code identifiers. "
                "Use the Screen context (window title, process, desktop/fullscreen state), Nearby visible UI/screen text, and any containing sentence to give a concise 1-line `context_meaning` in " + targetLang + " with the exact domain-specific meaning for THIS context first. "
                "If a real containing sentence is provided (`in_sentence`: true), keep the exact hovered word wrapped in [[...]] inside `sentence`, translate the ENTIRE sentence into natural, idiomatic " + targetLang + " with ZERO untranslated common words (preserve proper nouns, math formulas, code identifiers, or technical acronyms), wrap ONLY the exact translated phrase for [[word]] (consistent with your `context_meaning`) in [[...]] inside `translation` (never highlight a neighboring word even when word order reverses), and copy it into `highlight_in_translation`. "
                "If the word is NOT inside a sentence (standalone UI button, menu item, icon, tab, or heading), set `\"in_sentence\":false`, `\"sentence\":\"\"`, `\"translation\":\"\"`, `\"highlight_in_translation\":\"\"` — NEVER force or invent a sentence.\n" +
                hoverExamples + "\n"
                "Output ONLY valid minified JSON with keys in this exact order: word, context_meaning, in_sentence, sentence, translation, highlight_in_translation.";

            double ocrRelPos = -1.0;
            if (!ocrHit.sentence.empty() &&
                ocrHit.wordOffsetInSentence != std::string::npos &&
                ocrHit.wordOffsetInSentence < ocrHit.sentence.size()) {
                ocrRelPos = (static_cast<double>(ocrHit.wordOffsetInSentence) + ocrHit.wordLenInSentence * 0.5) /
                            static_cast<double>(ocrHit.sentence.size());
            }
            userPrompt = "Target word: " + ocrHit.word;
            if (ocrHasSafeSentence) {
                userPrompt += "\nSentence: " + wrapWordWithBrackets(ocrHit.sentence, ocrHit.word, ocrRelPos);
            } else {
                userPrompt += "\nContext type: Standalone UI label / menu / icon / heading (not in a sentence — set in_sentence=false and leave sentence/translation empty).";
            }
            if (!screenContextBlock.empty()) {
                userPrompt += "\n" + screenContextBlock;
            }
        }

        std::string llmText, err;
        if (callChatCompletion(primaryEndpoint, primaryModel, primaryKey,
                               sysPrompt, userPrompt, imgPtr, 640,
                               cfg.ai.timeoutMs, cancelFlag, llmText, err)) {
            if (parseAiExplainJson(llmText, ocrHit, res)) {
                res.providerLabel = sourceTag + " · " + primaryModel;
                if (res.providerLabel.size() > 28) {
                    res.providerLabel = isCloud ? "Cloud API" : (imgPtr ? (sourceTag + " VLM") : sourceTag);
                }
            } else {
                logWarn("Unparseable model output: " + llmText.substr(0, 240));
                res.errorMessage = "Could not parse model JSON output";
            }
        } else {
            res.errorMessage = err;
        }
    }

    auto t1 = std::chrono::steady_clock::now();
    res.elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    if (!res.ok) {
        logWarn("AI explain failed (" + res.errorMessage + ")");
    }
    return res;
}

AiExplainResult AiClient::explainOrTranslateText(const AppConfig& cfg,
                                                 const std::string& inputText,
                                                 const std::atomic<bool>* cancelFlag) {
    auto t0 = std::chrono::steady_clock::now();
    AiExplainResult res;

    std::string trimmed = trimAscii(inputText);
    if (trimmed.empty()) return res;

    const AiProvider prov = cfg.ai.effectiveProvider();
    if (prov == AiProvider::Off) {
        res.errorMessage = "AI mode is turned off in Settings";
        return res;
    }

    const std::string targetLang = cfg.targetLanguage.empty() ? "Simplified Chinese" : cfg.targetLanguage;
    const std::string altLang = pickAlternateTargetForSameLangInput(cfg, targetLang);
    const bool sameAsTarget = inputProbablyMatchesTargetLang(trimmed, targetLang);
    const std::string effectiveDest = sameAsTarget ? altLang : targetLang;

    bool isCloud = (prov == AiProvider::CloudApi);
    bool isExternal = (prov == AiProvider::ExternalLocal);
    bool isSplit = cfg.ai.effectiveIsSplit();

    std::string primaryEp = cfg.ai.effectivePrimaryEndpoint();
    std::string primaryMd = cfg.ai.effectivePrimaryModel();
    std::string primaryKey = cfg.ai.effectivePrimaryApiKey();
    std::string transEp = cfg.ai.effectiveTranslateEndpoint();
    std::string transMd = cfg.ai.effectiveTranslateModel();
    std::string transKey = cfg.ai.effectiveTranslateApiKey();

    std::string endpoint = (isSplit && !transEp.empty()) ? transEp : primaryEp;
    std::string model    = (isSplit && !transMd.empty()) ? transMd : primaryMd;
    std::string apiKey   = isSplit ? transKey : primaryKey;
    std::string sourceTag = isCloud ? "API"
                          : (isExternal ? inferExternalServerLabel(primaryEp) : "Built-in");

    if (endpoint.empty() || model.empty()) {
        res.errorMessage = "AI endpoint/model not configured";
        return res;
    }

    bool looksLikeSentence = inputLooksLikeSentence(trimmed);
    bool useDedicatedMt = (!isCloud && isSplit &&
                           ((!isExternal && cfg.ai.translateIsDedicatedMt) || isDedicatedMtModelName(model)));

    // For single-word dictionary examples, dedicated MT models aren't encyclopedias -> use primary VLM/LLM instead
    if (!looksLikeSentence && useDedicatedMt && !primaryEp.empty() && !primaryMd.empty()) {
        endpoint = primaryEp;
        model = primaryMd;
        apiKey = primaryKey;
        useDedicatedMt = false;
    }

    if (looksLikeSentence && useDedicatedMt) {
        std::string mtPrompt =
            "Translate the following text into " + effectiveDest +
            ". Preserve inline math symbols or code identifiers naturally. Note that you should ONLY output the translated result without any additional explanation:\n\n" +
            trimmed;
        std::string llmText, err;
        if (callChatCompletion(endpoint, model, apiKey, "", mtPrompt,
                               nullptr, 640, cfg.ai.timeoutMs, cancelFlag, llmText, err, false)) {
            res.ok = true;
            res.sentence.text = trimmed;
            res.translation.text = stripThinkBlocks(llmText);
            res.providerLabel = sourceTag + " MT · " + model;
            if (res.providerLabel.size() > 28) res.providerLabel = sourceTag + " MT";
        } else {
            res.errorMessage = err;
        }
    } else {
        std::string sysPrompt;
        std::string userPrompt;
        if (looksLikeSentence) {
            sysPrompt =
                "You are a fast, high-accuracy multilingual translator. "
                "If the input is already in " + targetLang + ", translate it naturally into idiomatic " + altLang + ". "
                "Otherwise translate it into natural, idiomatic " + targetLang + " with ZERO untranslated common words (preserve proper nouns, math expressions, code identifiers, and technical acronyms). "
                "Also give a concise 1-line note in " + targetLang + " explaining any key idiom or nuance (or empty string if straightforward). "
                "Output ONLY valid minified JSON: {\"translation\":\"...\",\"context_meaning\":\"...\"}";
            userPrompt = "Text: " + trimmed;
        } else {
            const std::string exampleJson = buildPromptExampleJson(effectiveDest);
            sysPrompt =
                "You are a concise, high-accuracy multilingual dictionary. "
                "The word may be in any language (English, Chinese, Turkish, Arabic, Japanese, etc.). "
                "Give a crisp contextual explanation in " + effectiveDest + " first, then ONE natural example sentence in the SAME language as the input word (wrapping the target word in [[...]]), "
                "plus a FULL natural " + effectiveDest + " translation of that example sentence (translate ALL common words into " + effectiveDest + "). "
                "Wrap ONLY the translated counterpart of the target word (matching your explanation) inside [[...]] and copy it to `highlight_in_translation`.\n"
                "Example output: " + exampleJson + "\n"
                "Output ONLY valid minified JSON with keys in this exact order: word, context_meaning, sentence, translation, highlight_in_translation.";
            userPrompt = "Word: " + trimmed;
        }

        std::string llmText, err;
        if (callChatCompletion(endpoint, model, apiKey, sysPrompt, userPrompt,
                               nullptr, 640, cfg.ai.timeoutMs, cancelFlag, llmText, err, true)) {
            OcrHit synthetic;
            synthetic.word = looksLikeSentence ? "" : trimmed;
            synthetic.sentence = trimmed;
            if (parseAiExplainJson(llmText, synthetic, res)) {
                if (looksLikeSentence) {
                    res.sentence.text = trimmed;
                    res.sentence.highlights.clear();
                }
                res.providerLabel = sourceTag + " · " + model;
                if (res.providerLabel.size() > 28) res.providerLabel = isCloud ? "Cloud API" : sourceTag;
            } else {
                res.ok = true;
                res.sentence.text = trimmed;
                res.translation.text = stripThinkBlocks(llmText);
                res.providerLabel = isCloud ? "Cloud API" : sourceTag;
            }
        } else {
            res.errorMessage = err;
        }
    }

    auto t1 = std::chrono::steady_clock::now();
    res.elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return res;
}

bool AiClient::testConnection(const std::string& endpoint,
                              const std::string& model,
                              const std::string& apiKey,
                              std::string& outMessage,
                              const std::atomic<bool>* cancelFlag) {
    auto t0 = std::chrono::steady_clock::now();
    std::string out, err;
    bool ok = callChatCompletion(
        endpoint, model, apiKey,
        "Reply with JSON {\"ok\":true}.",
        "ping",
        nullptr, 32, 8000, cancelFlag, out, err);
    auto t1 = std::chrono::steady_clock::now();
    int ms = static_cast<int>(std::chrono::duration<double, std::milli>(t1 - t0).count());
    if (ok) {
        outMessage = "Connected (" + std::to_string(ms) + " ms)";
        return true;
    }
    outMessage = "Failed: " + err;
    return false;
}

} // namespace hoverdict
