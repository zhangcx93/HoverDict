#include "ai/ai_internal.h"
#include "common/utf8.h"
#include "dict/lemmatizer.h"

#include <algorithm>
#include <cmath>
#include <cstring>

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

bool isNonCjkWordLetter(uint32_t cp) {
    return isUnicodeLetterCp(cp) && !isCjkIdeographCp(cp) && !isKanaCp(cp) && !isHangulCp(cp);
}

bool isUnicodeWordCharBefore(const std::string& s, size_t bytePos) {
    if (bytePos == 0 || bytePos > s.size()) return false;
    size_t p = bytePos - 1;
    while (p > 0 && (static_cast<unsigned char>(s[p]) & 0xC0) == 0x80) --p;
    size_t tmp = p;
    return isNonCjkWordLetter(decodeUtf8Codepoint(s, tmp));
}

bool isUnicodeWordCharAt(const std::string& s, size_t bytePos) {
    if (bytePos >= s.size()) return false;
    size_t tmp = bytePos;
    return isNonCjkWordLetter(decodeUtf8Codepoint(s, tmp));
}

bool isSingleCjkChar(const std::string& s) {
    if (s.empty()) return false;
    size_t pos = 0;
    uint32_t cp = decodeUtf8Codepoint(s, pos);
    return pos == s.size() && isCjkIdeographCp(cp);
}

bool isAsciiDigitBefore(const std::string& s, size_t bytePos) {
    return bytePos > 0 && bytePos <= s.size() && s[bytePos - 1] >= '0' && s[bytePos - 1] <= '9';
}

bool isAsciiDigitAt(const std::string& s, size_t bytePos) {
    return bytePos < s.size() && s[bytePos] >= '0' && s[bytePos] <= '9';
}

// Lowers UTF-8 text while mapping each folded byte back to its original [start, end) byte range.
void foldUtf8WithMap(const std::string& src,
                     bool trMode,
                     bool collapseSep,
                     bool isCjk,
                     std::string& outFolded,
                     std::vector<size_t>* outStarts,
                     std::vector<size_t>* outEnds) {
    outFolded.clear();
    outFolded.reserve(src.size() + 8);
    if (outStarts) { outStarts->clear(); outStarts->reserve(src.size() + 8); }
    if (outEnds) { outEnds->clear(); outEnds->reserve(src.size() + 8); }

    auto pushBytes = [&](const char* data, size_t len, size_t b0, size_t b1) {
        for (size_t k = 0; k < len; ++k) {
            outFolded.push_back(data[k]);
            if (outStarts) outStarts->push_back(b0);
            if (outEnds) outEnds->push_back(b1);
        }
    };

    size_t pos = 0;
    while (pos < src.size()) {
        size_t b0 = pos;
        uint32_t cp = decodeUtf8Codepoint(src, pos);
        if (cp == 'I' && pos + 1 < src.size() &&
            static_cast<unsigned char>(src[pos]) == 0xCC &&
            static_cast<unsigned char>(src[pos + 1]) == 0x87) {
            pos += 2;
            char ch = 'i';
            pushBytes(&ch, 1, b0, pos);
            continue;
        }
        size_t b1 = pos;
        // Normalize curly apostrophes/quotes, soft hyphens, and fullwidth ASCII alphanumerics
        // so LLM ASCII outputs match smart-quoted/fullwidth screen text cleanly.
        if (cp == 0x00AD) continue;
        if (cp == 0x2018 || cp == 0x2019 || cp == 0x02BC || cp == 0x2032) cp = '\'';
        else if (cp == 0x201C || cp == 0x201D) cp = '"';
        else if ((cp >= 0xFF10 && cp <= 0xFF19) || (cp >= 0xFF21 && cp <= 0xFF3A) || (cp >= 0xFF41 && cp <= 0xFF5A)) {
            cp -= 0xFEE0;
        }
        if (collapseSep && ai_detail::isFlexibleSeparatorCp(cp)) {
            if (!isCjk && !outFolded.empty() && outFolded.back() != ' ') {
                char sp = ' ';
                pushBytes(&sp, 1, b0, b1);
            }
            continue;
        }
        std::string enc;
        encodeUtf8Codepoint(toLowerCodepoint(cp, trMode), enc);
        pushBytes(enc.data(), enc.size(), b0, b1);
    }
    if (collapseSep) {
        while (!outFolded.empty() && outFolded.back() == ' ') {
            outFolded.pop_back();
            if (outStarts) outStarts->pop_back();
            if (outEnds) outEnds->pop_back();
        }
    }
}

