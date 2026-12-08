#include "ai/ai_internal.h"
#include "common/utf8.h"

#include <algorithm>
#include <cstring>

namespace hoverdict::ai_detail {

namespace {

struct PrimaryGloss {
    std::string text;
    bool isStem = false;
};

// Strips trailing CJK modifier particle (的/地/得) when >= 3 CJK chars.
std::string stripTrailingCjkModifier(const std::string& s) {
    if (s.size() < 9) return s;
    static constexpr const char* kSuffixes[] = { "\xE7\x9A\x84", "\xE5\x9C\xB0", "\xE5\xBE\x97" };
    for (const char* suf : kSuffixes) {
        if (s.compare(s.size() - 3, 3, suf) == 0) {
            std::string stem = s.substr(0, s.size() - 3);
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

std::vector<PrimaryGloss> extractPrimaryGlosses(const std::string& contextMeaning) {
    std::vector<PrimaryGloss> exacts, stems;
    if (contextMeaning.empty()) return exacts;

    // Truncate before explanatory parenthetical notes '(' / '（' / '—'
    size_t headEnd = contextMeaning.size();
    for (size_t i = 0; i < contextMeaning.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(contextMeaning[i]);
        if (c == '(' ||
            (c == 0xEF && i + 2 < contextMeaning.size() &&
             static_cast<unsigned char>(contextMeaning[i + 1]) == 0xBC &&
             static_cast<unsigned char>(contextMeaning[i + 2]) == 0x88) ||
            (c == 0xE2 && i + 2 < contextMeaning.size() &&
             static_cast<unsigned char>(contextMeaning[i + 1]) == 0x80 &&
             static_cast<unsigned char>(contextMeaning[i + 2]) == 0x94)) {
            headEnd = i;
            break;
        }
    }
    std::string head = trimAscii(contextMeaning.substr(0, headEnd));
    if (head.empty()) return exacts;

    auto stripPosPrefix = [](std::string s) -> std::string {
        s = trimAscii(s);
        static constexpr const char* kPos[] = {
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
        static constexpr const char* kStop[] = {
            "the", "and", "for", "with", "from", "that", "this", "are", "was", "were",
            "has", "have", "had", "not", "into", "onto", "over", "under", "can", "will"
        };
        for (const char* sw : kStop) if (low == sw) return true;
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

        if (tokenHasCjkOrKana(tok)) {
            size_t cps = countMeaningfulCps(tok);
            if (cps < 2 || cps > 12) return;
        } else {
            size_t wcnt = countWordTokens(tok);
            if (wcnt == 0 || wcnt > 4) return;
            size_t letters = 0, p = 0;
            while (p < tok.size()) if (isUnicodeLetterCp(decodeUtf8Codepoint(tok, p))) ++letters;
            if (letters < 3 || (wcnt == 1 && isCommonStopWord(toLowerAscii(tok)))) return;
        }

        std::string key = buildCompactNormalizedKey(tok, false);
        if (key.empty() || std::find(seenKeys.begin(), seenKeys.end(), key) != seenKeys.end()) return;
        seenKeys.push_back(std::move(key));
        (isStem ? stems : exacts).push_back({ std::move(tok), isStem });
    };

    std::string cur;
    auto flushCur = [&]() {
        if (cur.empty()) return;
        std::string piece = trimAscii(cur);
        cur.clear();
        if (piece.empty()) return;
        addGloss(piece, false);
        if (tokenHasCjkOrKana(piece)) {
            std::string base = stripPosPrefix(piece);
            std::string stripped = stripTrailingCjkModifier(base);
            if (stripped != base) addGloss(stripped, true);
        }
    };

    for (size_t i = 0; i < head.size(); ) {
        unsigned char c = static_cast<unsigned char>(head[i]);
        if (c == ';' || c == ',' || c == '/' || c == '|') {
            flushCur(); ++i;
        } else if ((c == 0xEF && i + 2 < head.size() && static_cast<unsigned char>(head[i + 1]) == 0xBC &&
                    (static_cast<unsigned char>(head[i + 2]) == 0x9B || static_cast<unsigned char>(head[i + 2]) == 0x8C)) ||
                   (c == 0xE3 && i + 2 < head.size() && static_cast<unsigned char>(head[i + 1]) == 0x80 &&
                    static_cast<unsigned char>(head[i + 2]) == 0x81)) {
            flushCur(); i += 3;
        } else {
            cur.push_back(head[i++]);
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
        } else if (!hlIsCjk && !tokenHasCjkOrKana(gKey)) {
            if (hlCps >= 3 && (gKey.find(hlKey) != std::string::npos || hlKey.find(gKey) != std::string::npos)) {
                return true;
            }
            if (isLemmaOfToken(gKey, hlKey) || isLemmaOfToken(hlKey, gKey)) return true;
        }
    }
    return false;
}

} // namespace

std::string buildCompactNormalizedKey(const std::string& s, bool stripCjkMod) {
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
    if (stripCjkMod && isCjk) out = stripTrailingCjkModifier(out);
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
        if (findFlexibleSpanInText(trans.text, g.text, srcRelPos, glossSpan)) {
            hasGlossSpan = true;
            break;
        }
    }

    bool hasHlFieldSpan = false;
    TextSpan hlFieldSpan{};
    if (!hlField.empty()) {
        std::string clean = parseHighlightMarkers(hlField).text;
        size_t hs = 0, he = clean.size();
        trimHighlightSpanBounds(clean, hs, he);
        clean = clean.substr(hs, he - hs);
        if (!clean.empty()) hasHlFieldSpan = findFlexibleSpanInText(trans.text, clean, srcRelPos, hlFieldSpan);
    }

    bool hasSrcWordSpan = false;
    TextSpan srcWordSpan{};
    if (!sourceWord.empty()) {
        const size_t minCps = tokenHasCjkOrKana(sourceWord) ? 2 : 3;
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

} // namespace hoverdict::ai_detail
