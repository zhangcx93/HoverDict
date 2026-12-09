#include "ai/ai_internal.h"
#include "common/utf8.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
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

namespace {

std::string cleanAlignmentPiece(const std::string& raw) {
    if (raw.empty()) return {};
    std::string s = parseHighlightMarkers(raw).text;
    size_t hs = 0, he = s.size();
    trimHighlightSpanBounds(s, hs, he);
    s = s.substr(hs, he - hs);
    if (s.empty() || countMeaningfulCps(s) == 0) return {};
    return s;
}

bool isWholeSentenceBloated(const std::string& fullText, const TextSpan& sp) {
    if (fullText.empty() || sp.length == 0 || sp.start >= fullText.size()) return true;
    const size_t clampedLen = std::min(sp.length, fullText.size() - sp.start);
    const std::string sub = fullText.substr(sp.start, clampedLen);
    const size_t fullCps = countMeaningfulCps(fullText);
    const size_t subCps = countMeaningfulCps(sub);
    if (subCps == 0) return true;
    if (tokenHasCjkOrKana(fullText)) {
        if (subCps <= 3) return false;
        if (fullCps >= 8 && subCps * 100 >= fullCps * 85) return true;
        if (fullCps >= 4 && subCps >= fullCps) return true;
    } else {
        const size_t subWords = countWordTokens(sub);
        if (subWords <= 1) return false;
        const size_t fullWords = countWordTokens(fullText);
        if (fullWords >= 4 && subCps * 100 >= fullCps * 85) return true;
        if (fullWords >= 2 && subCps >= fullCps) return true;
    }
    return false;
}

// Splits discontinuous ellipsis alignment pieces such as "在...中", "从……到", "both ... and", "not~at all".
std::vector<std::string> splitEllipsisParts(const std::string& piece) {
    std::vector<std::string> parts;
    if (piece.empty()) return parts;
    size_t segStart = 0;
    size_t i = 0;
    auto pushSeg = [&](size_t s, size_t e) {
        if (e <= s) return;
        std::string cleaned = cleanAlignmentPiece(piece.substr(s, e - s));
        if (!cleaned.empty()) parts.push_back(std::move(cleaned));
    };
    while (i < piece.size()) {
        size_t sepLen = 0;
        if (i + 2 < piece.size() && piece[i] == '.' && piece[i + 1] == '.' && piece[i + 2] == '.') {
            sepLen = 3;
            while (i + sepLen < piece.size() && piece[i + sepLen] == '.') ++sepLen;
        } else if (i + 2 < piece.size() &&
                   static_cast<unsigned char>(piece[i]) == 0xE2 &&
                   static_cast<unsigned char>(piece[i + 1]) == 0x80 &&
                   static_cast<unsigned char>(piece[i + 2]) == 0xA6) {
            sepLen = 3;
            while (i + sepLen + 2 < piece.size() &&
                   static_cast<unsigned char>(piece[i + sepLen]) == 0xE2 &&
                   static_cast<unsigned char>(piece[i + sepLen + 1]) == 0x80 &&
                   static_cast<unsigned char>(piece[i + sepLen + 2]) == 0xA6) {
                sepLen += 3;
            }
        } else if (piece[i] == '~' && i > 0 && i + 1 < piece.size()) {
            sepLen = 1;
        } else if (i + 2 < piece.size() &&
                   static_cast<unsigned char>(piece[i]) == 0xEF &&
                   static_cast<unsigned char>(piece[i + 1]) == 0xBD &&
                   static_cast<unsigned char>(piece[i + 2]) == 0x9E &&
                   i > 0 && i + 3 < piece.size()) {
            sepLen = 3;
        }
        if (sepLen > 0) {
            pushSeg(segStart, i);
            i += sepLen;
            segStart = i;
        } else {
            ++i;
        }
    }
    pushSeg(segStart, piece.size());
    return parts;
}

// Maps CJK Traditional/Simplified variants (e.g. "時代" <-> "时代", "江戶" <-> "江户")
// onto exact UTF-8 byte spans in `haystack` when exact matching fails.
std::vector<TextSpan> findSimplifiedNormalizedCjkSpans(const std::string& haystack,
                                                       const std::string& needle) {
    std::vector<TextSpan> out;
    if (haystack.empty() || needle.empty()) return out;

    auto mapCpToSimpWchar = [](uint32_t cp) -> wchar_t {
        if (cp <= 0xFFFF) {
            wchar_t inCh = static_cast<wchar_t>(cp);
            if (cp >= 0x3400 && cp <= 0x9FFF) {
                wchar_t outCh = inCh;
                if (LCMapStringEx(L"zh-CN", LCMAP_SIMPLIFIED_CHINESE, &inCh, 1, &outCh, 1, nullptr, nullptr, 0) == 1) {
                    return outCh;
                }
            }
            return static_cast<wchar_t>(toLowerCodepoint(cp, false));
        }
        return L'\uFFFD';
    };

    std::wstring normNeedle;
    for (size_t pos = 0; pos < needle.size(); ) {
        uint32_t cp = decodeUtf8Codepoint(needle, pos);
        if (isFlexibleSeparatorCp(cp)) continue;
        normNeedle.push_back(mapCpToSimpWchar(cp));
    }
    if (normNeedle.empty()) return out;

    std::wstring normHay;
    std::vector<size_t> origStarts, origEnds;
    normHay.reserve(haystack.size());
    origStarts.reserve(haystack.size());
    origEnds.reserve(haystack.size());
    for (size_t pos = 0; pos < haystack.size(); ) {
        const size_t b0 = pos;
        uint32_t cp = decodeUtf8Codepoint(haystack, pos);
        const size_t b1 = pos;
        if (isFlexibleSeparatorCp(cp)) continue;
        normHay.push_back(mapCpToSimpWchar(cp));
        origStarts.push_back(b0);
        origEnds.push_back(b1);
    }

    size_t searchPos = 0;
    while ((searchPos = normHay.find(normNeedle, searchPos)) != std::wstring::npos) {
        const size_t s = origStarts[searchPos];
        const size_t e = origEnds[searchPos + normNeedle.size() - 1];
        if (e > s) out.push_back({ s, e - s });
        searchPos += std::max<size_t>(1, normNeedle.size());
    }
    return out;
}

std::vector<TextSpan> findCjkTargetCandidatesWithFallback(const std::string& transText,
                                                          const std::string& cleanT) {
    auto cands = findAllFlexibleSpans(transText, cleanT);
    if (!cands.empty() || !tokenHasCjkOrKana(cleanT)) return cands;

    cands = findSimplifiedNormalizedCjkSpans(transText, cleanT);
    if (!cands.empty()) return cands;

    std::string modStripped = stripTrailingCjkModifier(cleanT);
    if (modStripped != cleanT) {
        cands = findAllFlexibleSpans(transText, modStripped);
        if (!cands.empty()) return cands;
    }

    auto countCjkOrLetters = [](const std::string& s) -> size_t {
        size_t n = 0, pos = 0;
        while (pos < s.size()) {
            uint32_t cp = decodeUtf8Codepoint(s, pos);
            if (isCjkIdeographCp(cp) || isKanaCp(cp) || isUnicodeLetterCp(cp)) ++n;
        }
        return n;
    };

    // Strip trailing CJK grammatical/aspect particles (的/地/得/了/着/过/们, or 中/上/下/里/内 on >=3 chars)
    static constexpr const char* kTrailSoft[] = {
        "\xE7\x9A\x84", "\xE5\x9C\xB0", "\xE5\xBE\x97",
        "\xE4\xBA\x86", "\xE7\x9D\x80", "\xE8\xBF\x87", "\xE4\xBB\xAC"
    };
    static constexpr const char* kTrailLoc[] = {
        "\xE4\xB8\xAD", "\xE4\xB8\x8A", "\xE4\xB8\x8B", "\xE9\x87\x8C", "\xE5\x86\x85"
    };
    static constexpr const char* kLeadSoft[] = {
        "\xE7\x9A\x84", "\xE4\xBA\x86", "\xE5\x9C\xB0", "\xE5\xBE\x97", "\xE5\x9C\xA8", "\xE4\xBA\x8E"
    };

    std::string cur = cleanT;
    for (const char* suf : kTrailSoft) {
        if (cur.size() > 3 && cur.compare(cur.size() - 3, 3, suf) == 0) {
            std::string stem = cur.substr(0, cur.size() - 3);
            if (countCjkOrLetters(stem) >= 1) {
                cands = findAllFlexibleSpans(transText, stem);
                if (!cands.empty()) return cands;
                cur = std::move(stem);
                break;
            }
        }
    }
    for (const char* suf : kTrailLoc) {
        if (cleanT.size() >= 9 && cleanT.compare(cleanT.size() - 3, 3, suf) == 0) {
            std::string stem = cleanT.substr(0, cleanT.size() - 3);
            if (countCjkOrLetters(stem) >= 2) {
                cands = findAllFlexibleSpans(transText, stem);
                if (!cands.empty()) return cands;
            }
        }
    }
    for (const char* pref : kLeadSoft) {
        if (cur.size() > 3 && cur.compare(0, 3, pref) == 0) {
            std::string stem = cur.substr(3);
            const size_t minRem = (std::strcmp(pref, "\xE5\x9C\xA8") == 0 || std::strcmp(pref, "\xE4\xBA\x8E") == 0) ? 2 : 1;
            if (countCjkOrLetters(stem) >= minRem) {
                cands = findAllFlexibleSpans(transText, stem);
                if (!cands.empty()) return cands;
            }
        }
    }
    return cands;
}

// Extracts clean unclaimed UTF-8 sub-spans inside `cand` when part of `cand` was already claimed by a tighter word.
std::vector<TextSpan> subtractClaimedBytesUtf8(const std::string& text,
                                               const std::vector<uint8_t>& claimed,
                                               const TextSpan& cand) {
    std::vector<TextSpan> out;
    if (cand.start >= text.size() || cand.length == 0) return out;
    const size_t candEnd = std::min(text.size(), cand.start + cand.length);
    size_t pos = cand.start;
    size_t runStart = std::string::npos;

    auto flushRun = [&](size_t runEnd) {
        if (runStart == std::string::npos || runEnd <= runStart) return;
        size_t ts = runStart, te = runEnd;
        trimHighlightSpanBounds(text, ts, te);
        if (te > ts && countMeaningfulCps(text.substr(ts, te - ts)) >= 1) {
            out.push_back({ ts, te - ts });
        }
        runStart = std::string::npos;
    };

    while (pos < candEnd) {
        const size_t b0 = pos;
        (void)decodeUtf8Codepoint(text, pos);
        const size_t b1 = std::min(pos, candEnd);
        bool cpClaimed = false;
        for (size_t k = b0; k < b1 && k < claimed.size(); ++k) {
            if (claimed[k] != 0) { cpClaimed = true; break; }
        }
        if (!cpClaimed) {
            if (runStart == std::string::npos) runStart = b0;
        } else {
            flushRun(b0);
        }
    }
    flushRun(candEnd);
    return out;
}

// When an LLM emits a contiguous phrase whose words were separated in the actual sentence/translation
// (e.g. "已经变得" in "已经在各大城市变得", "产生影响" in "产生了深远影响", or "was discovered" in "was also discovered"),
// splits it into 2 ordered verbatim sub-pieces if both appear in order within a tight local gap.
bool trySplitDiscontinuousInText(const std::string& haystack,
                                 const std::string& piece,
                                 std::vector<std::string>& outParts) {
    outParts.clear();
    if (haystack.empty() || piece.empty()) return false;

    auto findOrderedPairGap = [&](const std::string& left, const std::string& right,
                                  size_t maxGapBytes, size_t& outBestGap) -> bool {
        auto lSpans = findCjkTargetCandidatesWithFallback(haystack, left);
        if (lSpans.empty()) return false;
        auto rSpans = findCjkTargetCandidatesWithFallback(haystack, right);
        if (rSpans.empty()) return false;
        bool found = false;
        size_t bestGap = static_cast<size_t>(-1);
        for (const auto& ls : lSpans) {
            const size_t lEnd = ls.start + ls.length;
            for (const auto& rs : rSpans) {
                if (rs.start <= lEnd) continue;
                const size_t gap = rs.start - lEnd;
                if (gap <= maxGapBytes && gap < bestGap) {
                    bestGap = gap;
                    found = true;
                }
            }
        }
        if (found) outBestGap = bestGap;
        return found;
    };

    if (tokenHasCjkOrKana(piece)) {
        std::vector<size_t> cpBounds{ 0 };
        for (size_t pos = 0; pos < piece.size(); ) {
            (void)decodeUtf8Codepoint(piece, pos);
            cpBounds.push_back(pos);
        }
        const size_t nCps = cpBounds.size() - 1;
        if (nCps < 3 || nCps > 8) return false;

        size_t bestSplit = 0;
        size_t bestScore = static_cast<size_t>(-1);
        for (size_t k = 1; k < nCps; ++k) {
            const size_t leftCps = k;
            const size_t rightCps = nCps - k;
            if (nCps >= 4 && (leftCps < 2 || rightCps < 2)) continue;
            const size_t maxGap = (leftCps >= 2 && rightCps >= 2) ? 36 : 18;
            std::string lp = piece.substr(0, cpBounds[k]);
            std::string rp = piece.substr(cpBounds[k]);
            size_t gap = 0;
            if (findOrderedPairGap(lp, rp, maxGap, gap)) {
                size_t balPen = (leftCps > rightCps ? (leftCps - rightCps) : (rightCps - leftCps)) * 4;
                size_t score = gap + balPen;
                if (score < bestScore) {
                    bestScore = score;
                    bestSplit = k;
                }
            }
        }
        if (bestSplit > 0) {
            outParts.push_back(piece.substr(0, cpBounds[bestSplit]));
            outParts.push_back(piece.substr(cpBounds[bestSplit]));
            return true;
        }
        return false;
    }

    // Non-CJK 2-word split (e.g. "was discovered" inside "was also discovered")
    size_t sp = piece.find(' ');
    if (sp != std::string::npos && piece.find(' ', sp + 1) == std::string::npos) {
        std::string lp = trimAscii(piece.substr(0, sp));
        std::string rp = trimAscii(piece.substr(sp + 1));
        size_t gap = 0;
        if (lp.size() >= 2 && rp.size() >= 2 && findOrderedPairGap(lp, rp, 24, gap)) {
            outParts.push_back(std::move(lp));
            outParts.push_back(std::move(rp));
            return true;
        }
    }
    return false;
}

bool isVerbatimAutoAlignCandidate(const std::string& tok, size_t tokStart, bool mixedScripts) {
    if (tok.size() < 2) return false;
    bool hasDigit = false, hasUpper = false, hasNonInitialUpper = false, hasUnderscoreOrHyphen = false;
    size_t letters = 0, digits = 0;
    for (size_t i = 0; i < tok.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(tok[i]);
        if (c >= '0' && c <= '9') { hasDigit = true; ++digits; }
        else if (c >= 'A' && c <= 'Z') {
            hasUpper = true;
            if (i > 0) hasNonInitialUpper = true;
            ++letters;
        } else if (c >= 'a' && c <= 'z') {
            ++letters;
        } else if (c == '_' || c == '-') {
            hasUnderscoreOrHyphen = true;
        }
    }
    if (letters == 0 && digits == 0) return false;
    if (hasDigit && (digits + letters) >= 2) return true;
    if (hasNonInitialUpper && letters >= 2) return true;
    if (hasUnderscoreOrHyphen && letters >= 3) return true;
    if (mixedScripts && letters >= 2) return true;
    if (hasUpper && tokStart > 0 && letters >= 3) return true;
    return false;
}

size_t spanOverlapBytes(const TextSpan& a, const TextSpan& b) {
    const size_t s = std::max(a.start, b.start);
    const size_t e = std::min(a.start + a.length, b.start + b.length);
    return (e > s) ? (e - s) : 0;
}

bool isSpanClaimed(const std::vector<uint8_t>& claimed, const TextSpan& sp) {
    const size_t end = std::min(claimed.size(), sp.start + sp.length);
    for (size_t i = sp.start; i < end; ++i) {
        if (claimed[i] != 0) return true;
    }
    return false;
}

void markSpanClaimed(std::vector<uint8_t>& claimed, const TextSpan& sp) {
    const size_t end = std::min(claimed.size(), sp.start + sp.length);
    for (size_t i = sp.start; i < end; ++i) claimed[i] = 1;
}

bool spansEqual(const TextSpan& a, const TextSpan& b) {
    return a.start == b.start && a.length == b.length;
}

bool gapIsOnlySpace(const std::string& text, size_t aEnd, size_t bStart) {
    if (bStart <= aEnd) return true;
    if (bStart > text.size()) return false;
    size_t i = aEnd;
    while (i < bStart) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == ' ' || c == '\t') { ++i; continue; }
        if (c == 0xC2 && i + 1 < bStart && static_cast<unsigned char>(text[i + 1]) == 0xA0) { i += 2; continue; }
        if (c == 0xE3 && i + 2 < bStart && static_cast<unsigned char>(text[i + 1]) == 0x80 &&
            static_cast<unsigned char>(text[i + 2]) == 0x80) { i += 3; continue; }
        return false;
    }
    return true;
}

