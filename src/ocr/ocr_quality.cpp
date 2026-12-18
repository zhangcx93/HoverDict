#include "ocr/ocr_internal.h"

#include <cctype>

namespace hoverdict {

namespace {

using namespace ocr_detail;

bool isRareMojibakeDiacritic(uint32_t cp) {
    switch (cp) {
        case 0x00C5: case 0x00E5: case 0x00C6: case 0x00E6:
        case 0x00D8: case 0x00F8: case 0x00DF:
        case 0x00D0: case 0x00F0: case 0x00DE: case 0x00FE:
            return true;
        default: return false;
    }
}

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

// Standalone Kangxi/CJK radicals, strokes, and Bopomofo that never appear as lexical characters in
// normal Chinese/Japanese/Korean prose, emitted when a Chinese OCR engine misreads uninstalled scripts (e.g. Kana).
bool isNonWordCjkRadicalOrStrokeCp(uint32_t cp) {
    if ((cp >= 0x2E80 && cp <= 0x2EFF) || // CJK Radicals Supplement
        (cp >= 0x2F00 && cp <= 0x2FDF) || // Kangxi Radicals
        (cp >= 0x2FF0 && cp <= 0x2FFF) || // Ideographic Description Characters
        (cp >= 0x3100 && cp <= 0x312F) || // Bopomofo
        (cp >= 0x31A0 && cp <= 0x31EF)) { // Bopomofo Extended + CJK Strokes
        return true;
    }
    switch (cp) {
        case 0x4E06: // 丆
        case 0x4E28: // 丨
        case 0x4E36: // 丶
        case 0x4E3F: // 丿
        case 0x4E47: // 乇 (archaic variant of 托; zh-Hans OCR misread of Japanese そ/う/も)
        case 0x4E5A: // 乚
        case 0x4E85: // 亅
        case 0x51AB: // 冫
        case 0x531A: // 匚
        case 0x5338: // 匸
        case 0x5369: // 卩
        case 0x53B6: // 厶
        case 0x5902: // 夂
        case 0x5EF4: // 廴
        case 0x5EFE: // 廾
        case 0x5F50: // 彐
        case 0x5F51: // 彑
        case 0x5F61: // 彡
        case 0x5F73: // 彳
        case 0x5FC4: // 忄
        case 0x624C: // 扌
        case 0x6535: // 攵
        case 0x6C35: // 氵
        case 0x722B: // 爫
        case 0x72AD: // 犭
        case 0x7592: // 疒
        case 0x7676: // 癶
        case 0x793B: // 礻
        case 0x7CF9: // 糹
        case 0x7E9F: // 纟
        case 0x7F52: // 罒
        case 0x8002: // 耂
        case 0x8080: // 肀
        case 0x8278: // 艸
        case 0x8279: // 艹
        case 0x864D: // 虍
        case 0x8864: // 衤
        case 0x897E: // 襾
        case 0x8A01: // 訁
        case 0x8FB6: // 辶
        case 0x91D2: // 釒
        case 0x9485: // 钅
        case 0x961D: // 阝
        case 0x98E0: // 飠
        case 0x9963: // 饣
            return true;
        default:
            return false;
    }
}

bool hasCrossScriptCjkOcrCorruption(const std::string& text) {
    uint32_t prevNonSpaceCp = 0;
    for (size_t pos = 0; pos < text.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(text, pos);
        if (cp <= 0x20 || cp == 0x3000) continue;
        if (isNonWordCjkRadicalOrStrokeCp(cp)) return true;
        // '匕' (Kangxi radical 21) is zh-Hans OCR's #1 hallucination for Japanese と/ヒ;
        // in Chinese prose it virtually only occurs in 匕首 / 图穷匕见.
        if (cp == 0x5315) {
            size_t look = pos;
            uint32_t nextCp = 0;
            while (look < text.size()) {
                uint32_t ncp = decodeUtf8Codepoint(text, look);
                if (ncp > 0x20 && ncp != 0x3000) { nextCp = ncp; break; }
            }
            if (nextCp != 0x9996 && nextCp != 0x89C1 && nextCp != 0x898B) return true;
        }
        // '℃' / '℉' hallucinated from Kana/particles (e.g. "で" -> "℃") with no preceding digit
        if (cp == 0x2103 || cp == 0x2109) {
            const bool prevIsDigit = (prevNonSpaceCp >= '0' && prevNonSpaceCp <= '9') ||
                                     (prevNonSpaceCp >= 0xFF10 && prevNonSpaceCp <= 0xFF19);
            if (!prevIsDigit) return true;
        }
        prevNonSpaceCp = cp;
    }
    return false;
}

// Japanese-only Shinjitai / Kokuji codepoints that are neither standard Simplified Chinese nor Traditional Chinese.
bool isJapaneseOnlyKanjiCp(uint32_t cp) {
    switch (cp) {
        case 0x4ECF: case 0x4EEE: case 0x4FA1: case 0x50CD: case 0x5150: case 0x5186: case 0x51E6: case 0x52B1:
        case 0x52B4: case 0x52E7: case 0x5358: case 0x53B3: case 0x55B6: case 0x56E3: case 0x56F3: case 0x5727:
        case 0x58F2: case 0x5909: case 0x5B9F: case 0x5BFE: case 0x5C02: case 0x5E30: case 0x5E81: case 0x5E83:
        case 0x5FDC: case 0x6226: case 0x623B: case 0x6255: case 0x629C: case 0x629E: case 0x62E1: case 0x6319:
        case 0x635C: case 0x63B2: case 0x63FA: case 0x6442: case 0x6483: case 0x6589: case 0x658E: case 0x663C:
        case 0x66A6: case 0x6804: case 0x685C: case 0x691C: case 0x6A29: case 0x6B53: case 0x6B69: case 0x6B6F:
        case 0x6B73: case 0x6B74: case 0x6C17: case 0x6CA2: case 0x6D5C: case 0x6D99: case 0x6E08: case 0x6E80:
        case 0x6EDD: case 0x713C: case 0x7523: case 0x7573: case 0x767A: case 0x770C: case 0x7A42: case 0x7A4F:
        case 0x7ADC: case 0x7C8B: case 0x7D4C: case 0x7D75: case 0x7D9A: case 0x7DCF: case 0x7DD1: case 0x7DD2:
        case 0x7DF4: case 0x7E01: case 0x7E26: case 0x7E2E: case 0x7E4A: case 0x8074: case 0x8133: case 0x81D3:
        case 0x8217: case 0x82B8: case 0x8535: case 0x85AC: case 0x86CD: case 0x885B: case 0x899A: case 0x89A7:
        case 0x89B3: case 0x8A33: case 0x8A3C: case 0x8AAD: case 0x8B72: case 0x8C4A: case 0x8CDB: case 0x8FBA:
        case 0x8FBC: case 0x9013: case 0x9045: case 0x9078: case 0x90F7: case 0x9154: case 0x91B8: case 0x91C8:
        case 0x9244: case 0x9271: case 0x92AD: case 0x92F3: case 0x9332: case 0x95A2: case 0x95D8: case 0x9665:
        case 0x967A: case 0x96A0: case 0x96D1: case 0x970A: case 0x97FF: case 0x983C: case 0x9854: case 0x9855:
        case 0x985E: case 0x99C5: case 0x99C6: case 0x9A12: case 0x9A13: case 0x9AEA: case 0x9D8F: case 0x9ED2:
        case 0x9ED9: case 0x9F62:
            return true;
        default: return false;
    }
}

// High-frequency Simplified / Japanese-Shinjitai codepoints whose Traditional Chinese form differs.
bool isNonTraditionalCjkCp(uint32_t cp) {
    switch (cp) {
        case 0x4E07: case 0x4E0E: case 0x4E2A: case 0x4E3A: case 0x4F53: case 0x515A: case 0x533A: case 0x533B:
        case 0x53CC: case 0x53D1: case 0x53D8: case 0x53F7: case 0x56FD: case 0x56FE: case 0x58F0: case 0x5B66:
        case 0x5B9D: case 0x5B9E: case 0x5BF9: case 0x5C5E: case 0x5E2F: case 0x5E7F: case 0x5F53: case 0x5F55:
        case 0x603B: case 0x62C5: case 0x6570: case 0x65AD: case 0x65F6: case 0x673A: case 0x6742: case 0x6743:
        case 0x6761: case 0x6765: case 0x68C0: case 0x6C14: case 0x6D4E: case 0x6EE1: case 0x706F: case 0x70B9:
        case 0x72EC: case 0x72ED: case 0x732E: case 0x753B: case 0x7815: case 0x793C: case 0x79BB: case 0x7C7B:
        case 0x7EA7: case 0x7EC3: case 0x7ECF: case 0x7EED: case 0x866B: case 0x89C2: case 0x89E6: case 0x8A89:
        case 0x8BC1: case 0x8BD1: case 0x8BFB: case 0x8F9E: case 0x8FB9: case 0x8FD9: case 0x9009: case 0x94C1:
        case 0x9669: case 0x968F: case 0x96BE: case 0x9898: case 0x9A8C: case 0x9EA6: case 0x5173: case 0x4E13:
        case 0x5356:
            return true;
        default: return false;
    }
}

// High-frequency Traditional / Japanese Kanji codepoints whose Simplified Chinese form differs.
bool isNonSimplifiedCjkCp(uint32_t cp) {
    switch (cp) {
        case 0x500B: case 0x5074: case 0x5099: case 0x512A: case 0x52D5: case 0x54E1: case 0x554F: case 0x5831:
        case 0x5834: case 0x614B: case 0x6642: case 0x66F8: case 0x6771: case 0x696D: case 0x69CB: case 0x6A19:
        case 0x6A5F: case 0x7121: case 0x73FE: case 0x7B46: case 0x7BC0: case 0x7BC4: case 0x7BC9: case 0x7C21:
        case 0x7D00: case 0x7D04: case 0x7D0D: case 0x7D14: case 0x7D19: case 0x7D1A: case 0x7D30: case 0x7D42:
        case 0x7D44: case 0x7D50: case 0x7D66: case 0x7D71: case 0x7DAD: case 0x7DB2: case 0x7DDA: case 0x7DE8:
        case 0x7FA9: case 0x7FD2: case 0x8056: case 0x805E: case 0x8077: case 0x8208: case 0x8266: case 0x83EF:
        case 0x8449: case 0x8853: case 0x88DC: case 0x88FD: case 0x8907: case 0x898B: case 0x898F: case 0x89AA:
        case 0x8A08: case 0x8A18: case 0x8A2D: case 0x8A31: case 0x8A34: case 0x8A3A: case 0x8A55: case 0x8A5E:
        case 0x8A66: case 0x8A69: case 0x8A71: case 0x8A73: case 0x8A8C: case 0x8A8D: case 0x8A98: case 0x8A9E:
        case 0x8AA4: case 0x8AAC: case 0x8AB2: case 0x8ABF: case 0x8AC7: case 0x8ACB: case 0x8AD6: case 0x8AF8:
        case 0x8B1B: case 0x8B1D: case 0x8B58: case 0x8B66: case 0x8B70: case 0x8B77: case 0x8CB4: case 0x8CB7:
        case 0x8CBB: case 0x8CC7: case 0x8CDE: case 0x8CEA: case 0x8CAC: case 0x8ECA: case 0x9023: case 0x9032:
        case 0x904B: case 0x904E: case 0x9054: case 0x9055: case 0x9060: case 0x9069: case 0x907A: case 0x9084:
        case 0x9577: case 0x9580: case 0x958B: case 0x9593: case 0x9678: case 0x967D: case 0x968A: case 0x968E:
        case 0x969B: case 0x96FB: case 0x9802: case 0x9805: case 0x9806: case 0x9810: case 0x9818: case 0x982D:
        case 0x983B: case 0x984C: case 0x9858: case 0x9867: case 0x98A8: case 0x98DB: case 0x98EF: case 0x98F2:
        case 0x990A: case 0x9928: case 0x99AC: case 0x9B5A: case 0x9BAE: case 0x9CE5: case 0x9CF4:
            return true;
        default: return false;
    }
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

    void feed(const std::string& tok) {
        ++totalToks;
        if (isMathOperatorToken(tok)) { ++mathOps; return; }
        if (isSubstantiveNonLookupToken(tok)) ++substantive;
        if (looksLikeMojibakeToken(tok)) {
            ++mojibake;
            if (tokenHasSevereMojibakeChars(tok)) ++severeMojibake;
            else ++asciiMojibake;
        } else if (isPureLatinWordToken(tok) && countUtf8Codepoints(tok) >= 4) {
            ++cleanLongWords;
        }
        if (tok.size() == 1 && isAsciiAlpha(tok[0])) {
            ++singleAscii;
            if (tok[0] != 'a' && tok[0] != 'A' && tok[0] != 'I') ++nonWordSingleAscii;
        }
    }

    bool isShatteredSingleLetters() const {
        return totalToks >= 4 && mathOps == 0 &&
               singleAscii * 100 >= totalToks * 60 && nonWordSingleAscii >= 3;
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
    int digits = 0, lettersAfterLastDigit = 0, latinAccented = 0, rareAccented = 0;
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
            if (isRareMojibakeDiacritic(cp)) ++rareAccented;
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

    if (rareAccented >= 2 && latinAccented >= 3) return true;
    if (latinAccented >= 1 && (digits >= 1 || weirdInternalSymbols >= 1 || nonAsciiMiscSymbols >= 1 || internalPunct >= 1)) return true;
    if (latinAccented >= 1 && lowerToUpper >= 1) return true;
    if (nonAsciiMiscSymbols >= 2 && (asciiLetters >= 1 || digits >= 1)) return true;
    if (weirdInternalSymbols >= 1 && upperRunToLowerAfterWeird >= 1) return true;
    // Cross-script Cyrillic-as-Latin artifacts (e.g. "npe3'.ueHT", "BOJIOA'.IMMP", "YKpaiH1,1", "3eneHcbKMii")
    if (hasInteriorApostropheDot && !hasCodeBracket && (asciiLetters >= 2 || digits >= 1)) return true;
    if (hasCommaBetweenDigits && !hasCodeBracket && asciiUpperCount >= 1 && asciiLowerCount >= 1) return true;
    if (startsDigit && !hasCodeBracket && !hasHyphenOrUnderscore && asciiLetters >= 4 &&
        (lowerToUpper >= 2 || (lowerToUpper >= 1 && firstLowerRunAfterDigit >= 2))) return true;
    if (digits == 0 && !hasCodeBracket && !hasHyphenOrUnderscore && !hasDot) {
        if (upperRuns >= 3 && asciiUpperCount > asciiLowerCount && maxLowerRun <= 3) return true;
        if (startsLower && lowerToUpper >= 2 && hasUpperRunToLower && maxLowerRun <= 3) return true;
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
    if (hasCrossScriptCjkOcrCorruption(line.text)) return true;
    OcrGarbleStats st;
    for (const auto& w : line.words) {
        if (hasCrossScriptCjkOcrCorruption(w.text)) return true;
        st.feed(w.text);
    }
    if (st.mojibake > 0) {
        if (st.substantive <= 2 || (st.mathOps == 0 && st.cleanLongWords == 0)) return true;
        if (st.mojibake >= 2 && st.mojibake * 100 >= st.substantive * 35) return true;
    }
    return st.isShatteredSingleLetters();
}

bool looksLikeGarbledOcrText(const std::string& text) {
    if (text.empty()) return false;
    if (hasCrossScriptCjkOcrCorruption(text)) return true;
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

bool looksLikeKanaStrippedJapaneseCjk(const std::string& text) {
    if (text.empty()) return false;
    int cjk = 0, kana = 0, jpOnly = 0, nonTrad = 0, nonSimp = 0;
    for (size_t pos = 0; pos < text.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(text, pos);
        if (isKanaCp(cp)) { ++kana; continue; }
        if (isCjkIdeographCp(cp)) {
            ++cjk;
            if (isJapaneseOnlyKanjiCp(cp)) ++jpOnly;
            else if (isNonTraditionalCjkCp(cp)) ++nonTrad;
            else if (isNonSimplifiedCjkCp(cp)) ++nonSimp;
        }
    }
    if (kana > 0 || cjk < 4) return false;
    if (jpOnly >= 1) return true;
    return nonTrad >= 1 && nonSimp >= 1 && (nonTrad + nonSimp >= 3);
}

namespace ocr_detail {

bool isSuspectLatinHallucination(const std::string& w, const OcrLineBox& line,
                                 const WordExistsFn& isKnownWord) {
    if (w.size() < 2 || w.size() > 24 || (isKnownWord && isKnownWord(w))) return false;

    bool suspect = false;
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
        suspect = (erraticUpperTail || vowellessMixed);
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
        if (cl.size() >= 4 && isPureLatinWordToken(cl) && (!isKnownWord || isKnownWord(cl))) {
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

    const bool pGarbSent = looksLikeGarbledOcrText(primaryHit.sentence);
    const bool sGarbSent = looksLikeGarbledOcrText(secondaryHit.sentence);
    const bool pKnown = isKnownWord ? isKnownWord(primaryHit.word) : false;
    const bool sKnown = isKnownWord ? isKnownWord(secondaryHit.word) : false;

    if (toLowerUtf8(primaryHit.word) == toLowerUtf8(secondaryHit.word)) {
        if (pGarbSent && !sGarbSent) return secondaryHit;
        if (!sGarbSent && secondaryHit.sentence.size() > primaryHit.sentence.size() + 6) return secondaryHit;
        return primaryHit;
    }
    if (!pKnown && sKnown && !sGarbSent) return secondaryHit;
    if (!pKnown && !sKnown) {
        if (pGarbSent && !sGarbSent) return secondaryHit;
        if (countUtf8Codepoints(primaryHit.word) <= 2 &&
            countUtf8Codepoints(secondaryHit.word) >= 3 && !sGarbSent) return secondaryHit;
    }
    return primaryHit;
}

bool hasSuspiciousOcrSentenceBoundary(const OcrHit& hit) {
    if (!hit.hasSentenceContext || hit.sentence.empty()) return false;
    if (hit.sentenceTruncated) return true;

    const std::string s = trimAscii(!hit.paragraphContext.empty() ? hit.paragraphContext : hit.sentence);
    if (s.empty()) return false;

    // 1) Unbalanced parentheses or brackets across the captured OCR block (e.g. "... ratio ( o." or
    //    "truncated / salvaged JSON) plus ..." when the opening/closing line was physically clipped)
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

    // 2) Dangling leading or trailing operators/connectors on the captured block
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

    // 3) Dangling single-letter lowercase OCR fragment + '.' at end (e.g. "( o.", " l.")
    if (lastCh == '.' && s.size() >= 3 && isAsciiLower(s[s.size() - 2])) {
        char before = s[s.size() - 3];
        if (before == ' ' || before == '(' || before == '[') return true;
    }
    return false;
}

} // namespace hoverdict
