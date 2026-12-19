#include "ai/ai_internal.h"
#include "common/utf8.h"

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

} // namespace hoverdict::ai_detail