std::vector<TextSpan> findMappedSpans(const std::string& haystack,
                                      const std::string& needle,
                                      bool wholeWord,
                                      bool collapseSep) {
    std::vector<TextSpan> spans;
    if (haystack.empty() || needle.empty()) return spans;

    const bool trMode = hasTurkishSpecificChars(haystack) || hasTurkishSpecificChars(needle);
    const bool isCjk = ai_detail::tokenHasCjkOrKana(needle);

    std::string foldedNeedle;
    foldUtf8WithMap(needle, trMode, collapseSep, isCjk, foldedNeedle, nullptr, nullptr);
    if (foldedNeedle.empty()) return spans;

    std::string foldedHay;
    std::vector<size_t> origStarts, origEnds;
    foldUtf8WithMap(haystack, trMode, collapseSep, isCjk, foldedHay, &origStarts, &origEnds);

    const bool checkBounds = wholeWord && !isCjk;
    const bool startDigit = (foldedNeedle.front() >= '0' && foldedNeedle.front() <= '9');
    const bool endDigit = (foldedNeedle.back() >= '0' && foldedNeedle.back() <= '9');
    size_t searchPos = 0;
    while ((searchPos = foldedHay.find(foldedNeedle, searchPos)) != std::string::npos) {
        size_t origS = origStarts[searchPos];
        size_t origE = origEnds[searchPos + foldedNeedle.size() - 1];
        bool ok = !checkBounds ||
                  ((origS == 0 || (!isUnicodeWordCharBefore(haystack, origS) &&
                                   !(startDigit && isAsciiDigitBefore(haystack, origS)))) &&
                   (origE >= haystack.size() || (!isUnicodeWordCharAt(haystack, origE) &&
                                                 !(endDigit && isAsciiDigitAt(haystack, origE)))));
        if (ok && origE > origS) spans.push_back({ origS, origE - origS });
        searchPos += std::max<size_t>(1, foldedNeedle.size());
    }
    return spans;
}

TextSpan pickBestSpanByRelPos(const std::vector<TextSpan>& spans,
                              size_t textSize,
                              double preferredRelPos) {
    if (spans.size() == 1 || preferredRelPos < 0.0 || textSize == 0) return spans.front();
    double bestDist = 1e9;
    size_t bestIdx = 0;
    for (size_t i = 0; i < spans.size(); ++i) {
        double mid = (static_cast<double>(spans[i].start) + spans[i].length * 0.5) /
                     static_cast<double>(textSize);
        double d = std::fabs(mid - preferredRelPos);
        if (d < bestDist) { bestDist = d; bestIdx = i; }
    }
    return spans[bestIdx];
}

} // namespace