void normalizeAndCoalesceSpans(const std::string& text, std::vector<TextSpan>& spans) {
    if (spans.size() <= 1) return;
    std::sort(spans.begin(), spans.end(), [](const TextSpan& a, const TextSpan& b) {
        return (a.start != b.start) ? (a.start < b.start) : (a.length < b.length);
    });
    std::vector<TextSpan> merged;
    merged.reserve(spans.size());
    for (const auto& sp : spans) {
        if (sp.length == 0) continue;
        if (!merged.empty()) {
            auto& back = merged.back();
            const size_t backEnd = back.start + back.length;
            const size_t curEnd = sp.start + sp.length;
            if (sp.start <= backEnd || gapIsOnlySpace(text, backEnd, sp.start)) {
                back.length = std::max(backEnd, curEnd) - back.start;
                continue;
            }
        }
        merged.push_back(sp);
    }
    spans = std::move(merged);
}

} // namespace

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
        if ((!kHl.empty() && kS == kHl) || (!kW.empty() && kS == kW)) {
            return cleanT;
        }
    }
    return {};
}

} // namespace hoverdict::ai_detail

namespace hoverdict {

std::vector<WordAlignment> resolveWordAlignments(
    const HighlightedText& sentence,
    const HighlightedText& translation,
    const std::vector<std::pair<std::string, std::string>>& rawPairs) {
    using namespace ai_detail;
    std::vector<WordAlignment> out;
    if (sentence.text.empty() || translation.text.empty()) return out;

    // 0) Pre-clean & expand discontinuous ellipsis pairs (e.g. {"s":"in","t":"在...中"} or {"s":"both ... and","t":"既...又"})
    std::vector<std::pair<std::string, std::string>> expandedPairs;
    expandedPairs.reserve(rawPairs.size() + 4);
    for (const auto& kv : rawPairs) {
        std::string cleanS = cleanAlignmentPiece(kv.first);
        std::string cleanT = cleanAlignmentPiece(kv.second);
        if (cleanS.empty() || cleanT.empty()) continue;

        std::vector<std::string> sParts{ cleanS };
        if (findAllFlexibleSpans(sentence.text, cleanS).empty()) {
            auto sp = splitEllipsisParts(cleanS);
            if (sp.size() >= 2) sParts = std::move(sp);
            else {
                std::vector<std::string> disc;
                if (trySplitDiscontinuousInText(sentence.text, cleanS, disc)) sParts = std::move(disc);
            }
        }
        std::vector<std::string> tParts{ cleanT };
        if (findCjkTargetCandidatesWithFallback(translation.text, cleanT).empty()) {
            auto tp = splitEllipsisParts(cleanT);
            if (tp.size() >= 2) tParts = std::move(tp);
            else {
                std::vector<std::string> disc;
                if (trySplitDiscontinuousInText(translation.text, cleanT, disc)) tParts = std::move(disc);
            }
        }

        if (sParts.size() == 1 && tParts.size() == 1) {
            expandedPairs.emplace_back(std::move(sParts[0]), std::move(tParts[0]));
        } else if (sParts.size() == tParts.size()) {
            for (size_t k = 0; k < sParts.size(); ++k) {
                expandedPairs.emplace_back(sParts[k], tParts[k]);
            }
        } else if (sParts.size() == 1) {
            for (const auto& tp : tParts) expandedPairs.emplace_back(sParts[0], tp);
        } else if (tParts.size() == 1) {
            for (const auto& sp : sParts) expandedPairs.emplace_back(sp, tParts[0]);
        } else {
            for (const auto& tp : tParts) expandedPairs.emplace_back(sParts[0], tp);
            for (size_t k = 1; k < sParts.size(); ++k) expandedPairs.emplace_back(sParts[k], tParts[0]);
        }
    }

    struct ProvisionalItem {
        TextSpan srcSpan{};
        std::string cleanT;
        std::vector<TextSpan> tgtCands;
        bool hasTgt = false;
        std::vector<TextSpan> tgtSpans;
    };

    // 1) Resolve source spans monotonically left-to-right (unclaimed first, exact-reuse for 1-to-many,
    //    and strictly-smaller nested fallback so single words inside an overlapping phrase are never dropped)
    std::vector<uint8_t> srcClaimed(sentence.text.size(), 0);
    std::vector<TextSpan> usedSrcSpans;
    std::vector<ProvisionalItem> items;
    items.reserve(expandedPairs.size());
    size_t srcCursor = 0;

    for (const auto& kv : expandedPairs) {
        const std::string& cleanS = kv.first;
        const std::string& cleanT = kv.second;

        auto allSrc = findAllFlexibleSpans(sentence.text, cleanS);
        std::vector<TextSpan> unclaimed, exactReused, nestedSmaller;
        for (const auto& sp : allSrc) {
            if (isWholeSentenceBloated(sentence.text, sp)) continue;
            if (!isSpanClaimed(srcClaimed, sp)) {
                unclaimed.push_back(sp);
            } else {
                bool isExact = false;
                bool isStrictlySmallerOverlap = false;
                for (const auto& u : usedSrcSpans) {
                    if (spansEqual(u, sp)) { isExact = true; break; }
                    if (spanOverlapBytes(u, sp) > 0 && sp.length < u.length) isStrictlySmallerOverlap = true;
                }
                if (isExact) exactReused.push_back(sp);
                else if (isStrictlySmallerOverlap) nestedSmaller.push_back(sp);
            }
        }

        TextSpan chosenSrc{};
        bool foundSrc = false;
        if (!unclaimed.empty()) {
            // Prefer first unclaimed occurrence at or after srcCursor; otherwise closest to srcCursor.
            bool foundAfter = false;
            size_t bestIdx = 0;
            size_t bestDist = static_cast<size_t>(-1);
            for (size_t i = 0; i < unclaimed.size(); ++i) {
                if (unclaimed[i].start >= srcCursor) {
                    size_t d = unclaimed[i].start - srcCursor;
                    if (!foundAfter || d < bestDist) {
                        foundAfter = true;
                        bestDist = d;
                        bestIdx = i;
                    }
                } else if (!foundAfter) {
                    size_t d = srcCursor - unclaimed[i].start;
                    if (d < bestDist) {
                        bestDist = d;
                        bestIdx = i;
                    }
                }
            }
            chosenSrc = unclaimed[bestIdx];
            foundSrc = true;
            markSpanClaimed(srcClaimed, chosenSrc);
            usedSrcSpans.push_back(chosenSrc);
            if (chosenSrc.start >= srcCursor || items.empty()) {
                srcCursor = chosenSrc.start + chosenSrc.length;
            }
        } else if (!exactReused.empty() || !nestedSmaller.empty()) {
            const auto& reusePool = !exactReused.empty() ? exactReused : nestedSmaller;
            size_t bestIdx = 0;
            size_t bestDist = static_cast<size_t>(-1);
            for (size_t i = 0; i < reusePool.size(); ++i) {
                size_t d = (reusePool[i].start >= srcCursor)
                    ? (reusePool[i].start - srcCursor) : (srcCursor - reusePool[i].start);
                if (d < bestDist) { bestDist = d; bestIdx = i; }
            }
            chosenSrc = reusePool[bestIdx];
            foundSrc = true;
            if (exactReused.empty()) {
                usedSrcSpans.push_back(chosenSrc);
            }
        }
        if (!foundSrc) continue;

        auto tgtCands = findCjkTargetCandidatesWithFallback(translation.text, cleanT);
        std::vector<TextSpan> validTgt;
        validTgt.reserve(tgtCands.size());
        for (const auto& sp : tgtCands) {
            if (!isWholeSentenceBloated(translation.text, sp)) validTgt.push_back(sp);
        }
        if (validTgt.empty()) continue;

        items.push_back({ chosenSrc, cleanT, std::move(validTgt), false, {} });
    }

    // Sort provisional items by source position for clean neighbor-anchor disambiguation.
    std::stable_sort(items.begin(), items.end(), [](const ProvisionalItem& a, const ProvisionalItem& b) {
        return a.srcSpan.start < b.srcSpan.start;
    });

    // 2) Two-pass target resolution:
    //    Pass A1: Lock selected-word anchor first.
    //    Pass A2: Lock unique-candidate targets shortest-first so tight word spans claim their exact bytes
    //             before wider overlapping wrappers (e.g. "深远" before "产生了深远影响").
    //    Pass B:  Disambiguate remaining items (unclaimed -> exact-reuse -> partial-overlap subtraction/nesting).
    std::vector<uint8_t> tgtClaimed(translation.text.size(), 0);
    std::vector<TextSpan> usedTgtSpans;

    const bool hasSelectedPair = !sentence.highlights.empty() && !translation.highlights.empty();
    const TextSpan selSrc = hasSelectedPair ? sentence.highlights[0] : TextSpan{};
    const TextSpan selTgt = hasSelectedPair ? translation.highlights[0] : TextSpan{};

    auto lockTargets = [&](size_t idx, const std::vector<TextSpan>& spans, bool markClaimed) {
        if (spans.empty()) return;
        items[idx].hasTgt = true;
        items[idx].tgtSpans = spans;
        if (markClaimed) {
            for (const auto& sp : spans) {
                markSpanClaimed(tgtClaimed, sp);
                usedTgtSpans.push_back(sp);
            }
        }
    };
    auto lockTarget = [&](size_t idx, const TextSpan& sp) {
        lockTargets(idx, { sp }, true);
    };

    // Pass A1: Selected-word anchor (keeps selected word consistent with reconciled translation highlight
    // and prevents a misplaced alignment target from merging into another word's legitimate target).
    if (hasSelectedPair) {
        for (size_t i = 0; i < items.size(); ++i) {
            if (items[i].hasTgt) continue;
            const size_t ov = spanOverlapBytes(items[i].srcSpan, selSrc);
            if (ov == 0) continue;
            bool locked = false;
            for (const auto& cand : items[i].tgtCands) {
                if (!isSpanClaimed(tgtClaimed, cand) && spanOverlapBytes(cand, selTgt) > 0) {
                    lockTarget(i, cand);
                    locked = true;
                    break;
                }
            }
            if (!locked && ov * 2 >= selSrc.length &&
                std::abs(static_cast<int>(items[i].srcSpan.length) - static_cast<int>(selSrc.length)) <= 3 &&
                !isSpanClaimed(tgtClaimed, selTgt)) {
                lockTarget(i, selTgt);
            }
        }
    }

    // Pass A2: Unique-candidate targets (shortest target span first so tight tokens claim cleanly)
    std::vector<size_t> uniqueOrder;
    uniqueOrder.reserve(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        if (!items[i].hasTgt && items[i].tgtCands.size() == 1) uniqueOrder.push_back(i);
    }
    std::stable_sort(uniqueOrder.begin(), uniqueOrder.end(), [&](size_t a, size_t b) {
        return items[a].tgtCands[0].length < items[b].tgtCands[0].length;
    });
    for (size_t i : uniqueOrder) {
        const auto& cand = items[i].tgtCands[0];
        if (!isSpanClaimed(tgtClaimed, cand)) {
            lockTarget(i, cand);
        }
    }

    // Pass B: Disambiguate remaining items
    auto itemTgtCenter = [&](size_t j) -> double {
        const auto& sp = items[j].tgtSpans[0];
        return static_cast<double>(sp.start) + sp.length * 0.5;
    };

    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i].hasTgt) continue;

        std::vector<TextSpan> unclaimed, exactReused, partialOverlap;
        for (const auto& cand : items[i].tgtCands) {
            if (!isSpanClaimed(tgtClaimed, cand)) {
                unclaimed.push_back(cand);
            } else {
                bool isExact = false;
                for (const auto& u : usedTgtSpans) {
                    if (spansEqual(u, cand)) { isExact = true; break; }
                }
                if (isExact) exactReused.push_back(cand);
                else partialOverlap.push_back(cand);
            }
        }

        const bool usingPartial = unclaimed.empty() && exactReused.empty();
        const auto& pool = !unclaimed.empty() ? unclaimed
                         : (!exactReused.empty() ? exactReused : partialOverlap);
        if (pool.empty()) continue;

        // Collect nearby locked source-neighbor target centers (handles local phrase reordering cleanly).
        std::vector<double> neighborCenters;
        const size_t myStart = items[i].srcSpan.start;
        const size_t myEnd = items[i].srcSpan.start + items[i].srcSpan.length;
        for (size_t j = i; j-- > 0; ) {
            const size_t jEnd = items[j].srcSpan.start + items[j].srcSpan.length;
            if (myStart > jEnd && myStart - jEnd > 14) break;
            if (items[j].hasTgt) {
                neighborCenters.push_back(itemTgtCenter(j));
                break;
            }
        }
        for (size_t j = i + 1; j < items.size(); ++j) {
            if (items[j].srcSpan.start > myEnd && items[j].srcSpan.start - myEnd > 14) break;
            if (items[j].hasTgt) {
                neighborCenters.push_back(itemTgtCenter(j));
                break;
            }
        }

        const double srcRel = (static_cast<double>(items[i].srcSpan.start) + items[i].srcSpan.length * 0.5) /
                              static_cast<double>(sentence.text.size());
        const double trLen = static_cast<double>(translation.text.size());

        size_t bestIdx = 0;
        double bestScore = 1e18;
        for (size_t c = 0; c < pool.size(); ++c) {
            const double cMid = static_cast<double>(pool[c].start) + pool[c].length * 0.5;
            double score = 0.0;
            if (!neighborCenters.empty()) {
                double minD = 1e18;
                for (double nc : neighborCenters) minD = std::min(minD, std::fabs(cMid - nc) / trLen);
                score = minD + 0.12 * std::fabs(cMid / trLen - srcRel);
            } else {
                score = std::fabs(cMid / trLen - srcRel);
            }
            if (score < bestScore) { bestScore = score; bestIdx = c; }
        }

        if (!usingPartial) {
            lockTarget(i, pool[bestIdx]);
        } else {
            // Subtract already-claimed tighter words (e.g. "深远" inside "产生了深远影响" -> ["产生了", "影响"],
            // or "已经" inside "已经变得" -> ["变得"]). If fully contained inside a wider span, keep the
            // tighter nested span intact so UI tightest-span hit-testing resolves both sides accurately.
            auto remainder = subtractClaimedBytesUtf8(translation.text, tgtClaimed, pool[bestIdx]);
            if (!remainder.empty()) {
                lockTargets(i, remainder, true);
            } else {
                lockTargets(i, { pool[bestIdx] }, false);
            }
        }
    }

    // 3) Build output alignments, merging pairs that share an identical source or target span (1-to-many / many-to-1)
    auto addUniqueSpan = [](std::vector<TextSpan>& vec, const TextSpan& sp) {
        for (const auto& existing : vec) {
            if (spansEqual(existing, sp)) return;
        }
        vec.push_back(sp);
    };

    for (const auto& it : items) {
        if (!it.hasTgt || it.tgtSpans.empty()) continue;
        int mergeIdx = -1;
        for (size_t k = 0; k < out.size(); ++k) {
            bool sharesSrc = false, sharesTgt = false;
            for (const auto& sp : out[k].sourceSpans) if (spansEqual(sp, it.srcSpan)) { sharesSrc = true; break; }
            if (it.tgtSpans.size() == 1) {
                for (const auto& sp : out[k].translationSpans) {
                    if (spansEqual(sp, it.tgtSpans[0])) { sharesTgt = true; break; }
                }
            }
            if (sharesSrc || sharesTgt) { mergeIdx = static_cast<int>(k); break; }
        }
        if (mergeIdx >= 0) {
            addUniqueSpan(out[mergeIdx].sourceSpans, it.srcSpan);
            for (const auto& tsp : it.tgtSpans) addUniqueSpan(out[mergeIdx].translationSpans, tsp);
        } else {
            out.push_back(WordAlignment{ { it.srcSpan }, it.tgtSpans });
        }
    }

    for (auto& a : out) {
        normalizeAndCoalesceSpans(sentence.text, a.sourceSpans);
        normalizeAndCoalesceSpans(translation.text, a.translationSpans);
    }

    // 3.5) Deterministic gap recovery for preserved verbatim tokens (numbers, acronyms, code IDs, proper nouns)
    //      that appear unclaimed on both sides (e.g. "12", "L5", "CJK", "iGluSnFR3", "2026", "Pollak").
    {
        std::vector<uint8_t> finalSrcClaimed(sentence.text.size(), 0);
        std::vector<uint8_t> finalTgtClaimed(translation.text.size(), 0);
        for (const auto& a : out) {
            for (const auto& sp : a.sourceSpans) markSpanClaimed(finalSrcClaimed, sp);
            for (const auto& sp : a.translationSpans) markSpanClaimed(finalTgtClaimed, sp);
        }
        if (hasSelectedPair) {
            markSpanClaimed(finalSrcClaimed, selSrc);
            markSpanClaimed(finalTgtClaimed, selTgt);
        }

        const bool mixedScripts = (tokenHasCjkOrKana(sentence.text) != tokenHasCjkOrKana(translation.text));
        auto isTokBody = [](unsigned char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                   c == '_' || c == '-';
        };
        for (size_t i = 0; i < sentence.text.size(); ) {
            unsigned char c = static_cast<unsigned char>(sentence.text[i]);
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) {
                ++i;
                continue;
            }
            size_t s = i;
            while (i < sentence.text.size() && isTokBody(static_cast<unsigned char>(sentence.text[i]))) ++i;
            size_t e = i;
            while (e > s && (sentence.text[e - 1] == '-' || sentence.text[e - 1] == '_')) --e;
            if (e <= s) continue;
            TextSpan srcSp{ s, e - s };
            if (isSpanClaimed(finalSrcClaimed, srcSp) || isWholeSentenceBloated(sentence.text, srcSp)) continue;

            std::string tok = sentence.text.substr(s, e - s);
            if (!isVerbatimAutoAlignCandidate(tok, s, mixedScripts)) continue;

            auto cands = findAllFlexibleSpans(translation.text, tok);
            std::string lowTok = toLowerAscii(tok);
            std::vector<TextSpan> validUnclaimed;
            for (const auto& cand : cands) {
                if (isSpanClaimed(finalTgtClaimed, cand) || isWholeSentenceBloated(translation.text, cand)) continue;
                std::string candStr = translation.text.substr(cand.start, cand.length);
                if (toLowerAscii(candStr) == lowTok) validUnclaimed.push_back(cand);
            }
            if (validUnclaimed.empty()) continue;

            const double srcRel = (static_cast<double>(s) + (e - s) * 0.5) / static_cast<double>(sentence.text.size());
            const double trLen = static_cast<double>(translation.text.size());
            size_t bestIdx = 0;
            double bestDist = 1e18;
            for (size_t k = 0; k < validUnclaimed.size(); ++k) {
                double mid = (static_cast<double>(validUnclaimed[k].start) + validUnclaimed[k].length * 0.5) / trLen;
                double d = std::fabs(mid - srcRel);
                if (d < bestDist) { bestDist = d; bestIdx = k; }
            }
            TextSpan chosenTgt = validUnclaimed[bestIdx];
            markSpanClaimed(finalSrcClaimed, srcSp);
            markSpanClaimed(finalTgtClaimed, chosenTgt);
            out.push_back(WordAlignment{ { srcSp }, { chosenTgt } });
        }
    }

    // 4) Guarantee default selected word is present and consistent with reconciled highlights
    if (hasSelectedPair) {
        int coveredIdx = -1;
        size_t bestOv = 0;
        for (size_t k = 0; k < out.size(); ++k) {
            for (const auto& sp : out[k].sourceSpans) {
                size_t ov = spanOverlapBytes(sp, selSrc);
                if (ov * 2 >= selSrc.length && ov > bestOv) {
                    bestOv = ov;
                    coveredIdx = static_cast<int>(k);
                }
            }
        }
        if (coveredIdx < 0) {
            out.push_back(WordAlignment{ sentence.highlights, translation.highlights });
        } else {
            auto& entry = out[coveredIdx];
            bool tgtOverlaps = false;
            for (const auto& sp : entry.translationSpans) {
                if (spanOverlapBytes(sp, selTgt) > 0) { tgtOverlaps = true; break; }
            }
            if (!tgtOverlaps && entry.sourceSpans.size() == 1 &&
                std::abs(static_cast<int>(entry.sourceSpans[0].length) - static_cast<int>(selSrc.length)) <= 3) {
                entry.translationSpans = translation.highlights;
            }
        }
    }

    std::sort(out.begin(), out.end(), [](const WordAlignment& a, const WordAlignment& b) {
        size_t sa = a.sourceSpans.empty() ? 0 : a.sourceSpans[0].start;
        size_t sb = b.sourceSpans.empty() ? 0 : b.sourceSpans[0].start;
        return sa < sb;
    });

    return out;
}

} // namespace hoverdict
