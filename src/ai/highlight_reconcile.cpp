#include "ai/ai_internal.h"
#include "common/utf8.h"
#include "ocr/sentence_extractor.h"

#include <algorithm>
#include <cstring>

namespace hoverdict::ai_detail {

std::string stripLeadingPosPrefix(std::string s, bool knownPosOnly) {
    s = trimAscii(s);
    if (knownPosOnly) {
        static constexpr const char* kPos[] = {
            "n.", "v.", "vt.", "vi.", "adj.", "adv.", "prep.", "conj.", "pron.", "a.", "num.", "int.", "phr."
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
    }

    for (int pass = 0; pass < 2; ++pass) {
        size_t dot = s.find('.');
        if (dot != std::string::npos && dot > 0 && dot <= 5) {
            bool allAlpha = true;
            for (size_t i = 0; i < dot; ++i) {
                unsigned char c = static_cast<unsigned char>(s[i]);
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '/')) {
                    allAlpha = false;
                    break;
                }
            }
            if (allAlpha && dot + 1 < s.size() &&
                (s[dot + 1] == ' ' || static_cast<unsigned char>(s[dot + 1]) >= 0x80)) {
                s = trimAscii(s.substr(dot + 1));
                continue;
            }
        }
        if (!s.empty() && (s.front() == '[' || s.front() == '(')) {
            char close = (s.front() == '[') ? ']' : ')';
            size_t end = s.find(close);
            if (end != std::string::npos && end <= 14) {
                s = trimAscii(s.substr(end + 1));
                continue;
            }
        }
        break;
    }
    return s;
}

