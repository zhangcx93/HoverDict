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

bool isSentenceBreakCp(uint32_t cp) {
    return cp == '\n' || cp == '\r' || cp == '|' || cp == 0x00B7 || cp == 0x2022 ||
           cp == 0x3002 || cp == 0xFF01 || cp == 0xFF1F || cp == 0x061F ||
           cp == 0x06D4 || cp == 0x0964 || cp == 0x0965;
}

bool isTimestampLikeToken(const std::string& tok) {
    if (tok.size() < 2 || tok.size() > 5) return false;
    size_t d = 0;
    while (d < tok.size() && tok[d] >= '0' && tok[d] <= '9') ++d;
    if (d == 0 || d == tok.size()) return false;
    const std::string suf = toLowerAscii(tok.substr(d));
    return suf == "s" || suf == "m" || suf == "h" || suf == "d" || suf == "w" || suf == "mo" || suf == "yr";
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

std::string foldAnchorToken(const std::string& tok, bool trMode) {
    const std::string lo = toLowerUtf8(tok, trMode);
    std::string out;
    out.reserve(lo.size());
    for (size_t pos = 0; pos < lo.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(lo, pos);
        if (cp >= 0x0300 && cp <= 0x036F) continue;
        encodeUtf8Codepoint(foldLatinDiacriticCp(cp), out);
    }
    return out;
}

// Extracts normalized spaced-word tokens (>= 2 letters/digits, skipping handles/timestamps)
// and unspaced script codepoints from a text slice in reading order.
void collectAnchorTokens(const std::string& slice,
                         const std::string& excludeFoldA,
                         const std::string& excludeFoldB,
                         std::vector<std::string>& outSpaced,
                         std::vector<uint32_t>& outUnspaced) {
    const bool trMode = hasTurkishSpecificChars(slice);
    size_t pos = 0;
    while (pos < slice.size()) {
        size_t b0 = pos;
        uint32_t cp = decodeUtf8Codepoint(slice, pos);
        if (cp <= 0x20) continue;
        if (cp == '@') {
            while (pos < slice.size() && static_cast<unsigned char>(slice[pos]) > 0x20) ++pos;
            continue;
        }
        if (isUnspacedScriptCp(cp)) {
            if (!isUnicodeCombiningMarkCp(cp)) outUnspaced.push_back(cp);
            continue;
        }
        if (isUnicodeLetterCp(cp) || (cp >= '0' && cp <= '9')) {
            size_t end = pos;
            while (end < slice.size()) {
                size_t nxt = end;
                uint32_t ncp = decodeUtf8Codepoint(slice, nxt);
                if (isUnspacedScriptCp(ncp)) break;
                if (isUnicodeLetterCp(ncp) || isUnicodeCombiningMarkCp(ncp) ||
                    (ncp >= '0' && ncp <= '9') || ncp == '\'' || ncp == 0x2019 || ncp == '-') {
                    end = nxt;
                } else {
                    break;
                }
            }
            pos = end;
            std::string raw = slice.substr(b0, end - b0);
            std::string cl = cleanLookupToken(raw);
            if (cl.empty()) cl = raw;
            if (isTimestampLikeToken(cl)) continue;
            size_t alphaOrDig = 0;
            for (size_t k = 0; k < cl.size(); ) {
                uint32_t c = decodeUtf8Codepoint(cl, k);
                if ((isUnicodeLetterCp(c) && !isUnicodeCombiningMarkCp(c)) || (c >= '0' && c <= '9')) ++alphaOrDig;
            }
            if (alphaOrDig < 2) continue;
            std::string folded = foldAnchorToken(cl, trMode);
            if ((!excludeFoldA.empty() && folded == excludeFoldA) ||
                (!excludeFoldB.empty() && folded == excludeFoldB)) continue;
            outSpaced.push_back(std::move(folded));
        }
    }
}

bool spacedAnchorMatchesWindow(const std::string& anchor, const std::vector<std::string>& winWords) {
    const size_t aCps = countUtf8Codepoints(anchor);
    for (const auto& w : winWords) {
        if (anchor == w) return true;
        if (aCps >= 3 && countUtf8Codepoints(w) >= 3) {
            if (isLemmaOfToken(anchor, w) || isLemmaOfToken(w, anchor)) return true;
            if (aCps >= 4 && countUtf8Codepoints(w) >= 4 &&
                (w.compare(0, anchor.size(), anchor) == 0 || anchor.compare(0, w.size(), w) == 0)) {
                return true;
            }
        }
    }
    return false;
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

    // Reconstruct the exact hovered line and locate the hovered token span `[hitB0, hitB1)` on that line.
    std::string lineText;
    size_t hitB0 = std::string::npos;
    size_t hitB1 = std::string::npos;

    if (!ocrHit.fromDirectText && !ocrHit.lineWords.empty()) {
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
            if (!lineText.empty()) {
                const auto& prev = ocrHit.lineWords[static_cast<size_t>(i - 1)];
                size_t pLast = lineText.size() - 1;
                while (pLast > 0 && (static_cast<unsigned char>(lineText[pLast]) & 0xC0) == 0x80) --pLast;
                size_t tmpP = pLast, tmpN = 0;
                const uint32_t prevCp = decodeUtf8Codepoint(lineText, tmpP);
                const uint32_t nextCp = decodeUtf8Codepoint(wb.text, tmpN);
                const bool bothUnspaced = isUnspacedScriptCp(prevCp) && isUnspacedScriptCp(nextCp);
                const bool bothHangul = isHangulCp(prevCp) && isHangulCp(nextCp);
                const bool hasRects = !prev.screenRect.empty() && !wb.screenRect.empty();
                const int gapX = hasRects ? (wb.screenRect.left - prev.screenRect.right) : 0;
                const int spaceThresh = hasRects ? std::max(3, prev.screenRect.height() / 4) : 0;
                const bool needSpace = (hasRects && gapX >= spaceThresh) || (!bothUnspaced && !bothHangul);
                if (needSpace) lineText.push_back(' ');
            }
            const size_t bStart = lineText.size();
            lineText += wb.text;
            const size_t bEnd = lineText.size();
            if (bestFirst >= 0 && i >= bestFirst && i <= bestLast) {
                if (hitB0 == std::string::npos) hitB0 = bStart;
                hitB1 = bEnd;
            }
        }
        if (hitB0 == std::string::npos) {
            size_t len = 0;
            if (findWordSpanUnicode(lineText, ocrHit.word, false, hitB0, len)) hitB1 = hitB0 + len;
        }
    } else if (!ocrHit.sentence.empty()) {
        lineText = ocrHit.sentence;
        if (ocrHit.wordOffsetInSentence != std::string::npos &&
            ocrHit.wordOffsetInSentence < lineText.size() && ocrHit.wordLenInSentence > 0) {
            hitB0 = ocrHit.wordOffsetInSentence;
            hitB1 = std::min(lineText.size(), hitB0 + ocrHit.wordLenInSentence);
        } else {
            size_t len = 0;
            if (findWordSpanUnicode(lineText, ocrHit.word, false, hitB0, len)) hitB1 = hitB0 + len;
        }
    }
    if (lineText.empty() || hitB0 == std::string::npos || hitB1 <= hitB0) return true;
    if (!ocrHit.fromDirectText) {
        if (looksLikeGarbledOcrText(lineText)) return true;
        // If pixel OCR ran a Kana/Hangul-blind pack (e.g. zh-Hans OCR reading a Japanese line, corrupting
        // surrounding Hiragana into bogus CJK characters), trust the VLM's recovered Kana/Hangul sentence.
        const ScriptCounts lineSc = countScriptsUtf8(lineText);
        const ScriptCounts candSc = countScriptsUtf8(candidateSentence.text);
        if ((lineSc.kana == 0 && candSc.kana >= 2) || (lineSc.hangul == 0 && candSc.hangul >= 2)) {
            return true;
        }
    }

    // Restrict `lineText` to the same-sentence/clause segment around `[hitB0, hitB1)`.
    size_t segStart = 0;
    for (size_t pos = 0; pos < hitB0; ) {
        uint32_t cp = decodeUtf8Codepoint(lineText, pos);
        if (isSentenceBreakCp(cp) ||
            ((cp == '.' || cp == '!' || cp == '?') && pos < hitB0 && lineText[pos] == ' ')) {
            segStart = pos;
        }
    }
    size_t segEnd = lineText.size();
    for (size_t pos = hitB1; pos < lineText.size(); ) {
        size_t b0 = pos;
        uint32_t cp = decodeUtf8Codepoint(lineText, pos);
        if (isSentenceBreakCp(cp) ||
            ((cp == '.' || cp == '!' || cp == '?') && (pos >= lineText.size() || lineText[pos] == ' '))) {
            segEnd = b0;
            break;
        }
    }

    const bool trMode = hasTurkishSpecificChars(lineText) || hasTurkishSpecificChars(ocrHit.word);
    const std::string exclOcr = foldAnchorToken(cleanLookupToken(ocrHit.word), trMode);
    const std::string exclTgt = foldAnchorToken(cleanLookupToken(targetWord), trMode);

    std::vector<std::string> leftSpaced, rightSpaced;
    std::vector<uint32_t> leftUnspaced, rightUnspaced;
    if (hitB0 > segStart) {
        collectAnchorTokens(lineText.substr(segStart, hitB0 - segStart), exclOcr, exclTgt, leftSpaced, leftUnspaced);
    }
    if (segEnd > hitB1) {
        collectAnchorTokens(lineText.substr(hitB1, segEnd - hitB1), exclOcr, exclTgt, rightSpaced, rightUnspaced);
    }

    // Keep up to 2 immediate spaced neighbors and 4 immediate unspaced codepoints on each side of the cursor.
    std::vector<std::string> spacedAnchors;
    if (leftSpaced.size() > 2) leftSpaced.erase(leftSpaced.begin(), leftSpaced.end() - 2);
    if (rightSpaced.size() > 2) rightSpaced.resize(2);
    spacedAnchors.insert(spacedAnchors.end(), leftSpaced.begin(), leftSpaced.end());
    spacedAnchors.insert(spacedAnchors.end(), rightSpaced.begin(), rightSpaced.end());

    std::vector<uint32_t> unspacedAnchors;
    if (leftUnspaced.size() > 4) leftUnspaced.erase(leftUnspaced.begin(), leftUnspaced.end() - 4);
    if (rightUnspaced.size() > 4) rightUnspaced.resize(4);
    unspacedAnchors.insert(unspacedAnchors.end(), leftUnspaced.begin(), leftUnspaced.end());
    unspacedAnchors.insert(unspacedAnchors.end(), rightUnspaced.begin(), rightUnspaced.end());

    if (spacedAnchors.empty() && unspacedAnchors.size() < 2) return true;

    // Extract a tight local window (±4 spaced words / ±12 unspaced script chars) around the highlighted
    // occurrence inside `candidateSentence.text` so a distant duplicate word cannot falsely ground a drifted sentence.
    const std::string& cand = candidateSentence.text;
    size_t hlStart = 0, hlEnd = cand.size();
    bool hasHl = false;
    if (!candidateSentence.highlights.empty()) {
        const auto& sp = candidateSentence.highlights[0];
        if (sp.start < cand.size() && sp.length > 0) {
            hlStart = sp.start;
            hlEnd = std::min(cand.size(), sp.start + sp.length);
            hasHl = true;
        }
    }
    if (!hasHl) {
        size_t s = 0, l = 0;
        if ((!targetWord.empty() && findWordSpanUnicode(cand, targetWord, false, s, l)) ||
            findWordSpanUnicode(cand, ocrHit.word, false, s, l)) {
            hlStart = s;
            hlEnd = s + l;
            hasHl = true;
        }
    }

    size_t winStart = 0, winEnd = cand.size();
    if (hasHl) {
        std::vector<std::pair<size_t, uint32_t>> prefixCps;
        for (size_t p = 0; p < hlStart; ) {
            size_t b0 = p;
            prefixCps.push_back({ b0, decodeUtf8Codepoint(cand, p) });
        }
        int wordsBack = 0, unspacedBack = 0;
        bool inSpacedWord = false;
        winStart = hlStart;
        for (size_t i = prefixCps.size(); i > 0; --i) {
            const uint32_t cp = prefixCps[i - 1].second;
            if (isUnspacedScriptCp(cp)) {
                if (inSpacedWord) { inSpacedWord = false; ++wordsBack; }
                if (!isUnicodeCombiningMarkCp(cp)) ++unspacedBack;
                if (unspacedBack > 12) break;
            } else if (isUnicodeLetterCp(cp) || (cp >= '0' && cp <= '9')) {
                if (!inSpacedWord) {
                    if (wordsBack >= 4) break;
                    inSpacedWord = true;
                }
            } else {
                if (inSpacedWord) { inSpacedWord = false; ++wordsBack; }
            }
            winStart = prefixCps[i - 1].first;
        }

        int wordsFwd = 0, unspacedFwd = 0;
        inSpacedWord = false;
        winEnd = hlEnd;
        for (size_t p = hlEnd; p < cand.size(); ) {
            uint32_t cp = decodeUtf8Codepoint(cand, p);
            if (isUnspacedScriptCp(cp)) {
                if (inSpacedWord) { inSpacedWord = false; ++wordsFwd; }
                if (!isUnicodeCombiningMarkCp(cp)) ++unspacedFwd;
                if (unspacedFwd > 12) break;
            } else if (isUnicodeLetterCp(cp) || (cp >= '0' && cp <= '9')) {
                if (!inSpacedWord) {
                    if (wordsFwd >= 4) break;
                    inSpacedWord = true;
                }
            } else {
                if (inSpacedWord) { inSpacedWord = false; ++wordsFwd; }
            }
            winEnd = p;
        }
    }

    const std::string localWin = cand.substr(winStart, winEnd - winStart);
    std::vector<std::string> winSpaced;
    std::vector<uint32_t> winUnspaced;
    collectAnchorTokens(localWin, "", "", winSpaced, winUnspaced);

    size_t matchedUnspaced = 0;
    for (uint32_t cp : unspacedAnchors) {
        if (std::find(winUnspaced.begin(), winUnspaced.end(), cp) != winUnspaced.end()) {
            ++matchedUnspaced;
        }
    }

    if (!spacedAnchors.empty()) {
        for (const auto& a : spacedAnchors) {
            if (spacedAnchorMatchesWindow(a, winSpaced)) return true;
        }
        // Allow mixed-script chat lines where a leading Latin nickname was stripped while the CJK/Kana body matches.
        if (unspacedAnchors.size() >= 3 && matchedUnspaced * 3 >= unspacedAnchors.size() * 2) {
            return true;
        }
        return false;
    }

    const size_t minUnspacedMatches = (unspacedAnchors.size() >= 4) ? 2u : 1u;
    return matchedUnspaced >= minUnspacedMatches;
}

} // namespace hoverdict::ai_detail