namespace ai_detail {

void trimHighlightSpanBounds(const std::string& s, size_t& start, size_t& end) {
    auto isSpaceAt = [&](size_t p, size_t& len) -> bool {
        if (p >= end) return false;
        if (static_cast<unsigned char>(s[p]) <= 0x20) { len = 1; return true; }
        return matchPrefixAt(s, p, "\xC2\xA0", len) || matchPrefixAt(s, p, "\xE3\x80\x80", len);
    };
    auto isSpaceBefore = [&](size_t e, size_t& len) -> bool {
        if (e <= start) return false;
        if (static_cast<unsigned char>(s[e - 1]) <= 0x20) { len = 1; return true; }
        return matchSuffixAt(s, e, "\xC2\xA0", len) || matchSuffixAt(s, e, "\xE3\x80\x80", len);
    };

    size_t step = 0;
    while (start < end && isSpaceAt(start, step)) start += step;
    while (end > start && isSpaceBefore(end, step)) end -= step;
    const size_t wsStart = start, wsEnd = end;

    static constexpr const char* kLeadPunct[] = {
        "\"", "'", "(", "[", "{",
        "\xE2\x80\x9C", "\xE2\x80\x98",
        "\xEF\xBC\x88", "\xE3\x80\x8C", "\xE3\x80\x8E", "\xE3\x80\x8A"
    };
    static constexpr const char* kTrailPunct[] = {
        ".", ",", ";", ":", "!", "?", "\"", "'", ")", "]", "}",
        "\xE2\x80\x9D", "\xE2\x80\x99",
        "\xEF\xBC\x89", "\xE3\x80\x8D", "\xE3\x80\x8F", "\xE3\x80\x8B",
        "\xE3\x80\x82", "\xEF\xBC\x8C", "\xEF\xBC\x9B", "\xEF\xBC\x9A", "\xEF\xBC\x81", "\xEF\xBC\x9F"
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
    if (start >= end) { start = wsStart; end = wsEnd; }
}

bool isLemmaOfToken(const std::string& candidateBase, const std::string& surfaceToken) {
    std::string lowBase = toLowerAscii(trimAscii(candidateBase));
    std::string lowSurf = toLowerAscii(trimAscii(surfaceToken));
    if (lowBase.empty() || lowSurf.empty() || lowBase == lowSurf) return false;
    auto cands = generateLemmaCandidates(lowSurf);
    for (size_t i = 1; i < cands.size(); ++i) if (cands[i] == lowBase) return true;
    return false;
}

bool tokenHasCjkOrKana(const std::string& s) {
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (isCjkIdeographCp(cp) || isKanaCp(cp)) return true;
    }
    return false;
}

bool isFlexibleSeparatorCp(uint32_t cp) {
    return cp <= 0x20 || cp == 0x00A0 || cp == 0x3000 ||
           cp == '-' || cp == 0x2010 || cp == 0x2011 || cp == 0x2012 ||
           cp == 0x2013 || cp == 0x2014 || cp == 0x00B7 || cp == 0x30FB;
}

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
    while (pos < s.size()) if (!isFlexibleSeparatorCp(decodeUtf8Codepoint(s, pos))) ++n;
    return n;
}