namespace {

bool tokenHasEastAsianSyllabicScript(const std::string& s) {
    return tokenHasCjkOrKana(s) || countScriptsUtf8(s).hangul > 0;
}

// Extracts concise candidate glosses from `contextMeaning` before any explanatory parenthetical note,
// using script-agnostic delimiter splitting and compact length bounds (zero language-specific word lists).
std::vector<std::string> extractPrimaryGlosses(const std::string& contextMeaning) {
    std::vector<std::string> exacts, trimmedVariants;
    if (contextMeaning.empty()) return exacts;

    size_t headEnd = contextMeaning.size();
    for (size_t pos = 0; pos < contextMeaning.size(); ) {
        const size_t b0 = pos;
        const uint32_t cp = decodeUtf8Codepoint(contextMeaning, pos);
        if (cp == '(' || cp == 0xFF08 || cp == 0x2014) {
            headEnd = b0;
            break;
        }
    }
    std::string head = trimAscii(contextMeaning.substr(0, headEnd));
    if (head.empty()) return exacts;

    std::vector<std::string> seenKeys;
    auto addGloss = [&](std::string tok, bool isVariant) {
        tok = trimHighlightText(stripLeadingPosPrefix(tok, /*knownPosOnly=*/true));
        if (tok.empty()) return;

        if (tokenHasEastAsianSyllabicScript(tok)) {
            size_t cps = countMeaningfulCps(tok);
            if (cps < 2 || cps > 12) return;
        } else {
            size_t wcnt = countWordTokens(tok);
            if (wcnt == 0 || wcnt > 4) return;
            size_t letters = 0, p = 0;
            while (p < tok.size()) if (isUnicodeLetterCp(decodeUtf8Codepoint(tok, p))) ++letters;
            if (letters < 3) return;
        }

        std::string key = buildCompactNormalizedKey(tok, false);
        if (key.empty() || std::find(seenKeys.begin(), seenKeys.end(), key) != seenKeys.end()) return;
        seenKeys.push_back(std::move(key));
        (isVariant ? trimmedVariants : exacts).push_back(std::move(tok));
    };

    std::string cur;
    auto flushCur = [&]() {
        if (cur.empty()) return;
        std::string piece = trimAscii(cur);
        cur.clear();
        if (piece.empty()) return;
        addGloss(piece, false);
        // For unspaced scripts, also allow a 1-character shorter stem variant so an adjective/adverb gloss
        // still matches a bare stem inside the translation without hardcoding per-language modifier chars.
        std::string base = trimHighlightText(stripLeadingPosPrefix(piece, /*knownPosOnly=*/true));
        if (tokenHasCjkOrKana(base) && countUtf8Codepoints(base) >= 3) {
            size_t lastCpStart = base.size() - 1;
            while (lastCpStart > 0 && (static_cast<unsigned char>(base[lastCpStart]) & 0xC0) == 0x80) --lastCpStart;
            if (lastCpStart > 0) addGloss(base.substr(0, lastCpStart), true);
        }
    };

    for (size_t pos = 0; pos < head.size(); ) {
        const size_t b0 = pos;
        const uint32_t cp = decodeUtf8Codepoint(head, pos);
        if (cp == ';' || cp == ',' || cp == '/' || cp == '|' ||
            cp == 0xFF1B || cp == 0xFF0C || cp == 0x3001) {
            flushCur();
        } else {
            cur.append(head, b0, pos - b0);
        }
    }
    flushCur();

    exacts.insert(exacts.end(), std::make_move_iterator(trimmedVariants.begin()),
                  std::make_move_iterator(trimmedVariants.end()));
    return exacts;
}

bool isHighlightSupportedByGlosses(const std::string& hlText,
                                   const std::vector<std::string>& primaryGlosses,
                                   const std::string& sourceWord) {
    std::string hlKey = buildCompactNormalizedKey(hlText, false);
    if (hlKey.empty()) return false;

    if (!sourceWord.empty()) {
        std::string swKey = buildCompactNormalizedKey(sourceWord, false);
        if (!swKey.empty() && (hlKey == swKey || isLemmaOfToken(swKey, hlKey) || isLemmaOfToken(hlKey, swKey))) {
            return true;
        }
    }

    const bool hlIsUnspaced = tokenHasCjkOrKana(hlKey);
    const size_t hlCps = countMeaningfulCps(hlKey);

    for (const auto& g : primaryGlosses) {
        std::string gKey = buildCompactNormalizedKey(g, false);
        if (gKey.empty()) continue;
        if (hlKey == gKey) return true;

        if (hlIsUnspaced && tokenHasCjkOrKana(gKey)) {
            if (hlCps >= 2 && (gKey.find(hlKey) != std::string::npos || hlKey.find(gKey) != std::string::npos)) {
                return true;
            }
            // Shared 2+ ideograph overlap handles slight morphological or modifier variation
            std::vector<uint32_t> hlChars, counted;
            for (size_t p = 0; p < hlKey.size(); ) {
                uint32_t cp = decodeUtf8Codepoint(hlKey, p);
                if (isCjkIdeographCp(cp)) hlChars.push_back(cp);
            }
            for (size_t p = 0; p < gKey.size(); ) {
                uint32_t cp = decodeUtf8Codepoint(gKey, p);
                if (!isCjkIdeographCp(cp)) continue;
                if (std::find(hlChars.begin(), hlChars.end(), cp) != hlChars.end() &&
                    std::find(counted.begin(), counted.end(), cp) == counted.end()) {
                    counted.push_back(cp);
                    if (counted.size() >= 2) return true;
                }
            }
        } else if (!hlIsUnspaced && !tokenHasCjkOrKana(gKey)) {
            const size_t minSubCps = (countScriptsUtf8(hlKey).hangul > 0) ? 2 : 3;
            if (hlCps >= minSubCps && (gKey.find(hlKey) != std::string::npos || hlKey.find(gKey) != std::string::npos)) {
                return true;
            }
            if (isLemmaOfToken(gKey, hlKey) || isLemmaOfToken(hlKey, gKey)) return true;
        }
    }
    return false;
}

} // namespace

