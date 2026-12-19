#include "ocr/ocr_internal.h"

#include <cctype>

namespace hoverdict {

namespace {

using namespace ocr_detail;

bool tokenHasSevereMojibakeChars(const std::string& tok) {
    size_t pos = 0;
    while (pos < tok.size()) {
        size_t b0 = pos;
        uint32_t cp = decodeUtf8Codepoint(tok, pos);
        if (isLatinExtendedLetterCp(cp) || isNonAsciiMiscSymbol(cp)) return true;
        if (b0 > 0 && pos < tok.size() && isWeirdAsciiSymbol(cp)) return true;
    }
    return false;
}

// Genuine Unicode non-word blocks (standalone CJK/Kangxi radical blocks, Ideographic Description,
// Bopomofo, CJK Strokes) and digit-less degree unit symbols emitted by mismatched OCR engines.
bool hasNonWordUnicodeBlockOrUnitArtifact(const std::string& text) {
    uint32_t prevNonSpaceCp = 0;
    for (size_t pos = 0; pos < text.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(text, pos);
        if (cp <= 0x20 || cp == 0x3000) continue;
        if ((cp >= 0x2E80 && cp <= 0x2EFF) || // CJK Radicals Supplement
            (cp >= 0x2F00 && cp <= 0x2FDF) || // Kangxi Radicals
            (cp >= 0x2FF0 && cp <= 0x2FFF) || // Ideographic Description Characters
            (cp >= 0x3100 && cp <= 0x312F) || // Bopomofo
            (cp >= 0x31A0 && cp <= 0x31EF)) { // Bopomofo Extended + CJK Strokes
            return true;
        }
        if (cp == 0x2103 || cp == 0x2109) {
            const bool prevIsDigit = (prevNonSpaceCp >= '0' && prevNonSpaceCp <= '9') ||
                                     (prevNonSpaceCp >= 0xFF10 && prevNonSpaceCp <= 0xFF19);
            if (!prevIsDigit) return true;
        }
        prevNonSpaceCp = cp;
    }
    return false;
}

bool hasLatinVowelUtf8(const std::string& s) {
    for (size_t pos = 0; pos < s.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (isLatinExtendedLetterCp(cp)) return true;
        if (cp < 0x80) {
            const char lc = static_cast<char>(std::tolower(static_cast<unsigned char>(cp)));
            if (lc == 'a' || lc == 'e' || lc == 'i' || lc == 'o' || lc == 'u' || lc == 'y') return true;
        }
    }
    return false;
}

bool isStandaloneNoiseSymbolToken(const std::string& tok) {
    if (tok.empty()) return false;
    bool sawSym = false;
    for (size_t pos = 0; pos < tok.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(tok, pos);
        if (isUnicodeLetterCp(cp) || (cp < 0x80 && isAsciiDigit(static_cast<char>(cp)))) return false;
        if (cp == '$' || cp == '@' || cp == '#' || cp == '%' || cp == '&' || cp == '|' ||
            cp == '~' || cp == '^' || cp == '\\' || cp == 0x00A3 || cp == 0x00A5 ||
            cp == 0x20AC || cp == 0x00A7 || isNonAsciiMiscSymbol(cp)) {
            sawSym = true;
        } else {
            return false;
        }
    }
    return sawSym;
}

struct OcrGarbleStats {
    int totalToks = 0;
    int substantive = 0;
    int mathOps = 0;
    int mojibake = 0;
    int severeMojibake = 0;
    int asciiMojibake = 0;
    int cleanLongWords = 0;
    int singleAscii = 0;
    int nonWordSingleAscii = 0;
    int noiseSymbols = 0;