bool findWordSpanUnicode(const std::string& haystack,
                         const std::string& needle,
                         bool wholeWord,
                         size_t& outStart,
                         size_t& outLen,
                         double preferredRelPos) {
    auto spans = findMappedSpans(haystack, needle, wholeWord, false);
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

bool findFlexibleSpanInText(const std::string& haystack,
                            const std::string& needle,
                            double preferredRelPos,
                            TextSpan& outSpan) {
    if (haystack.empty() || needle.empty()) return false;
    const bool isCjk = tokenHasCjkOrKana(needle);

    size_t s = 0, l = 0;
    if (findWordSpanUnicode(haystack, needle, !isCjk, s, l, preferredRelPos)) {
        outSpan = { s, l };
        return true;
    }

    auto matches = findMappedSpans(haystack, needle, !isCjk, true);
    if (!matches.empty()) {
        outSpan = pickBestSpanByRelPos(matches, haystack.size(), preferredRelPos);
        return true;
    }

    if (!isCjk && needle.find(' ') == std::string::npos) {
        HighlightedText hl = highlightWordInSentence(haystack, needle, preferredRelPos);
        if (!hl.highlights.empty()) { outSpan = hl.highlights[0]; return true; }
    }
    return false;
}

std::vector<TextSpan> findAllFlexibleSpans(const std::string& haystack,
                                           const std::string& needle) {
    std::vector<TextSpan> spans;
    if (haystack.empty() || needle.empty()) return spans;

    const bool isCjk = tokenHasCjkOrKana(needle);

    // Pass 1: Exact Unicode match (whole-word for non-CJK, substring for CJK/Kana)
    spans = findMappedSpans(haystack, needle, !isCjk, false);
    if (!spans.empty()) return spans;

    // Pass 2: Flexible separator match (hyphens / spaces / middle dots)
    spans = findMappedSpans(haystack, needle, !isCjk, true);
    if (!spans.empty()) return spans;

    // Pass 3: Tokens containing symbols/code/math (e.g. "C++", "L(θ)", "dictMgr_")
    if (!isCjk) {
        bool hasNonLetterEdge = false;
        size_t p = 0;
        uint32_t firstCp = decodeUtf8Codepoint(needle, p);
        uint32_t lastCp = firstCp;
        while (p < needle.size()) lastCp = decodeUtf8Codepoint(needle, p);
        if (!isNonCjkWordLetter(firstCp) || !isNonCjkWordLetter(lastCp)) hasNonLetterEdge = true;
        if (hasNonLetterEdge) {
            spans = findMappedSpans(haystack, needle, false, false);
            if (!spans.empty()) return spans;
        }
    }

    // Pass 4: Single-word English inflection / bidirectional lemma / possessive fallback
    if (!isCjk && needle.find(' ') == std::string::npos) {
        std::string normNeedle = normalizeQuotesAndHyphens(needle);
        if (normNeedle.size() >= 4 &&
            normNeedle.compare(normNeedle.size() - 2, 2, "'s") == 0) {
            spans = findMappedSpans(haystack, normNeedle.substr(0, normNeedle.size() - 2), true, false);
            if (!spans.empty()) return spans;
        }

        std::string lowSent = toLowerAscii(haystack);
        std::string lowWord = toLowerAscii(normNeedle);
        const auto needleLemmas = generateLemmaCandidates(lowWord);
        auto sharesEnglishLemma = [&](const std::string& tok) -> bool {
            if (isLemmaOfToken(lowWord, tok) || isLemmaOfToken(tok, lowWord)) return true;
            if (needleLemmas.size() <= 1) return false;
            auto tokLemmas = generateLemmaCandidates(tok);
            for (const auto& nl : needleLemmas) {
                if (nl.size() < 3) continue;
                for (const auto& tl : tokLemmas) {
                    if (nl == tl) return true;
                }
            }
            return false;
        };

        for (size_t i = 0; i < lowSent.size(); ) {
            if (!isAsciiAlpha(lowSent[i])) { ++i; continue; }
            size_t start = i;
            while (i < lowSent.size() && (isAsciiAlpha(lowSent[i]) || lowSent[i] == '\'' || lowSent[i] == '-')) ++i;
            size_t end = i;
            while (end > start && !isAsciiAlpha(lowSent[end - 1])) --end;
            if (end > start && sharesEnglishLemma(lowSent.substr(start, end - start))) {
                spans.push_back({ start, end - start });
            }
        }
        if (!spans.empty()) return spans;

        // Pass 5: Unicode prefix fallback (Turkish agglutination / English over-stemming / reverse prefix)
        const size_t needleCps = countUtf8Codepoints(normNeedle);
        if (needleCps >= 3) {
            auto pref = findMappedSpans(haystack, normNeedle, false, false);
            for (const auto& sp : pref) {
                if (sp.start == 0 || !isUnicodeWordCharBefore(haystack, sp.start)) {
                    size_t end = sp.start + sp.length;
                    while (end < haystack.size() && isUnicodeWordCharAt(haystack, end)) {
                        decodeUtf8Codepoint(haystack, end);
                    }
                    spans.push_back({ sp.start, end - sp.start });
                }
            }
            if (!spans.empty()) return spans;

            // Reverse prefix fallback: needle is a slightly inflected/longer form of a word in haystack
            // (e.g. needle="algoritmaları" vs haystack="algoritma").
            if (needleCps >= 5) {
                const bool trMode = hasTurkishSpecificChars(haystack) || hasTurkishSpecificChars(normNeedle);
                std::string lowNorm = toLowerUtf8(normNeedle, trMode);
                for (size_t pos = 0; pos < haystack.size(); ) {
                    size_t tokS = pos;
                    uint32_t cp = decodeUtf8Codepoint(haystack, pos);
                    if (!isNonCjkWordLetter(cp)) continue;
                    while (pos < haystack.size()) {
                        size_t next = pos;
                        uint32_t ncp = decodeUtf8Codepoint(haystack, next);
                        if (!isNonCjkWordLetter(ncp)) break;
                        pos = next;
                    }
                    size_t tokE = pos;
                    std::string tok = haystack.substr(tokS, tokE - tokS);
                    const size_t tokCps = countUtf8Codepoints(tok);
                    if (tokCps >= 4 && tokCps < needleCps && tokCps * 100 >= needleCps * 65) {
                        std::string lowTok = toLowerUtf8(tok, trMode);
                        if (lowNorm.size() > lowTok.size() && lowNorm.compare(0, lowTok.size(), lowTok) == 0) {
                            spans.push_back({ tokS, tokE - tokS });
                        }
                    }
                }
            }
        }
    } else if (!isCjk) {
        // Multi-word fallback: strip an extraneous leading English article/infinitive marker
        // (e.g. LLM wrote "to shape" or "the Edo period" when text has "shaped" or "Edo period").
        std::string lowN = toLowerAscii(needle);
        static constexpr const char* kLeadMarkers[] = { "the ", "to ", "a ", "an " };
        for (const char* pref : kLeadMarkers) {
            size_t plen = std::strlen(pref);
            if (lowN.size() > plen + 2 && lowN.compare(0, plen, pref) == 0) {
                std::string rest = trimAscii(needle.substr(plen));
                if (!rest.empty()) {
                    spans = findAllFlexibleSpans(haystack, rest);
                    if (!spans.empty()) return spans;
                }
                break;
            }
        }
    }
    return spans;
}

std::string wrapWordWithBrackets(const std::string& sentence,
                                 const std::string& word,
                                 double preferredRelPos) {
    HighlightedText hl = highlightWordInSentence(sentence, word, preferredRelPos);
    if (hl.highlights.empty()) return sentence;
    const auto& sp = hl.highlights[0];
    if (sp.start + sp.length > hl.text.size()) return sentence;
    return hl.text.substr(0, sp.start) + "[[" + hl.text.substr(sp.start, sp.length) + "]]" +
           hl.text.substr(sp.start + sp.length);
}

} // namespace ai_detail