std::string buildCompactNormalizedKey(const std::string& s, bool /*stripMod*/) {
    std::string trimmed = trimHighlightText(trimAscii(s));
    if (trimmed.empty()) return {};

    const bool trMode = hasTurkishSpecificChars(trimmed);
    const bool isUnspaced = tokenHasCjkOrKana(trimmed);
    std::string out;
    out.reserve(trimmed.size());
    size_t pos = 0;
    while (pos < trimmed.size()) {
        uint32_t cp = decodeUtf8Codepoint(trimmed, pos);
        if (isFlexibleSeparatorCp(cp)) {
            if (!isUnspaced && !out.empty() && out.back() != ' ') out.push_back(' ');
            continue;
        }
        encodeUtf8Codepoint(toLowerCodepoint(cp, trMode), out);
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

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
        if (findFlexibleSpanInText(trans.text, g, srcRelPos, glossSpan)) {
            hasGlossSpan = true;
            break;
        }
    }

    bool hasHlFieldSpan = false;
    TextSpan hlFieldSpan{};
    if (!hlField.empty()) {
        std::string clean = trimHighlightText(parseHighlightMarkers(hlField).text);
        if (!clean.empty()) hasHlFieldSpan = findFlexibleSpanInText(trans.text, clean, srcRelPos, hlFieldSpan);
    }

    bool hasSrcWordSpan = false;
    TextSpan srcWordSpan{};
    if (!sourceWord.empty()) {
        const size_t minCps = tokenHasEastAsianSyllabicScript(sourceWord) ? 2 : 3;
        if (countMeaningfulCps(sourceWord) >= minCps) {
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
        std::string oTxt = spanText(outer), iTxt = spanText(inner);
        return tokenHasCjkOrKana(oTxt)
            ? (countMeaningfulCps(oTxt) >= countMeaningfulCps(iTxt) + 2)
            : (countWordTokens(oTxt) >= countWordTokens(iTxt) + 2);
    };

    if (trans.highlights.size() > 1) {
        if (hasGlossSpan) { trans.highlights = { glossSpan }; return; }
        std::vector<TextSpan> supported;
        for (const auto& sp : trans.highlights) {
            if (isHighlightSupportedByGlosses(spanText(sp), primaryGlosses, sourceWord)) supported.push_back(sp);
        }
        if (!supported.empty()) trans.highlights = std::move(supported);
        return;
    }

    if (trans.highlights.size() == 1) {
        const TextSpan inlineSpan = trans.highlights[0];
        const bool inlineSup = isHighlightSupportedByGlosses(spanText(inlineSpan), primaryGlosses, sourceWord);
        const bool hlFieldSup = hasHlFieldSpan &&
            isHighlightSupportedByGlosses(spanText(hlFieldSpan), primaryGlosses, sourceWord);

        if (!inlineSup) {
            if (hlFieldSup) trans.highlights = { hlFieldSpan };
            else if (hasGlossSpan) trans.highlights = { glossSpan };
            else if (hasSrcWordSpan) trans.highlights = { srcWordSpan };
            return;
        }
        if (hasGlossSpan && isBloatedWrapper(inlineSpan, glossSpan)) trans.highlights = { glossSpan };
        else if (hlFieldSup && isBloatedWrapper(inlineSpan, hlFieldSpan)) trans.highlights = { hlFieldSpan };
        return;
    }

    if (hasHlFieldSpan) {
        trans.highlights = {
            (isHighlightSupportedByGlosses(spanText(hlFieldSpan), primaryGlosses, sourceWord) || !hasGlossSpan)
                ? hlFieldSpan : glossSpan
        };
    } else if (hasGlossSpan) {
        trans.highlights = { glossSpan };
    } else if (hasSrcWordSpan) {
        trans.highlights = { srcWordSpan };
    }
}

std::string findAlignedTargetHintForWord(
    const HighlightedText& sentence,
    const std::string& targetWord,
    const std::vector<std::pair<std::string, std::string>>& rawPairs) {
    if (rawPairs.empty()) return {};

    std::string hlWord;
    if (!sentence.text.empty() && !sentence.highlights.empty()) {
        const auto& sp = sentence.highlights[0];
        if (sp.start + sp.length <= sentence.text.size()) {
            hlWord = sentence.text.substr(sp.start, sp.length);
        }
    }
    std::string kHl = buildCompactNormalizedKey(hlWord, false);
    std::string kW = buildCompactNormalizedKey(targetWord, false);
    if (kHl.empty() && kW.empty()) return {};

    for (const auto& kv : rawPairs) {
        std::string cleanS = cleanAlignmentPiece(kv.first);
        std::string cleanT = cleanAlignmentPiece(kv.second);
        if (cleanS.empty() || cleanT.empty()) continue;
        std::string kS = buildCompactNormalizedKey(cleanS, false);
        if (kS.empty()) continue;
        if ((!kHl.empty() && kS == kHl) || (!kW.empty() && kS == kW)) return cleanT;
    }
    return {};
}

namespace {

bool scriptsShareFamily(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty()) return true;
    const ScriptCounts sa = countScriptsUtf8(a);
    const ScriptCounts sb = countScriptsUtf8(b);
    if (sa.total() == 0 || sb.total() == 0) return true;
    return (sa.latin > 0 && sb.latin > 0) ||
           ((sa.cjk + sa.kana) > 0 && (sb.cjk + sb.kana) > 0) ||
           (sa.hangul > 0 && sb.hangul > 0) ||
           (sa.cyrillic > 0 && sb.cyrillic > 0) ||
           (sa.arabic > 0 && sb.arabic > 0) ||
           (sa.greek > 0 && sb.greek > 0) ||
           (sa.hebrew > 0 && sb.hebrew > 0) ||
           (sa.indic > 0 && sb.indic > 0) ||
           (sa.unspacedBrahmic > 0 && sb.unspacedBrahmic > 0);
}

uint32_t foldLatinDiacriticCp(uint32_t cp) {
    if (cp >= 'A' && cp <= 'Z') return cp + 32;
    if (cp < 0x80) return cp;
    if ((cp >= 0x00C0 && cp <= 0x00C5) || (cp >= 0x00E0 && cp <= 0x00E5) ||
        (cp >= 0x0100 && cp <= 0x0105) || (cp >= 0x1EA0 && cp <= 0x1EB7)) return 'a';
    if (cp == 0x00C7 || cp == 0x00E7 || (cp >= 0x0106 && cp <= 0x010D)) return 'c';
    if (cp == 0x00D0 || cp == 0x00F0 || (cp >= 0x010E && cp <= 0x0111)) return 'd';
    if ((cp >= 0x00C8 && cp <= 0x00CB) || (cp >= 0x00E8 && cp <= 0x00EB) ||
        (cp >= 0x0112 && cp <= 0x011B) || (cp >= 0x1EB8 && cp <= 0x1EC7)) return 'e';
    if (cp >= 0x011C && cp <= 0x0123) return 'g';
    if (cp >= 0x0124 && cp <= 0x0127) return 'h';
    if ((cp >= 0x00CC && cp <= 0x00CF) || (cp >= 0x00EC && cp <= 0x00EF) ||
        (cp >= 0x0128 && cp <= 0x0131) || (cp >= 0x1EC8 && cp <= 0x1ECB)) return 'i';
    if (cp == 0x0134 || cp == 0x0135) return 'j';
    if (cp == 0x0136 || cp == 0x0137) return 'k';
    if (cp >= 0x0139 && cp <= 0x0142) return 'l';
    if (cp == 0x00D1 || cp == 0x00F1 || (cp >= 0x0143 && cp <= 0x0148)) return 'n';
    if ((cp >= 0x00D2 && cp <= 0x00D6) || cp == 0x00D8 ||
        (cp >= 0x00F2 && cp <= 0x00F6) || cp == 0x00F8 ||
        (cp >= 0x014C && cp <= 0x0151) || cp == 0x01A0 || cp == 0x01A1 ||
        (cp >= 0x1ECC && cp <= 0x1EE3)) return 'o';
    if (cp >= 0x0154 && cp <= 0x0159) return 'r';
    if (cp >= 0x015A && cp <= 0x0161) return 's';
    if (cp >= 0x0162 && cp <= 0x0167) return 't';
    if ((cp >= 0x00D9 && cp <= 0x00DC) || (cp >= 0x00F9 && cp <= 0x00FC) ||
        (cp >= 0x0168 && cp <= 0x0173) || cp == 0x01AF || cp == 0x01B0 ||
        (cp >= 0x1EE4 && cp <= 0x1EF1)) return 'u';
    if (cp == 0x0174 || cp == 0x0175) return 'w';
    if (cp == 0x00DD || cp == 0x00FD || cp == 0x00FF ||
        (cp >= 0x0176 && cp <= 0x0178) || (cp >= 0x1EF2 && cp <= 0x1EF9)) return 'y';
    if (cp >= 0x0179 && cp <= 0x017E) return 'z';
    return cp;
}

// Normalizes UTF-8 text into a script-universal 1D sequence of folded letters & digits,
// mapping byte span `[spanB0, spanB1)` onto codepoint index span `[outIdx0, outIdx1)`.
void buildFoldedAlnumSeq(const std::string& text,
                         size_t spanB0,
                         size_t spanB1,
                         bool trMode,
                         std::vector<uint32_t>& outCps,
                         size_t& outIdx0,
                         size_t& outIdx1) {
    outCps.clear();
    outCps.reserve(text.size());
    outIdx0 = std::string::npos;
    outIdx1 = std::string::npos;
    for (size_t pos = 0; pos < text.size(); ) {
        const size_t b0 = pos;
        const uint32_t rawCp = decodeUtf8Codepoint(text, pos);
        if (isUnicodeCombiningMarkCp(rawCp)) continue;
        if (!(isUnicodeLetterCp(rawCp) || (rawCp >= '0' && rawCp <= '9'))) continue;
        const uint32_t folded = foldLatinDiacriticCp(toLowerCodepoint(rawCp, trMode));
        const size_t idx = outCps.size();
        outCps.push_back(folded);
        if (b0 >= spanB0 && b0 < spanB1) {
            if (outIdx0 == std::string::npos) outIdx0 = idx;
            outIdx1 = idx + 1;
        }
    }
}

void expandByteSpanToEnclosingToken(const std::string& text,
                                    const std::string& expandedToken,
                                    size_t& ioB0,
                                    size_t& ioB1) {
    if (expandedToken.empty() || ioB1 <= ioB0 || ioB1 > text.size() ||
        expandedToken.size() <= (ioB1 - ioB0)) {
        return;
    }
    const size_t minStart = (ioB0 > expandedToken.size()) ? (ioB0 - expandedToken.size()) : 0;
    size_t pos = text.find(expandedToken, minStart);
    while (pos != std::string::npos && pos <= ioB0) {
        const size_t end = pos + expandedToken.size();
        if (end >= ioB1) {
            ioB0 = pos;
            ioB1 = end;
            return;
        }
        pos = text.find(expandedToken, pos + 1);
    }
}

constexpr size_t kMaxCandSideCps = 14;
constexpr size_t kMaxRefSideCps  = 18;

// Ordered contiguous-run LCS between bounded neighbor windows `a[0..m)` and `b[0..n)`.
// Requiring contiguous runs of length >= 2 (when min(m, n) >= 2) eliminates single-letter
// alphabetic coincidences while remaining 100% script-agnostic across spaced and unspaced scripts.
size_t orderedRunLcsLen(const uint32_t* a, size_t m, const uint32_t* b, size_t n) {
    if (m == 0 || n == 0) return 0;
    if (std::min(m, n) == 1) {
        const uint32_t needle = (m == 1) ? a[0] : b[0];
        const uint32_t* hay = (m == 1) ? b : a;
        const size_t hayLen = (m == 1) ? n : m;
        for (size_t i = 0; i < hayLen; ++i) {
            if (hay[i] == needle) return 1;
        }
        return 0;
    }
    m = std::min(m, kMaxCandSideCps);
    n = std::min(n, kMaxRefSideCps);
    size_t dp[kMaxCandSideCps + 1][kMaxRefSideCps + 1]{};
    size_t runDp[kMaxCandSideCps + 1][kMaxRefSideCps + 1]{};
    size_t cs[kMaxCandSideCps + 1][kMaxRefSideCps + 1]{};
    for (size_t i = 1; i <= m; ++i) {
        for (size_t j = 1; j <= n; ++j) {
            dp[i][j] = std::max(dp[i - 1][j], dp[i][j - 1]);
            if (a[i - 1] == b[j - 1]) {
                cs[i][j] = cs[i - 1][j - 1] + 1;
                if (cs[i][j] >= 2) {
                    size_t bestRun = dp[i - 2][j - 2] + 2;
                    if (cs[i][j] >= 3) {
                        bestRun = std::max(bestRun, runDp[i - 1][j - 1] + 1);
                    }
                    runDp[i][j] = bestRun;
                    dp[i][j] = std::max(dp[i][j], bestRun);
                }
            }
        }
    }
    return dp[m][n];
}

void scoreContextAroundOccurrence(const std::vector<uint32_t>& qSeq,
                                  size_t q0,
                                  size_t q1,
                                  const std::vector<uint32_t>& rSeq,
                                  size_t r0,
                                  size_t r1,
                                  size_t& outMatched,
                                  size_t& outCap) {
    const size_t qL0 = (q0 > kMaxCandSideCps) ? (q0 - kMaxCandSideCps) : 0;
    const size_t qLLen = q0 - qL0;
    const size_t qRLen = std::min(kMaxCandSideCps, qSeq.size() - q1);

    const size_t rL0 = (r0 > kMaxRefSideCps) ? (r0 - kMaxRefSideCps) : 0;
    const size_t rLLen = r0 - rL0;
    const size_t rRLen = std::min(kMaxRefSideCps, rSeq.size() - r1);

    const size_t matchL = orderedRunLcsLen(qSeq.data() + qL0, qLLen, rSeq.data() + rL0, rLLen);
    const size_t matchR = orderedRunLcsLen(qSeq.data() + q1, qRLen, rSeq.data() + r1, rRLen);
    outMatched = matchL + matchR;
    outCap = std::min(qLLen, rLLen) + std::min(qRLen, rRLen);
}

bool reconstructLineFromWordBoxes(const OcrHit& ocrHit,
                                  std::string& outLine,
                                  size_t& outB0,
                                  size_t& outB1) {
    outLine.clear();
    outB0 = std::string::npos;
    outB1 = std::string::npos;
    if (ocrHit.lineWords.empty()) return false;

    int bestFirst = -1, bestLast = -1;
    if (!ocrHit.wordRect.empty()) {
        for (int i = 0; i < static_cast<int>(ocrHit.lineWords.size()); ++i) {
            const RectI& r = ocrHit.lineWords[static_cast<size_t>(i)].screenRect;
            if (r.empty()) continue;
            const int ovL = std::max(r.left, ocrHit.wordRect.left);
            const int ovR = std::min(r.right, ocrHit.wordRect.right);
            const int ovT = std::max(r.top, ocrHit.wordRect.top);
            const int ovB = std::min(r.bottom, ocrHit.wordRect.bottom);
            if (ovR > ovL && ovB > ovT && (ovR - ovL) * 2 >= std::min(r.width(), ocrHit.wordRect.width())) {
                if (bestFirst < 0) bestFirst = i;
                bestLast = i;
            }
        }
    }
    for (int i = 0; i < static_cast<int>(ocrHit.lineWords.size()); ++i) {
        const auto& wb = ocrHit.lineWords[static_cast<size_t>(i)];
        if (wb.text.empty()) continue;
        if (!outLine.empty()) {
            const auto& prev = ocrHit.lineWords[static_cast<size_t>(i - 1)];
            size_t pLast = outLine.size() - 1;
            while (pLast > 0 && (static_cast<unsigned char>(outLine[pLast]) & 0xC0) == 0x80) --pLast;
            size_t tmpP = pLast, tmpN = 0;
            const uint32_t prevCp = decodeUtf8Codepoint(outLine, tmpP);
            const uint32_t nextCp = decodeUtf8Codepoint(wb.text, tmpN);
            const bool bothUnspaced = isUnspacedScriptCp(prevCp) && isUnspacedScriptCp(nextCp);
            const bool bothHangul = isHangulCp(prevCp) && isHangulCp(nextCp);
            const bool hasRects = !prev.screenRect.empty() && !wb.screenRect.empty();
            const int gapX = hasRects ? (wb.screenRect.left - prev.screenRect.right) : 0;
            const int spaceThresh = hasRects ? std::max(3, prev.screenRect.height() / 4) : 0;
            const bool needSpace = (hasRects && gapX >= spaceThresh) || (!bothUnspaced && !bothHangul);
            if (needSpace) outLine.push_back(' ');
        }
        const size_t bStart = outLine.size();
        outLine += wb.text;
        const size_t bEnd = outLine.size();
        if (bestFirst >= 0 && i >= bestFirst && i <= bestLast) {
            if (outB0 == std::string::npos) outB0 = bStart;
            outB1 = bEnd;
        }
    }
    if (outB0 == std::string::npos) {
        size_t len = 0;
        if (findWordSpanUnicode(outLine, ocrHit.word, false, outB0, len)) outB1 = outB0 + len;
    }
    return !outLine.empty() && outB0 != std::string::npos && outB1 > outB0;
}

} // namespace