    void feed(const std::string& tok) {
        ++totalToks;
        if (isMathOperatorToken(tok)) { ++mathOps; return; }
        if (isStandaloneNoiseSymbolToken(tok)) { ++noiseSymbols; return; }
        if (isSubstantiveNonLookupToken(tok)) ++substantive;

        const std::string norm = normalizeQuotesAndHyphens(tok);
        size_t l = 0, r = norm.size();
        bool hadOuterHyphen = false;
        while (l < r && (norm[l] == '-' || norm[l] == '\'' || norm[l] == '"' || norm[l] == '(' || norm[l] == '[')) {
            if (norm[l] == '-') hadOuterHyphen = true;
            ++l;
        }
        while (r > l && (norm[r - 1] == '-' || norm[r - 1] == '\'' || norm[r - 1] == '"' || norm[r - 1] == ')' ||
                         norm[r - 1] == ']' || norm[r - 1] == ',' || norm[r - 1] == '.' || norm[r - 1] == ';' || norm[r - 1] == ':')) {
            if (norm[r - 1] == '-') hadOuterHyphen = true;
            --r;
        }
        const std::string core = (l < r) ? norm.substr(l, r - l) : std::string{};
        const bool dashGluedSingleConsonant =
            hadOuterHyphen && core.size() == 1 && isAsciiAlpha(core[0]) &&
            core[0] != 'a' && core[0] != 'A' && core[0] != 'I';

        if (looksLikeMojibakeToken(tok) || dashGluedSingleConsonant) {
            ++mojibake;
            if (!dashGluedSingleConsonant && tokenHasSevereMojibakeChars(tok)) ++severeMojibake;
            else ++asciiMojibake;
        } else if (isPureLatinWordToken(core) && countUtf8Codepoints(core) >= 4 && hasLatinVowelUtf8(core)) {
            ++cleanLongWords;
        }
        if (core.size() == 1 && isAsciiAlpha(core[0])) {
            ++singleAscii;
            if (core[0] != 'a' && core[0] != 'A' && core[0] != 'I') ++nonWordSingleAscii;
        }
    }