HighlightedText parseHighlightMarkers(const std::string& markedText) {
    HighlightedText res;
    if (markedText.empty()) return res;

    auto parsePair = [&](const char* openTag, const char* closeTag) -> bool {
        const size_t openLen = std::strlen(openTag), closeLen = std::strlen(closeTag);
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
            size_t contentStart = s + openLen;
            size_t e = markedText.find(closeTag, contentStart);
            if (e == std::string::npos) {
                res.text.append(markedText, s, markedText.size() - s);
                break;
            }
            std::string inner = markedText.substr(contentStart, e - contentStart);
            size_t afterClose = e + closeLen;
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
            size_t hlStart = 0, hlEnd = inner.size();
            ai_detail::trimHighlightSpanBounds(inner, hlStart, hlEnd);
            if (hlEnd > hlStart) {
                res.highlights.push_back({ spanStart + hlStart, hlEnd - hlStart });
                foundAny = true;
            }
            pos = afterClose;
        }
        return foundAny;
    };

    if (parsePair("[[", "]]") || parsePair("<<", ">>") || parsePair("**", "**")) return res;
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
    size_t ws = 0, we = cleanW.size();
    ai_detail::trimHighlightSpanBounds(cleanW, ws, we);
    cleanW = cleanW.substr(ws, we - ws);
    if (cleanW.empty()) return res;

    // Pass 1: Unicode-aware whole-word match
    size_t matchS = 0, matchL = 0;
    if (ai_detail::findWordSpanUnicode(sentence, cleanW, true, matchS, matchL, preferredRelPos)) {
        res.highlights.push_back({ matchS, matchL });
        return res;
    }

    // Pass 2: English inflection / lemma-aware whole-word match
    std::string lowSent = toLowerAscii(sentence);
    std::string lowWord = toLowerAscii(cleanW);
    std::vector<TextSpan> lemmaMatches;
    for (size_t i = 0; i < lowSent.size(); ) {
        if (!isAsciiAlpha(lowSent[i])) { ++i; continue; }
        size_t start = i;
        while (i < lowSent.size() && (isAsciiAlpha(lowSent[i]) || lowSent[i] == '\'' || lowSent[i] == '-')) ++i;
        size_t end = i;
        while (end > start && !isAsciiAlpha(lowSent[end - 1])) --end;
        if (end > start && ai_detail::isLemmaOfToken(lowWord, lowSent.substr(start, end - start))) {
            lemmaMatches.push_back({ start, end - start });
        }
    }
    if (!lemmaMatches.empty()) {
        res.highlights.push_back(pickBestSpanByRelPos(lemmaMatches, sentence.size(), preferredRelPos));
        return res;
    }

    // Pass 3: Unicode prefix fallback (Turkish agglutination / English over-stemming)
    if (countUtf8Codepoints(cleanW) >= 3) {
        size_t pS = 0, pL = 0;
        if (ai_detail::findWordSpanUnicode(sentence, cleanW, false, pS, pL, preferredRelPos) &&
            (pS == 0 || !isUnicodeWordCharBefore(sentence, pS))) {
            size_t end = pS + pL;
            if (!ai_detail::tokenHasCjkOrKana(cleanW)) {
                while (end < sentence.size() && isUnicodeWordCharAt(sentence, end)) {
                    decodeUtf8Codepoint(sentence, end);
                }
            }
            res.highlights.push_back({ pS, end - pS });
        }
    }
    return res;
}