bool isSentenceGroundedToHoveredLine(const OcrHit& ocrHit,
                                     const HighlightedText& candidateSentence,
                                     const std::string& targetWord) {
    if (!ocrHit.found || ocrHit.word.empty() || candidateSentence.text.empty()) return true;
    if (!ocrHit.fromDirectText) {
        if (ocrHit.ocrContradictedByGlyphMatch || looksLikeMojibakeToken(ocrHit.word)) return true;
        if (ocrHit.lineSubstantiveWords >= 3 && ocrHit.lineKnownWords * 5 < ocrHit.lineSubstantiveWords * 3) {
            return true;
        }
    }
    if (!scriptsShareFamily(ocrHit.word, targetWord)) return true;
    if (!tokenHasUnspacedScript(candidateSentence.text) && countWordTokens(candidateSentence.text) <= 1) {
        return true;
    }

    // Select structured ground-truth reference text + exact cursor byte span `[refB0, refB1)`
    // directly from `OcrHit` (zero prompt-tag string scraping).
    std::string constructedLine;
    const std::string* refPtr = nullptr;
    size_t refB0 = std::string::npos;
    size_t refB1 = std::string::npos;

    if (!ocrHit.paragraphContext.empty() &&
        ocrHit.wordOffsetInParagraph != std::string::npos &&
        ocrHit.wordOffsetInParagraph < ocrHit.paragraphContext.size() &&
        ocrHit.wordLenInParagraph > 0) {
        refPtr = &ocrHit.paragraphContext;
        refB0 = ocrHit.wordOffsetInParagraph;
        refB1 = std::min(ocrHit.paragraphContext.size(), refB0 + ocrHit.wordLenInParagraph);
    } else if (!ocrHit.hoveredLine.empty() &&
               ocrHit.wordOffsetInLine != std::string::npos &&
               ocrHit.wordOffsetInLine < ocrHit.hoveredLine.size() &&
               ocrHit.wordLenInLine > 0) {
        refPtr = &ocrHit.hoveredLine;
        refB0 = ocrHit.wordOffsetInLine;
        refB1 = std::min(ocrHit.hoveredLine.size(), refB0 + ocrHit.wordLenInLine);
    } else if (!ocrHit.fromDirectText && reconstructLineFromWordBoxes(ocrHit, constructedLine, refB0, refB1)) {
        refPtr = &constructedLine;
    } else if (!ocrHit.sentence.empty()) {
        refPtr = &ocrHit.sentence;
        if (ocrHit.wordOffsetInSentence != std::string::npos &&
            ocrHit.wordOffsetInSentence < ocrHit.sentence.size() && ocrHit.wordLenInSentence > 0) {
            refB0 = ocrHit.wordOffsetInSentence;
            refB1 = std::min(ocrHit.sentence.size(), refB0 + ocrHit.wordLenInSentence);
        } else {
            size_t len = 0;
            if (findWordSpanUnicode(ocrHit.sentence, ocrHit.word, false, refB0, len)) refB1 = refB0 + len;
        }
    }
    if (!refPtr || refPtr->empty() || refB0 == std::string::npos || refB1 <= refB0) return true;
    const std::string& refText = *refPtr;

    if (!ocrHit.fromDirectText) {
        const std::string& checkLine = !ocrHit.hoveredLine.empty() ? ocrHit.hoveredLine : refText;
        if (looksLikeGarbledOcrText(checkLine)) return true;
        // If pixel OCR ran a Kana/Hangul-blind pack (corrupting surrounding Kana/Hangul into CJK glyphs),
        // trust the VLM's recovered Kana/Hangul sentence.
        const ScriptCounts lineSc = countScriptsUtf8(checkLine);
        const ScriptCounts candSc = countScriptsUtf8(candidateSentence.text);
        if ((lineSc.kana == 0 && candSc.kana >= 2) || (lineSc.hangul == 0 && candSc.hangul >= 2)) {
            return true;
        }
    }

    // Locate highlighted target span `[hlB0, hlB1)` in `candidateSentence.text` and align the reference
    // span boundary symmetrically when the model expanded a single character into a compound (`も` -> `もしかして`).
    const std::string& cand = candidateSentence.text;
    size_t hlB0 = std::string::npos, hlB1 = std::string::npos;
    if (!candidateSentence.highlights.empty()) {
        const auto& sp = candidateSentence.highlights[0];
        if (sp.start < cand.size() && sp.length > 0) {
            hlB0 = sp.start;
            hlB1 = std::min(cand.size(), sp.start + sp.length);
        }
    }
    if (hlB0 == std::string::npos) {
        size_t s = 0, l = 0;
        if ((!targetWord.empty() && findWordSpanUnicode(cand, targetWord, false, s, l)) ||
            findWordSpanUnicode(cand, ocrHit.word, false, s, l)) {
            hlB0 = s;
            hlB1 = s + l;
        }
    }
    if (hlB0 == std::string::npos || hlB1 <= hlB0) return true;

    const std::string candHlToken = cand.substr(hlB0, hlB1 - hlB0);
    expandByteSpanToEnclosingToken(refText, candHlToken, refB0, refB1);

    const bool trMode = hasTurkishSpecificChars(refText) || hasTurkishSpecificChars(cand);
    std::vector<uint32_t> rSeq, qSeq;
    size_t r0 = std::string::npos, r1 = std::string::npos;
    size_t q0 = std::string::npos, q1 = std::string::npos;
    buildFoldedAlnumSeq(refText, refB0, refB1, trMode, rSeq, r0, r1);
    buildFoldedAlnumSeq(cand, hlB0, hlB1, trMode, qSeq, q0, q1);
    if (r0 == std::string::npos || r1 <= r0 || q0 == std::string::npos || q1 <= q0) return true;

    const bool rHasNeighbors = (r0 > 0 || r1 < rSeq.size());
    const bool qHasNeighbors = (q0 > 0 || q1 < qSeq.size());
    if (!rHasNeighbors || !qHasNeighbors) return true;

    size_t cursorMatched = 0, cursorCap = 0;
    scoreContextAroundOccurrence(qSeq, q0, q1, rSeq, r0, r1, cursorMatched, cursorCap);
    if (cursorCap == 0) {
        // Reference only had neighbors on one side (e.g. `Gemini [[Silicon]]`), while candidate discarded
        // that side and invented text exclusively on the empty side (`[[Silicon]] hype started!`).
        return !(ocrHit.fromDirectText || !ocrHit.hasSentenceContext);
    }
    if (cursorMatched * 2 < cursorCap) return false;

    // Disambiguate repeated words inside the same captured block: reject if `candidateSentence` aligns
    // decisively better to a different occurrence of the target word in `refText` than to `[r0, r1)`.
    const size_t wLen = q1 - q0;
    if (wLen > 0 && rSeq.size() >= wLen * 2) {
        for (size_t alt0 = 0; alt0 + wLen <= rSeq.size(); ++alt0) {
            const size_t alt1 = alt0 + wLen;
            if (alt1 > r0 && alt0 < r1) continue;
            bool sameWord = true;
            for (size_t k = 0; k < wLen; ++k) {
                if (rSeq[alt0 + k] != qSeq[q0 + k]) { sameWord = false; break; }
            }
            if (!sameWord) continue;
            size_t altMatched = 0, altCap = 0;
            scoreContextAroundOccurrence(qSeq, q0, q1, rSeq, alt0, alt1, altMatched, altCap);
            if (altCap >= cursorCap && altMatched >= cursorMatched + 3 &&
                altMatched * cursorCap > cursorMatched * altCap) {
                return false;
            }
        }
    }
    return true;
}

} // namespace hoverdict::ai_detail