    bool isShatteredSingleLetters() const {
        if (mathOps > 0) return false;
        const int nonSymToks = std::max(1, totalToks - noiseSymbols);
        if (totalToks >= 4 && nonWordSingleAscii >= 3 &&
            singleAscii * 100 >= nonSymToks * 60) {
            return true;
        }
        if (cleanLongWords == 0 && nonWordSingleAscii >= 2 &&
            (nonWordSingleAscii + noiseSymbols) * 100 >= totalToks * 65) {
            return true;
        }
        return false;
    }
};

} // namespace

bool looksLikeMojibakeToken(const std::string& rawToken) {
    if (rawToken.empty()) return false;
    std::vector<uint32_t> cps;
    cps.reserve(rawToken.size());
    for (size_t pos = 0; pos < rawToken.size(); ) cps.push_back(decodeUtf8Codepoint(rawToken, pos));

    size_t l = 0, r = cps.size();
    while (l < r && isOuterWrapperCodepoint(cps[l])) ++l;
    while (r > l && isOuterWrapperCodepoint(cps[r - 1])) --r;
    if (r - l >= 2 && cps[l] == '{' && cps[r - 1] == '}') { ++l; --r; }
    if (l >= r) return false;

    if (cps[l] == '\\' && r - l >= 2) {
        bool allAscii = true;
        for (size_t i = l + 1; i < r; ++i) {
            if (!isAsciiLetterCp(cps[i]) && cps[i] != '{' && cps[i] != '}' &&
                cps[i] != '\\' && cps[i] != '_' && cps[i] != '^') { allAscii = false; break; }
        }
        if (allAscii) return false;
    }

    int asciiLetters = 0, asciiUpperCount = 0, asciiLowerCount = 0, upperRuns = 0;
    int curLowerRun = 0, maxLowerRun = 0, curUpperRun = 0, firstLowerRunAfterDigit = 0;
    int digits = 0, lettersAfterLastDigit = 0, latinAccented = 0;
    int nonAsciiMiscSymbols = 0, weirdInternalSymbols = 0, internalPunct = 0;
    int lowerToUpper = 0, upperRunToLowerAfterWeird = 0, consecutiveUpperAfterWeird = 0;
    bool inUpperRun = false, prevWasLower = false, sawWeirdSym = false;
    bool hasInteriorDigit = false, hasUpperAfterInteriorDigit = false;
    bool hasHyphenOrUnderscore = false, hasCodeBracket = false, hasDot = false;
    bool hasUpperRunToLower = false, hasCommaBetweenDigits = false, hasInteriorApostropheDot = false;
    const bool startsLower = (isAsciiLetterCp(cps[l]) && isAsciiLower(static_cast<char>(cps[l])));
    const bool startsDigit = (cps[l] < 0x80 && isAsciiDigit(static_cast<char>(cps[l])));
    bool trackingFirstLowerAfterDigit = startsDigit;

    for (size_t i = l; i < r; ++i) {
        uint32_t cp = cps[i];
        if (cp == '(' || cp == ')' || cp == '<' || cp == '>' || cp == '[' || cp == ']' || cp == '{' || cp == '}')
            hasCodeBracket = true;
        if (cp == '-' || cp == '_') hasHyphenOrUnderscore = true;
        if (cp == '.') hasDot = true;
    }

    for (size_t i = l; i < r; ++i) {
        uint32_t cp = cps[i];
        bool isInterior = (i > l && i + 1 < r);
        if (isAsciiLetterCp(cp)) {
            ++asciiLetters;
            if (digits > 0) ++lettersAfterLastDigit;
            if (isAsciiUpper(static_cast<char>(cp))) {
                ++asciiUpperCount;
                curLowerRun = 0;
                trackingFirstLowerAfterDigit = false;
                ++curUpperRun;
                if (hasInteriorDigit) hasUpperAfterInteriorDigit = true;
                if (!inUpperRun) { ++upperRuns; inUpperRun = true; }
                if (prevWasLower) ++lowerToUpper;
                prevWasLower = false;
                if (sawWeirdSym) ++consecutiveUpperAfterWeird;
            } else {
                ++asciiLowerCount;
                if (curUpperRun >= 2) hasUpperRunToLower = true;
                curUpperRun = 0;
                maxLowerRun = std::max(maxLowerRun, ++curLowerRun);
                if (trackingFirstLowerAfterDigit) ++firstLowerRunAfterDigit;
                inUpperRun = false;
                if (sawWeirdSym && consecutiveUpperAfterWeird >= 2) ++upperRunToLowerAfterWeird;
                consecutiveUpperAfterWeird = 0;
                prevWasLower = true;
            }
        } else if (isLatinExtendedLetterCp(cp)) {
            curLowerRun = 0;
            curUpperRun = 0;
            trackingFirstLowerAfterDigit = false;
            ++latinAccented;
            if (digits > 0) ++lettersAfterLastDigit;
            if (isUnicodeUpperCp(cp)) {
                if (!inUpperRun) { ++upperRuns; inUpperRun = true; }
                if (prevWasLower) ++lowerToUpper;
                prevWasLower = false;
            } else {
                inUpperRun = false;
                prevWasLower = true;
            }
            consecutiveUpperAfterWeird = 0;
        } else {
            curLowerRun = 0;
            curUpperRun = 0;
            inUpperRun = false; prevWasLower = false; consecutiveUpperAfterWeird = 0;
            if (cp < 0x80 && isAsciiDigit(static_cast<char>(cp))) {
                ++digits;
                lettersAfterLastDigit = 0;
                if (asciiLetters > 0) trackingFirstLowerAfterDigit = false;
                if (isInterior && asciiLetters > 0) hasInteriorDigit = true;
            } else if (isNonAsciiMiscSymbol(cp)) {
                trackingFirstLowerAfterDigit = false;
                ++nonAsciiMiscSymbols;
            } else if (isWeirdAsciiSymbol(cp)) {
                trackingFirstLowerAfterDigit = false;
                if (isInterior) { ++weirdInternalSymbols; sawWeirdSym = true; }
            } else if (isInterior && (cp == '\'' || cp == '.') && i + 1 < r &&
                       ((cp == '\'' && cps[i + 1] == '.') || (cp == '.' && cps[i + 1] == '\''))) {
                trackingFirstLowerAfterDigit = false;
                if (i + 2 < r) hasInteriorApostropheDot = true;
            } else if (isInterior && (cp == ',' || cp == ';' || cp == '?' || cp == '!')) {
                trackingFirstLowerAfterDigit = false;
                bool betweenDigits = (cp == ',' && cps[i - 1] < 0x80 && isAsciiDigit(static_cast<char>(cps[i - 1])) &&
                                      cps[i + 1] < 0x80 && isAsciiDigit(static_cast<char>(cps[i + 1])));
                if (betweenDigits) hasCommaBetweenDigits = true;
                else if (!(cp == ',' && hasCodeBracket)) ++internalPunct;
            } else {
                trackingFirstLowerAfterDigit = false;
            }
        }
    }

    if (latinAccented >= 1 && (digits >= 1 || weirdInternalSymbols >= 1 || nonAsciiMiscSymbols >= 1 || internalPunct >= 1)) return true;
    if (latinAccented >= 1 && lowerToUpper >= 1) return true;
    if (nonAsciiMiscSymbols >= 2 && (asciiLetters >= 1 || digits >= 1)) return true;
    if (weirdInternalSymbols >= 1 && upperRunToLowerAfterWeird >= 1) return true;
    if (hasInteriorApostropheDot && !hasCodeBracket && (asciiLetters >= 2 || digits >= 1)) return true;
    if (hasCommaBetweenDigits && !hasCodeBracket && asciiUpperCount >= 1 && asciiLowerCount >= 1) return true;
    if (startsDigit && !hasCodeBracket && !hasHyphenOrUnderscore && asciiLetters >= 4 &&
        (lowerToUpper >= 2 || (lowerToUpper >= 1 && firstLowerRunAfterDigit >= 2))) return true;
    if (digits == 0 && !hasCodeBracket && !hasHyphenOrUnderscore && !hasDot) {
        if (upperRuns >= 3 && asciiUpperCount > asciiLowerCount && maxLowerRun <= 3) return true;
        if (startsLower && lowerToUpper >= 2 && hasUpperRunToLower && maxLowerRun <= 3) return true;
        if (!startsLower && upperRuns >= 2 && curUpperRun >= 2 && maxLowerRun == 1 && asciiLetters <= 5) return true;
    }
    if (hasInteriorDigit && !hasHyphenOrUnderscore && hasUpperAfterInteriorDigit && maxLowerRun < 4) {
        if (asciiLetters >= 3 && lowerToUpper >= 2) return true;
        if (asciiLowerCount >= 1 && asciiUpperCount >= 2 && upperRuns >= 2 &&
            lettersAfterLastDigit >= 1 && lettersAfterLastDigit <= 3) return true;
        if (startsLower && asciiUpperCount >= 1 &&
            lettersAfterLastDigit >= 1 && lettersAfterLastDigit <= 2) return true;
        if (!hasCodeBracket && !hasDot && upperRuns >= 2 && hasUpperRunToLower &&
            asciiUpperCount >= asciiLowerCount) return true;
    }
    if (asciiLetters >= 1 && internalPunct >= 1 && (digits >= 1 || lowerToUpper >= 1)) return true;

    if (hasHyphenOrUnderscore && lowerToUpper >= 1) {
        for (size_t i = l; i < r; ++i) {
            if (cps[i] == '-' && i + 2 < r && isAsciiLetterCp(cps[i + 1]) && isAsciiLower(static_cast<char>(cps[i + 1]))) {
                size_t segEnd = i + 1, firstUpperPos = r;
                bool segHasLowerAfterUpper = false, tailHasVowel = false;
                while (segEnd < r && isAsciiLetterCp(cps[segEnd])) {
                    char ch = static_cast<char>(cps[segEnd]);
                    if (isAsciiUpper(ch)) { if (firstUpperPos == r) firstUpperPos = segEnd; }
                    else if (firstUpperPos != r) segHasLowerAfterUpper = true;
                    if (firstUpperPos != r) {
                        char lc = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                        if (lc == 'a' || lc == 'e' || lc == 'i' || lc == 'o' || lc == 'u' || lc == 'y') tailHasVowel = true;
                    }
                    ++segEnd;
                }
                size_t segLen = segEnd - (i + 1);
                if (firstUpperPos != r && segHasLowerAfterUpper && !tailHasVowel && segLen >= 2 && segLen <= 4) {
                    return true;
                }
            }
        }
    }
    return false;
}

bool isGarbledOcrLine(const OcrLineBox& line) {
    if (line.words.empty()) return false;
    if (!line.text.empty() && hasNonWordUnicodeBlockOrUnitArtifact(line.text)) return true;
    std::string joinedWords;
    OcrGarbleStats st;
    for (size_t i = 0; i < line.words.size(); ++i) {
        if (i > 0) joinedWords.push_back(' ');
        joinedWords += line.words[i].text;
        st.feed(line.words[i].text);
    }
    if (hasNonWordUnicodeBlockOrUnitArtifact(joinedWords)) return true;
    if (st.mojibake > 0) {
        if (st.substantive <= 2 || (st.mathOps == 0 && st.cleanLongWords == 0)) return true;
        if (st.mojibake >= 2 && st.mojibake * 100 >= st.substantive * 35) return true;
    }
    return st.isShatteredSingleLetters();
}

bool looksLikeGarbledOcrText(const std::string& text) {
    if (text.empty()) return false;
    if (hasNonWordUnicodeBlockOrUnitArtifact(text)) return true;
    OcrGarbleStats st;
    for (size_t i = 0; i < text.size(); ) {
        while (i < text.size() && static_cast<unsigned char>(text[i]) <= 0x20) ++i;
        if (i >= text.size()) break;
        size_t start = i;
        while (i < text.size() && static_cast<unsigned char>(text[i]) > 0x20) ++i;
        st.feed(text.substr(start, i - start));
    }
    if (st.severeMojibake > 0) return true;
    if (st.asciiMojibake > 0) {
        if (st.cleanLongWords < 4 || st.asciiMojibake >= 2 || st.asciiMojibake * 100 >= st.totalToks * 20) return true;
    }
    return st.isShatteredSingleLetters();
}

namespace ocr_detail {

bool isSuspectLatinHallucination(const std::string& w, const OcrLineBox& line,
                                 const WordExistsFn& isKnownWord) {
    if (w.empty() || w.size() > 24) return false;

    auto lineHasGroundedMultiLetterLatin = [&](size_t minLen) -> bool {
        for (const auto& lw : line.words) {
            std::string cl = cleanLookupToken(lw.text);
            if (countUtf8Codepoints(cl) >= minLen && isPureLatinWordToken(cl) && hasLatinVowelUtf8(cl)) {
                return true;
            }
        }
        return false;
    };

    // Single non-word ASCII letters ("h", "Z", "b") match 770k-entry abbreviations yet are the #1
    // Latin-OCR hallucination when hovering uninstalled non-Latin scripts on images.
    if (w.size() == 1 && isAsciiAlpha(w[0]) && w[0] != 'a' && w[0] != 'A' && w[0] != 'I') {
        return !lineHasGroundedMultiLetterLatin(3);
    }

    if (w.size() < 2) return false;

    // 2..4 char tokens: detect mixed-case erratic uppercase tails / vowelless hallucinations (e.g. "SJl"
    // from WinRT misreading Arabic strokes, which can match ALL-CAPS "SJL" in case-insensitive dicts).
    bool suspect = false;
    bool vowellessMixedTail = false;
    if (w.size() <= 4) {
        bool allAsciiAlpha = true, hasVowel = false;
        int upCnt = 0, loCnt = 0, maxUpRun = 0, curUpRun = 0;
        for (char c : w) {
            if (!isAsciiAlpha(c)) { allAsciiAlpha = false; break; }
            if (isAsciiUpper(c)) { ++upCnt; maxUpRun = std::max(maxUpRun, ++curUpRun); }
            else { ++loCnt; curUpRun = 0; }
            char lc = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (lc == 'a' || lc == 'e' || lc == 'i' || lc == 'o' || lc == 'u' || lc == 'y') hasVowel = true;
        }
        bool endsHz = (w.size() >= 3 && w[w.size() - 2] == 'H' && w[w.size() - 1] == 'z');
        bool erraticUpperTail = allAsciiAlpha && isAsciiUpper(w[0]) && isAsciiLower(w.back()) &&
                                maxUpRun >= 2 && loCnt >= 1 && loCnt <= 2 && w.back() != 's' && !endsHz;
        bool vowellessMixed = allAsciiAlpha && w.size() <= 3 && upCnt >= 1 && loCnt >= 1 && !hasVowel;
        vowellessMixedTail = erraticUpperTail && !hasVowel && w.size() >= 3;
        suspect = (erraticUpperTail || vowellessMixed);
    }

    if (!vowellessMixedTail && isKnownWord && isKnownWord(w)) return false;

    bool allAsciiUpper = true;
    for (char c : w) {
        if (!isAsciiUpper(c)) { allAsciiUpper = false; break; }
    }
    if (!vowellessMixedTail && !allAsciiUpper && w.size() >= 3 && w.size() <= 5 &&
        isPureLatinWordToken(w) && !hasLatinVowelUtf8(w)) {
        return !lineHasGroundedMultiLetterLatin(4);
    }

    if (w.size() <= 4) {
        // Already evaluated in `suspect` above
    } else if (w.find('-') != std::string::npos) {
        bool onlyAlphaAndHyphen = true, curSegHasUpper = false, anyUpperSeg = false, allSegsShort = true;
        int segCount = 0, curSegLen = 0;
        for (size_t i = 0; i <= w.size(); ++i) {
            if (i == w.size() || w[i] == '-') {
                if (curSegLen == 0) { onlyAlphaAndHyphen = false; break; }
                ++segCount;
                if (curSegLen > 3) allSegsShort = false;
                if (curSegHasUpper) anyUpperSeg = true;
                curSegLen = 0; curSegHasUpper = false;
            } else if (isAsciiAlpha(w[i])) {
                ++curSegLen;
                if (isAsciiUpper(w[i])) curSegHasUpper = true;
            } else { onlyAlphaAndHyphen = false; break; }
        }
        suspect = (onlyAlphaAndHyphen && segCount >= 2 && allSegsShort && anyUpperSeg);
    } else {
        bool allAsciiAlpha = true, prevLower = false;
        int lowerToUpper = 0;
        for (char c : w) {
            if (!isAsciiAlpha(c)) { allAsciiAlpha = false; break; }
            if (isAsciiUpper(c)) { if (prevLower) ++lowerToUpper; prevLower = false; }
            else prevLower = true;
        }
        suspect = (allAsciiAlpha && lowerToUpper >= 2 && isAsciiLower(w.back()));
    }
    if (!suspect) return false;

    for (const auto& lw : line.words) {
        std::string cl = cleanLookupToken(lw.text);
        if (cl.size() >= 4 && isPureLatinWordToken(cl) && hasLatinVowelUtf8(cl) && (!isKnownWord || isKnownWord(cl))) {
            return false;
        }
    }
    return true;
}

} // namespace ocr_detail

OcrHit chooseBetterOcrHit(const OcrHit& primaryHit, const OcrHit& secondaryHit,
                          const WordExistsFn& isKnownWord) {
    if (!primaryHit.found) return secondaryHit;
    if (!secondaryHit.found) return primaryHit;

    auto isGarbledHit = [](const OcrHit& h) {
        return looksLikeGarbledOcrText(h.sentence) || looksLikeMojibakeToken(h.word);
    };
    auto isNativeNonLatin = [](const ScriptCounts& sc) {
        return sc.hangul > 0 || sc.cjk > 0 || sc.kana > 0 ||
               sc.cyrillic > 0 || sc.arabic > 0 || sc.hebrew > 0 ||
               sc.indic > 0 || sc.unspacedBrahmic > 0;
    };

    const bool pGarb = isGarbledHit(primaryHit);
    const bool sGarb = isGarbledHit(secondaryHit);
    const bool pKnown = isKnownWord ? isKnownWord(primaryHit.word) : false;
    const bool sKnown = isKnownWord ? isKnownWord(secondaryHit.word) : false;

    if (toLowerUtf8(primaryHit.word) == toLowerUtf8(secondaryHit.word)) {
        if (pGarb && !sGarb) return secondaryHit;
        if (!sGarb && secondaryHit.hasSentenceContext && !primaryHit.hasSentenceContext) return secondaryHit;
        if (!sGarb && secondaryHit.sentence.size() > primaryHit.sentence.size() + 6) return secondaryHit;
        return primaryHit;
    }

    if (pGarb && !sGarb) return secondaryHit;
    if (!pGarb && sGarb) return primaryHit;

    const ScriptCounts pSc = countScriptsUtf8(primaryHit.word);
    const ScriptCounts sSc = countScriptsUtf8(secondaryHit.word);
    const ScriptCounts pSentSc = countScriptsUtf8(primaryHit.sentence);
    const ScriptCounts sSentSc = countScriptsUtf8(secondaryHit.sentence);
    const size_t pCps = countUtf8Codepoints(primaryHit.word);
    const size_t sCps = countUtf8Codepoints(secondaryHit.word);
    const bool sNonLatin = isNativeNonLatin(sSc);

    // If a Kana-blind CJK engine matched only Kanji with zero Kana in its sentence while a Kana-capable
    // engine recovered Kana+Kanji prose, prefer the engine that captured the full script inventory.
    if (pSc.cjk > 0 && pSentSc.kana == 0 && !sGarb && sSentSc.kana >= 2 &&
        (sSc.cjk > 0 || sSc.kana > 0) && secondaryHit.hasSentenceContext) {
        return secondaryHit;
    }

    if (!pKnown && sKnown) return secondaryHit;
    if (pKnown && !sKnown) {
        if (pSc.latin > 0 && pSc.latin == pSc.total() && pCps <= 2 && !primaryHit.hasSentenceContext &&
            sNonLatin && sCps >= 2 && secondaryHit.hasSentenceContext) {
            return secondaryHit;
        }
        return primaryHit;
    }

    if (secondaryHit.hasSentenceContext && !primaryHit.hasSentenceContext &&
        (sNonLatin || sCps >= 3)) {
        return secondaryHit;
    }
    if (sNonLatin && sCps >= 2 && pSc.latin > 0 && pSc.latin == pSc.total() &&
        (pCps <= 2 || (pCps <= 3 && !primaryHit.hasSentenceContext))) {
        return secondaryHit;
    }
    if (pCps <= 2 && sCps >= 3) return secondaryHit;
    return primaryHit;
}

bool hasSuspiciousOcrSentenceBoundary(const OcrHit& hit) {
    if (!hit.hasSentenceContext || hit.sentence.empty()) return false;
    if (hit.sentenceTruncated) return true;

    const std::string s = trimAscii(!hit.paragraphContext.empty() ? hit.paragraphContext : hit.sentence);
    if (s.empty()) return false;

    int paren = 0, square = 0, fullParen = 0, fullBracket = 0, cornerQuote = 0, dblCornerQuote = 0, bookTitle = 0;
    for (size_t pos = 0; pos < s.size(); ) {
        const size_t b0 = pos;
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (cp == '(') ++paren;
        else if (cp == ')') {
            if (paren == 0 && b0 >= 1 && b0 <= 2 &&
                (isAsciiDigit(s[0]) || (b0 == 1 && isAsciiAlpha(s[0]))) &&
                pos < s.size() && s[pos] == ' ') {
                continue;
            }
            if (--paren < 0) return true;
        } else if (cp == '[') ++square;
        else if (cp == ']') { if (--square < 0) return true; }
        else if (cp == 0xFF08) ++fullParen;
        else if (cp == 0xFF09) { if (--fullParen < 0) return true; }
        else if (cp == 0x3010) ++fullBracket;
        else if (cp == 0x3011) { if (--fullBracket < 0) return true; }
        else if (cp == 0x300C) ++cornerQuote;
        else if (cp == 0x300D) { if (--cornerQuote < 0) return true; }
        else if (cp == 0x300E) ++dblCornerQuote;
        else if (cp == 0x300F) { if (--dblCornerQuote < 0) return true; }
        else if (cp == 0x300A) ++bookTitle;
        else if (cp == 0x300B) { if (--bookTitle < 0) return true; }
    }
    if (paren != 0 || square != 0 || fullParen != 0 || fullBracket != 0 ||
        cornerQuote != 0 || dblCornerQuote != 0 || bookTitle != 0) return true;

    const char firstCh = s.front();
    if (firstCh == ')' || firstCh == ']' || firstCh == '}' || firstCh == ',' ||
        firstCh == ';' || firstCh == ':' || firstCh == '/') return true;

    const char lastCh = s.back();
    if (lastCh == '(' || lastCh == '[' || lastCh == '{' || lastCh == ',' ||
        lastCh == ';' || lastCh == ':' || lastCh == '/' || lastCh == '+') return true;
    if (s.size() >= 3 &&
        ((static_cast<unsigned char>(s[s.size() - 3]) == 0xE2 &&
          static_cast<unsigned char>(s[s.size() - 2]) == 0x86 &&
          static_cast<unsigned char>(s[s.size() - 1]) == 0x92) || // →
         (static_cast<unsigned char>(s[s.size() - 3]) == 0xE2 &&
          static_cast<unsigned char>(s[s.size() - 2]) == 0x80 &&
          static_cast<unsigned char>(s[s.size() - 1]) == 0x94))) { // —
        return true;
    }

    if (lastCh == '.' && s.size() >= 3 && isAsciiLower(s[s.size() - 2])) {
        char before = s[s.size() - 3];
        if (before == ' ' || before == '(' || before == '[') return true;
    }
    return false;
}

} // namespace hoverdict