std::string sanitizeAiWord(const std::string& rawWord) {
    std::string s = normalizeQuotesAndHyphens(trimAscii(rawWord));
    if (s.empty()) return {};

    if (s.find("[[") != std::string::npos || s.find("<<") != std::string::npos || s.find("**") != std::string::npos) {
        s = trimAscii(parseHighlightMarkers(s).text);
    }
    if (s.empty()) return {};

    size_t start = 0, end = s.size();
    ai_detail::trimHighlightSpanBounds(s, start, end);
    s = s.substr(start, end - start);
    if (s.empty() || s.size() > 64) return {};

    int spaceCount = 0;
    bool hasWordChar = false;
    for (unsigned char c : s) {
        if (c == '\r' || c == '\n' || c == '\t') return {};
        if (c == ' ') {
            if (++spaceCount > 2) return {};
        } else if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c >= 0x80) {
            hasWordChar = true;
        }
    }
    return hasWordChar ? s : std::string{};
}

bool shouldReplaceOcrWordWithAiWord(const std::string& ocrWord,
                                    const DictEntry& initialDict,
                                    const std::string& aiWord,
                                    const std::string& aiSentence) {
    std::string cleanAi = sanitizeAiWord(aiWord);
    if (cleanAi.empty()) return false;

    std::string cleanOcr = trimAscii(ocrWord);
    if (cleanOcr.empty()) return true;
    if (isSingleCjkChar(cleanOcr) && cleanAi != cleanOcr && cleanAi.find(cleanOcr) != std::string::npos) {
        return true;
    }

    const bool trMode = hasTurkishSpecificChars(cleanAi) || hasTurkishSpecificChars(cleanOcr);
    std::string lowAi = toLowerUtf8(cleanAi, trMode);
    std::string lowOcr = toLowerUtf8(cleanOcr, trMode);
    if (lowAi == lowOcr) return !initialDict.found && cleanAi != cleanOcr;

    if (initialDict.found) {
        if (!initialDict.lemma.empty() && toLowerUtf8(initialDict.lemma, trMode) == lowAi) return false;
        if (ai_detail::isLemmaOfToken(lowAi, cleanOcr)) return false;
        if (!aiSentence.empty() &&
            ai_detail::containsWholeWordUnicode(aiSentence, cleanOcr) &&
            !ai_detail::containsWholeWordUnicode(aiSentence, cleanAi)) {
            return false;
        }
    }
    return true;
}

} // namespace hoverdict
