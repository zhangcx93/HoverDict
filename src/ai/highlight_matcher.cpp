#include "ai/ai_internal.h"
#include "common/utf8.h"
#include "dict/lemmatizer.h"
#include "dict/phonetic_utils.h"
#include "ocr/sentence_extractor.h"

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
    return isUnicodeLetterCp(cp) && !isUnspacedScriptCp(cp);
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
    const bool isUnspaced = ai_detail::tokenHasUnspacedScript(needle);

    std::string foldedNeedle;
    foldUtf8WithMap(needle, trMode, collapseSep, isUnspaced, foldedNeedle, nullptr, nullptr);
    if (foldedNeedle.empty()) return spans;

    std::string foldedHay;
    std::vector<size_t> origStarts, origEnds;
    foldUtf8WithMap(haystack, trMode, collapseSep, isUnspaced, foldedHay, &origStarts, &origEnds);

    const bool checkBounds = wholeWord && !isUnspaced;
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

std::string trimHighlightText(const std::string& s) {
    size_t hs = 0, he = s.size();
    trimHighlightSpanBounds(s, hs, he);
    return s.substr(hs, he - hs);
}

bool isSingleCjkIdeographUtf8(const std::string& s) {
    if (s.empty()) return false;
    size_t pos = 0;
    uint32_t cp = decodeUtf8Codepoint(s, pos);
    return pos == s.size() && isCjkIdeographCp(cp);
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

bool tokenHasUnspacedScript(const std::string& s) {
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (isCjkIdeographCp(cp) || isKanaCp(cp) || isUnspacedBrahmicCp(cp)) return true;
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
    const bool isCjk = tokenHasUnspacedScript(needle);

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

    const bool isCjk = tokenHasUnspacedScript(needle);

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

        // Pass 5: Language-agnostic Unicode prefix stem fallback (agglutinative suffixes/particles & inflections)
        const size_t needleCps = countUtf8Codepoints(normNeedle);
        const ScriptCounts needleSc = countScriptsUtf8(normNeedle);
        const bool isWideSpacedStem = (needleCps >= 2 && needleSc.hangul == static_cast<int>(needleCps));
        if (needleCps >= 3 || isWideSpacedStem) {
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

            // Reverse prefix fallback: needle is a slightly inflected/suffixed form of a word in haystack
            if (needleCps >= 5 || (isWideSpacedStem && needleCps >= 3)) {
                const bool trMode = hasTurkishSpecificChars(haystack) || hasTurkishSpecificChars(normNeedle);
                std::string lowNorm = toLowerUtf8(normNeedle, trMode);
                const size_t minTokCps = isWideSpacedStem ? 2 : 4;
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
                    if (tokCps >= minTokCps && tokCps < needleCps &&
                        (tokCps * 100 >= needleCps * 65 || (isWideSpacedStem && needleCps - tokCps <= 2))) {
                        std::string lowTok = toLowerUtf8(tok, trMode);
                        if (lowNorm.size() > lowTok.size() && lowNorm.compare(0, lowTok.size(), lowTok) == 0) {
                            spans.push_back({ tokS, tokE - tokS });
                        }
                    }
                }
                if (!spans.empty()) return spans;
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
                if (res.text.size() >= 2 && !inner.empty()) {
                    size_t tPrev = res.text.size() - 2;
                    while (tPrev > 0 && (static_cast<unsigned char>(res.text[tPrev]) & 0xC0) == 0x80) --tPrev;
                    const uint32_t pCp = decodeUtf8Codepoint(res.text, tPrev);
                    size_t tIn = 0;
                    const uint32_t iCp = decodeUtf8Codepoint(inner, tIn);
                    if (isUnspacedScriptCp(pCp) && isUnspacedScriptCp(iCp)) {
                        res.text.pop_back();
                    }
                }
            }
            if (afterClose < markedText.size() && markedText[afterClose] == ' ') {
                while (!inner.empty() && inner.back() == ' ') inner.pop_back();
                if (!inner.empty() && afterClose + 1 < markedText.size() && markedText[afterClose + 1] != ' ') {
                    size_t tIn = inner.size() - 1;
                    while (tIn > 0 && (static_cast<unsigned char>(inner[tIn]) & 0xC0) == 0x80) --tIn;
                    const uint32_t iCp = decodeUtf8Codepoint(inner, tIn);
                    size_t tNext = afterClose + 1;
                    const uint32_t sCp = decodeUtf8Codepoint(markedText, tNext);
                    if (isUnspacedScriptCp(iCp) && isUnspacedScriptCp(sCp)) {
                        ++afterClose;
                    }
                }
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

    std::string cleanW = ai_detail::trimHighlightText(trimAscii(word));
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

    // Pass 3: Language-agnostic Unicode prefix stem fallback
    const size_t cleanCps = countUtf8Codepoints(cleanW);
    const ScriptCounts cleanSc = countScriptsUtf8(cleanW);
    const bool isWideSpacedStem = (cleanCps >= 2 && cleanSc.hangul == static_cast<int>(cleanCps));
    if (cleanCps >= 3 || isWideSpacedStem) {
        size_t pS = 0, pL = 0;
        if (ai_detail::findWordSpanUnicode(sentence, cleanW, false, pS, pL, preferredRelPos) &&
            (pS == 0 || !isUnicodeWordCharBefore(sentence, pS))) {
            size_t end = pS + pL;
            if (!ai_detail::tokenHasUnspacedScript(cleanW)) {
                while (end < sentence.size() && isUnicodeWordCharAt(sentence, end)) {
                    decodeUtf8Codepoint(sentence, end);
                }
            }
            res.highlights.push_back({ pS, end - pS });
            return res;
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

    s = ai_detail::trimHighlightText(s);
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

namespace {

std::vector<uint32_t> decodeLowerCodepoints(const std::string& s, bool trMode) {
    std::string low = toLowerUtf8(s, trMode);
    std::vector<uint32_t> out;
    for (size_t pos = 0; pos < low.size(); ) out.push_back(decodeUtf8Codepoint(low, pos));
    return out;
}

size_t damerauLevenshteinDistance(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
    const size_t n = a.size(), m = b.size();
    if (n == 0) return m;
    if (m == 0) return n;
    std::vector<size_t> dp((n + 1) * (m + 1), 0);
    auto at = [&](size_t i, size_t j) -> size_t& { return dp[i * (m + 1) + j]; };
    for (size_t i = 0; i <= n; ++i) at(i, 0) = i;
    for (size_t j = 0; j <= m; ++j) at(0, j) = j;
    for (size_t i = 1; i <= n; ++i) {
        for (size_t j = 1; j <= m; ++j) {
            const size_t cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
            size_t best = std::min({ at(i - 1, j) + 1, at(i, j - 1) + 1, at(i - 1, j - 1) + cost });
            if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1]) {
                best = std::min(best, at(i - 2, j - 2) + 1);
            }
            at(i, j) = best;
        }
    }
    return at(n, m);
}

} // namespace

bool shouldReplaceOcrWordWithAiWord(const std::string& ocrWord,
                                    const DictEntry& initialDict,
                                    const std::string& aiWord,
                                    const std::string& aiSentence,
                                    bool fromDirectText) {
    std::string cleanAi = sanitizeAiWord(aiWord);
    if (cleanAi.empty()) return false;

    std::string cleanOcr = trimAscii(ocrWord);
    if (cleanOcr.empty()) return true;

    const bool trMode = hasTurkishSpecificChars(cleanAi) || hasTurkishSpecificChars(cleanOcr);
    std::string lowAi = toLowerUtf8(cleanAi, trMode);
    std::string lowOcr = toLowerUtf8(cleanOcr, trMode);
    if (lowAi == lowOcr) {
        if (initialDict.found || cleanAi == cleanOcr) return false;
        // Preserve valid native capitalization (e.g. German nouns "Weihnachtsmarkt", proper nouns);
        // only replace casing when OCR had garbled internal case (e.g. "protenIx" -> "Protenix")
        // or AI restored capitalization on an all-lowercase token.
        auto isCleanTitleCase = [](const std::string& s) {
            bool firstUpper = false, anyLaterUpper = false;
            size_t idx = 0;
            for (size_t pos = 0; pos < s.size(); ++idx) {
                uint32_t cp = decodeUtf8Codepoint(s, pos);
                if (idx == 0) firstUpper = isUnicodeUpperCp(cp);
                else if (isUnicodeUpperCp(cp)) anyLaterUpper = true;
            }
            return firstUpper && !anyLaterUpper && idx >= 2;
        };
        if (isCleanTitleCase(cleanOcr) && cleanAi == lowAi) return false;
        return true;
    }

    // Never allow AI to "correct" an OCR word into a garbled mojibake string (e.g. "ene" -> "eneHcbKMii").
    if (looksLikeMojibakeToken(cleanAi)) return false;

    // Script-agnostic expansion of unspaced/provisional spans (e.g. CJK/Japanese/Thai compounds)
    // or detachment of grammatical affixes/clitics when offline dict missed the raw token.
    if (ai_detail::tokenHasUnspacedScript(cleanOcr) && cleanAi.find(cleanOcr) != std::string::npos) {
        return true;
    }

    const bool relatedByContainment =
        (lowAi.find(lowOcr) != std::string::npos || lowOcr.find(lowAi) != std::string::npos);
    const bool unspacedProvisional =
        ai_detail::tokenHasUnspacedScript(cleanOcr) && countUtf8Codepoints(cleanOcr) <= 2;

    if (initialDict.found) {
        if (!initialDict.lemma.empty() && toLowerUtf8(initialDict.lemma, trMode) == lowAi) return false;
        if (ai_detail::isLemmaOfToken(lowAi, cleanOcr)) return false;
        if (!aiSentence.empty() &&
            ai_detail::containsWholeWordUnicode(aiSentence, cleanOcr) &&
            !ai_detail::containsWholeWordUnicode(aiSentence, cleanAi)) {
            return false;
        }
    } else if (cleanOcr.find('-') != std::string::npos && !aiSentence.empty() &&
               ai_detail::containsWholeWordUnicode(aiSentence, cleanOcr)) {
        // Protect intact hyphenated compounds (e.g. cross-line "branch-specific") confirmed in the
        // sentence from being truncated to one half ("branch") by a partial-width VLM crop.
        const bool isLeftHalf = (lowOcr.size() > lowAi.size() + 1 &&
                                 lowOcr.compare(0, lowAi.size(), lowAi) == 0 &&
                                 lowOcr[lowAi.size()] == '-');
        const bool isRightHalf = (lowOcr.size() > lowAi.size() + 1 &&
                                  lowOcr.compare(lowOcr.size() - lowAi.size(), lowAi.size(), lowAi) == 0 &&
                                  lowOcr[lowOcr.size() - lowAi.size() - 1] == '-');
        if (isLeftHalf || isRightHalf) return false;
    }

    // Guard against neighbor-word hijacking (e.g. hovering out-of-dictionary "gguf" / "iGluSnFR3" and VLM
    // drifting to nearby "humming" / "injected"):
    // 1) DirectText provides exact DOM/accessibility characters, so never swap to an unrelated word.
    // 2) Even on pixel OCR, when the AI's own `aiSentence` confirms `cleanOcr` literally exists on screen
    //    and `cleanAi` is another word in the sentence or orthographically distant (edit distance > 2), reject.
    if (!relatedByContainment && !unspacedProvisional) {
        if (fromDirectText) return false;
        if (!aiSentence.empty() && ai_detail::containsWholeWordUnicode(aiSentence, cleanOcr)) {
            if (ai_detail::containsWholeWordUnicode(aiSentence, cleanAi)) return false;
            if (damerauLevenshteinDistance(decodeLowerCodepoints(cleanOcr, trMode),
                                           decodeLowerCodepoints(cleanAi, trMode)) > 2) {
                return false;
            }
        }
    }
    return true;
}

namespace ai_detail {

bool isLowercaseMatchedOnlyByAllCapsAcronym(const std::string& surfaceWord,
                                            const DictEntry& dict) {
    if (!dict.found || dict.headword.size() < 3 || surfaceWord.empty()) return false;
    int hwAlpha = 0;
    for (unsigned char c : dict.headword) {
        if (c >= 0x80 || (c >= 'a' && c <= 'z')) return false;
        if (c >= 'A' && c <= 'Z') ++hwAlpha;
        else if (c != '.' && c != '-') return false;
    }
    if (hwAlpha < 3) return false;
    for (unsigned char c : surfaceWord) {
        if (c >= 'a' && c <= 'z') return true;
    }
    return false;
}

} // namespace ai_detail

namespace {

bool looksLikeCodeOrSpecialToken(const std::string& s) {
    bool hasLower = false, hasInternalUpper = false;
    size_t cpIdx = 0;
    for (size_t pos = 0; pos < s.size(); ++cpIdx) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        if ((cp >= '0' && cp <= '9') || cp == '_' || cp == '/' || cp == '\\' || cp == '@') return true;
        if (cp >= 'a' && cp <= 'z') hasLower = true;
        if (cpIdx > 0 && cp >= 'A' && cp <= 'Z') hasInternalUpper = true;
    }
    return hasLower && hasInternalUpper;
}

std::string matchInitialAsciiCase(const std::string& sample, const std::string& replacement) {
    if (sample.empty() || replacement.empty()) return replacement;
    const unsigned char c0 = static_cast<unsigned char>(sample[0]);
    const unsigned char r0 = static_cast<unsigned char>(replacement[0]);
    if (c0 >= 'A' && c0 <= 'Z' && r0 >= 'a' && r0 <= 'z') {
        std::string out = replacement;
        out[0] = static_cast<char>(r0 - 'a' + 'A');
        return out;
    }
    return replacement;
}

bool replaceWholeWordOccurrences(std::string& text, const std::string& fromWord, const std::string& toWord) {
    if (text.empty() || fromWord.empty() || toWord.empty()) return false;
    bool changed = false;
    size_t searchFrom = 0;
    while (searchFrom < text.size()) {
        size_t relS = 0, relL = 0;
        if (!ai_detail::findWordSpanUnicode(text.substr(searchFrom), fromWord, true, relS, relL)) break;
        const size_t absS = searchFrom + relS;
        std::string rep = matchInitialAsciiCase(text.substr(absS, relL), toWord);
        text.replace(absS, relL, rep);
        searchFrom = absS + rep.size();
        changed = true;
    }
    return changed;
}

} // namespace

bool isValidSpellingTypoCorrection(const std::string& ocrWord,
                                   const DictEntry& initialDict,
                                   const std::string& typoOf,
                                   const std::string& correctedWord,
                                   const DictEntry& correctedDict) {
    const std::string cleanTypo = sanitizeAiWord(typoOf);
    const std::string cleanCorr = sanitizeAiWord(correctedWord);
    if (cleanTypo.empty() || cleanCorr.empty()) return false;
    const std::string surface = !trimAscii(ocrWord).empty() ? trimAscii(ocrWord) : cleanTypo;
    if (initialDict.found && !ai_detail::isLowercaseMatchedOnlyByAllCapsAcronym(surface, initialDict)) return false;
    if (!correctedDict.found || looksLikeCodeOrSpecialToken(cleanTypo)) return false;

    const bool trMode = hasTurkishSpecificChars(cleanTypo) || hasTurkishSpecificChars(cleanCorr) ||
                        hasTurkishSpecificChars(ocrWord);
    const std::string lowTypo = toLowerUtf8(cleanTypo, trMode);
    const std::string lowCorr = toLowerUtf8(cleanCorr, trMode);
    if (lowTypo == lowCorr) return false;

    auto hasNonAsciiLatin = [](const std::string& s) {
        for (size_t pos = 0; pos < s.size(); ) {
            if (isLatinExtendedLetterCp(decodeUtf8Codepoint(s, pos))) return true;
        }
        return false;
    };
    if (hasNonAsciiLatin(cleanTypo) && !hasNonAsciiLatin(cleanCorr)) return false;

    const std::string cleanOcr = trimAscii(ocrWord);
    if (!cleanOcr.empty() && toLowerUtf8(cleanOcr, trMode) != lowTypo) return false;

    const auto cpsA = decodeLowerCodepoints(cleanTypo, trMode);
    const auto cpsB = decodeLowerCodepoints(cleanCorr, trMode);
    const size_t minLen = std::min(cpsA.size(), cpsB.size());
    const size_t maxLen = std::max(cpsA.size(), cpsB.size());
    if (minLen < 3 || maxLen > 32 || (maxLen - minLen) > 2) return false;

    const size_t dist = damerauLevenshteinDistance(cpsA, cpsB);
    const size_t maxDist = std::max<size_t>(1, (maxLen + 1) / 3);
    return dist >= 1 && dist <= maxDist && dist * 2 <= maxLen;
}

TypoResolutionResult resolveSpellingTypoCorrection(
    const std::string& inputWord,
    const DictEntry* initialDict,
    AiExplainResult& ioAi,
    const std::string& targetLanguage,
    const std::function<DictEntry(const std::string&)>& dictLookup,
    bool rewriteGeneratedSentence) {
    TypoResolutionResult out;
    if (!ioAi.ok || ioAi.typoOf.empty()) return out;

    const std::string cleanTypo = sanitizeAiWord(ioAi.typoOf);
    const std::string cleanCorr = sanitizeAiWord(ioAi.word);
    DictEntry origDict;
    if (initialDict) origDict = *initialDict;
    else if (!cleanTypo.empty() && dictLookup) origDict = dictLookup(cleanTypo);

    DictEntry corrDict = (!cleanCorr.empty() && dictLookup) ? dictLookup(cleanCorr) : DictEntry{};
    const bool trMode = hasTurkishSpecificChars(cleanTypo) || hasTurkishSpecificChars(cleanCorr) ||
                        hasTurkishSpecificChars(inputWord);
    const std::string lowLang = toLowerAscii(trimAscii(ioAi.sourceLang));
    // Only reject English-only dict matches when the LLM explicitly identified another Latin-script
    // language (e.g. French/Spanish/Turkish/German); allow English loanword typos inside CJK/JA/KO/AR/RU text!
    const bool otherLatinLang =
        (lowLang == "fr" || lowLang == "de" || lowLang == "es" || lowLang == "it" ||
         lowLang == "pt" || lowLang == "tr" || lowLang == "nl" || lowLang == "pl" || lowLang == "vi");
    const std::string lowDictSrc = toLowerAscii(corrDict.source);
    const bool englishOnlyDictMatch = otherLatinLang &&
        (lowDictSrc.empty() || lowDictSrc.find("ecdict") != std::string::npos || lowDictSrc.find("english") != std::string::npos);

    const bool validTypo = !englishOnlyDictMatch &&
        isValidSpellingTypoCorrection(inputWord, origDict, cleanTypo, cleanCorr, corrDict);
    if (!validTypo) {
        const std::string cleanInput = trimAscii(inputWord);
        if (!cleanInput.empty() && !cleanTypo.empty() &&
            toLowerUtf8(cleanTypo, trMode) == toLowerUtf8(cleanInput, trMode)) {
            auto hasLatinExtended = [](const std::string& s) {
                for (size_t pos = 0; pos < s.size(); ) {
                    if (isLatinExtendedLetterCp(decodeUtf8Codepoint(s, pos))) return true;
                }
                return false;
            };
            const std::string loIn = toLowerUtf8(cleanInput, trMode);
            const std::string loCo = toLowerUtf8(cleanCorr, trMode);
            const bool isOcrWordRepair = !rewriteGeneratedSentence && !origDict.found &&
                !cleanCorr.empty() && !looksLikeMojibakeToken(cleanCorr) &&
                ((hasLatinExtended(cleanCorr) && !hasLatinExtended(cleanInput)) ||
                 (loIn.size() >= 3 && loCo.size() > loIn.size() && loCo.compare(0, loIn.size(), loIn) == 0) ||
                 (!ioAi.sentence.text.empty() && ai_detail::containsWholeWordUnicode(ioAi.sentence.text, cleanCorr) &&
                  !ai_detail::containsWholeWordUnicode(ioAi.sentence.text, cleanInput)));
            if (!isOcrWordRepair) {
                out.rejectedForInput = true;
                ioAi.word = cleanInput;
            }
        }
        ioAi.typoOf.clear();
        return out;
    }

    const std::string canonical = !corrDict.headword.empty() ? corrDict.headword : cleanCorr;
    ioAi.word = canonical;
    ioAi.typoOf = cleanTypo;
    corrDict.typoOriginal = cleanTypo;

    if (rewriteGeneratedSentence && !ioAi.sentence.text.empty()) {
        std::vector<std::pair<std::string, std::string>> oldPairs;
        if (!ioAi.alignments.empty() && !ioAi.translation.text.empty()) {
            oldPairs.reserve(ioAi.alignments.size());
            for (const auto& a : ioAi.alignments) {
                if (a.sourceSpans.empty() || a.translationSpans.empty()) continue;
                const auto& sp = a.sourceSpans.front();
                const auto& tp = a.translationSpans.front();
                if (sp.start + sp.length > ioAi.sentence.text.size() ||
                    tp.start + tp.length > ioAi.translation.text.size()) continue;
                std::string sTok = ioAi.sentence.text.substr(sp.start, sp.length);
                replaceWholeWordOccurrences(sTok, cleanTypo, canonical);
                oldPairs.emplace_back(std::move(sTok), ioAi.translation.text.substr(tp.start, tp.length));
            }
        }
        std::string newSent = ioAi.sentence.text;
        if (replaceWholeWordOccurrences(newSent, cleanTypo, canonical)) {
            ioAi.sentence = highlightWordInSentence(newSent, canonical);
            if (!ioAi.translation.text.empty() && !oldPairs.empty()) {
                ioAi.alignments = resolveWordAlignments(ioAi.sentence, ioAi.translation, oldPairs);
            }
        }
    }

    applyAiDictionaryGaps(corrDict, ioAi, targetLanguage, dictLookup);
    out.applied = true;
    out.originalTypo = cleanTypo;
    out.correctedWord = canonical;
    out.correctedDict = std::move(corrDict);
    return out;
}

} // namespace hoverdict
