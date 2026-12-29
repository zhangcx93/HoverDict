#include "dict/phonetic_utils.h"

#include "ai/ai_client.h"
#include "common/utf8.h"
#include "dict/hdict_reader.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace hoverdict {

namespace {

bool isChineseWord(const std::string& word) {
    if (word.empty()) return false;
    ScriptCounts sc = countScriptsUtf8(word);
    return sc.cjk > 0 && sc.kana == 0 && sc.hangul == 0;
}

bool hasKanaOrHangul(const std::string& s) {
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (isKanaCp(cp) || isHangulCp(cp) || (cp >= 0x3100 && cp <= 0x312F)) return true; // Incl. Bopomofo/Zhuyin
    }
    return false;
}

bool hasIpaSpecificChars(const std::string& s) {
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        if ((cp >= 0x0250 && cp <= 0x02AF) || // IPA Extensions (ə, ɪ, ʃ, ʒ, ɾ, ɯ, ʁ, ɕ, ...)
            cp == 0x02C8 || cp == 0x02CC ||   // ˈ ˌ primary/secondary stress
            cp == 0x02D0 || cp == 0x02D1 ||   // ː ˑ length marks
            cp == 0x00E6 || cp == 0x00F0 ||   // æ ð
            cp == 0x014B || cp == 0x03B8 ||   // ŋ θ
            cp == 0x0294 || cp == 0x0295 ||   // ʔ ʕ
            cp == 0x0127 || cp == 0x02B2 ||   // ħ ʲ
            cp == 0x04D9) {                   // ECDICT Cyrillic schwa ә
            return true;
        }
    }
    return false;
}

bool isPinyinVowelCp(uint32_t cp) {
    return cp == 'a' || cp == 'A' || cp == 'e' || cp == 'E' ||
           cp == 'i' || cp == 'I' || cp == 'o' || cp == 'O' ||
           cp == 'u' || cp == 'U' || cp == 0x00FC || cp == 0x00DC; // ü Ü
}

void appendToneMarkedCp(uint32_t cp, int tone, std::string& out) {
    if (tone < 1 || tone > 4) {
        encodeUtf8Codepoint(cp, out);
        return;
    }
    const int idx = tone - 1;
    struct ToneRow { uint32_t base; uint32_t toned[4]; };
    static constexpr ToneRow kToneTable[] = {
        { 'a',    { 0x0101, 0x00E1, 0x01CE, 0x00E0 } }, // ā á ǎ à
        { 'A',    { 0x0100, 0x00C1, 0x01CD, 0x00C0 } }, // Ā Á Ǎ À
        { 'e',    { 0x0113, 0x00E9, 0x011B, 0x00E8 } }, // ē é ě è
        { 'E',    { 0x0112, 0x00C9, 0x011A, 0x00C8 } }, // Ē É Ě È
        { 'i',    { 0x012B, 0x00ED, 0x01D0, 0x00EC } }, // ī í ǐ ì
        { 'I',    { 0x012A, 0x00CD, 0x01CF, 0x00CC } }, // Ī Í Ǐ Ì
        { 'o',    { 0x014D, 0x00F3, 0x01D2, 0x00F2 } }, // ō ó ǒ ò
        { 'O',    { 0x014C, 0x00D3, 0x01D1, 0x00D2 } }, // Ō Ó Ǒ Ò
        { 'u',    { 0x016B, 0x00FA, 0x01D4, 0x00F9 } }, // ū ú ǔ ù
        { 'U',    { 0x016A, 0x00DA, 0x01D3, 0x00D9 } }, // Ū Ú Ǔ Ù
        { 0x00FC, { 0x01D6, 0x01D8, 0x01DA, 0x01DC } }, // ǖ ǘ ǚ ǜ
        { 0x00DC, { 0x01D5, 0x01D7, 0x01D9, 0x01DB } }, // Ǖ Ǘ Ǚ Ǜ
        { 'm',    { 0,      0x1E3F, 0,      0      } }, // ḿ
        { 'M',    { 0,      0x1E3E, 0,      0      } }, // Ḿ
        { 'n',    { 0,      0x0144, 0x0148, 0x01F9 } }, // ń ň ǹ
        { 'N',    { 0,      0x0143, 0x0147, 0x01F8 } }, // Ń Ň Ǹ
    };
    static constexpr uint32_t kCombining[4] = { 0x0304, 0x0301, 0x030C, 0x0300 };
    for (const auto& r : kToneTable) {
        if (r.base != cp) continue;
        if (r.toned[idx] != 0) {
            encodeUtf8Codepoint(r.toned[idx], out);
        } else {
            encodeUtf8Codepoint(cp, out);
            encodeUtf8Codepoint(kCombining[idx], out);
        }
        return;
    }
    encodeUtf8Codepoint(cp, out);
}

// Validates whether a lowercased UTF-8 syllable base (with u:/v already normalized to ü)
// is a valid Hanyu Pinyin syllable (including CC-CEDICT's 417 syllable bases + rare nasals).
bool isValidPinyinSyllableBase(const std::string& lowBase) {
    if (lowBase.empty() || lowBase.size() > 8) return false;
    if (lowBase == "r" || lowBase == "m" || lowBase == "n" || lowBase == "ng" ||
        lowBase == "hm" || lowBase == "hng" || lowBase == "xx") {
        return true;
    }

    std::string init;
    std::string fin = lowBase;
    if (lowBase.size() >= 2 &&
        ((lowBase[0] == 'z' || lowBase[0] == 'c' || lowBase[0] == 's') && lowBase[1] == 'h')) {
        init = lowBase.substr(0, 2);
        fin = lowBase.substr(2);
    } else {
        static constexpr const char* kSingleInits = "bpmfdtnlgkhjqxrzcsyw";
        if (std::strchr(kSingleInits, lowBase[0]) != nullptr) {
            init = lowBase.substr(0, 1);
            fin = lowBase.substr(1);
        }
    }

    if (fin.empty()) return false;

    // Reject impossible 'o' combos like "co" (protects "CO2")
    if (fin == "o") {
        return init.empty() || init == "b" || init == "p" || init == "m" || init == "f" ||
               init == "l" || init == "y" || init == "w";
    }
    // 'ue' without umlaut only occurs after j/q/x/y (jue, que, xue, yue)
    if (fin == "ue") {
        return init == "j" || init == "q" || init == "x" || init == "y";
    }

    static constexpr const char* kFinals[] = {
        "a", "e", "i", "u", "\xC3\xBC",
        "ai", "ei", "ao", "ou", "an", "en", "ang", "eng", "ong", "er",
        "ia", "ie", "iao", "iu", "iou", "ian", "in", "iang", "ing", "iong",
        "ua", "uo", "uai", "ui", "uei", "uan", "un", "uen", "uang", "ueng",
        "\xC3\xBC""e", "\xC3\xBC""an", "\xC3\xBC""n"
    };
    for (const char* f : kFinals) {
        if (fin == f) return true;
    }
    return false;
}

bool isAllUnknownXx5(const std::string& s) {
    bool sawXx = false;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (static_cast<unsigned char>(s[i]) <= 0x20 || s[i] == ',' || s[i] == ';')) ++i;
        if (i >= s.size()) break;
        size_t st = i;
        while (i < s.size() && static_cast<unsigned char>(s[i]) > 0x20 && s[i] != ',' && s[i] != ';') ++i;
        std::string tok = toLowerAscii(s.substr(st, i - st));
        if (tok == "xx5" || tok == "xx") {
            sawXx = true;
        } else {
            return false;
        }
    }
    return sawXx;
}

bool convertSingleSyllable(const std::string& rawBase, int tone, bool allowStandaloneV,
                           std::string& outMarked, bool& outIsErhua) {
    outMarked.clear();
    outIsErhua = false;
    if (rawBase.empty() || tone < 1 || tone > 5) return false;

    // Decode rawBase into codepoints, replacing u:/U: (and v/V for ü) -> ü/Ü
    std::vector<uint32_t> cps;
    cps.reserve(rawBase.size());
    size_t p = 0;
    while (p < rawBase.size()) {
        uint32_t cp = decodeUtf8Codepoint(rawBase, p);
        if ((cp == 'u' || cp == 'U') && p < rawBase.size() && rawBase[p] == ':') {
            ++p;
            cps.push_back(cp == 'u' ? 0x00FCu : 0x00DCu);
        } else if (cp == 'v' || cp == 'V') {
            if (!allowStandaloneV && cps.empty()) return false;
            // After j/q/x/y, standard Pinyin omits umlaut dots (u instead of ü)
            bool prevJqxy = false;
            if (cps.size() == 1) {
                uint32_t lc = toLowerCodepoint(cps[0]);
                prevJqxy = (lc == 'j' || lc == 'q' || lc == 'x' || lc == 'y');
            }
            if (prevJqxy) cps.push_back(cp == 'v' ? 'u' : 'U');
            else cps.push_back(cp == 'v' ? 0x00FCu : 0x00DCu);
        } else {
            cps.push_back(cp);
        }
    }
    if (cps.empty() || cps.size() > 7) return false;

    std::string lowBase;
    lowBase.reserve(cps.size() + 2);
    for (uint32_t cp : cps) encodeUtf8Codepoint(toLowerCodepoint(cp), lowBase);

    if (!isValidPinyinSyllableBase(lowBase)) return false;

    if (lowBase == "r" && tone == 5) {
        outIsErhua = true;
        outMarked = (cps[0] == 'R') ? "R" : "r";
        return true;
    }

    if (tone == 5) {
        for (uint32_t cp : cps) encodeUtf8Codepoint(cp, outMarked);
        return true;
    }

    // Standard Hanyu Pinyin tone placement:
    // 1) 'a' or 'e' always takes the tone mark
    // 2) 'ou' places the tone mark on 'o'
    // 3) Otherwise the LAST vowel takes the tone mark
    // 4) Special syllabic nasals (m, n, ng, hm, hng): mark 'm' or 'n'
    size_t targetIdx = std::string::npos;
    for (size_t i = 0; i < cps.size(); ++i) {
        if (cps[i] == 'a' || cps[i] == 'A' || cps[i] == 'e' || cps[i] == 'E') {
            targetIdx = i;
            break;
        }
    }
    if (targetIdx == std::string::npos) {
        for (size_t i = 0; i + 1 < cps.size(); ++i) {
            if ((cps[i] == 'o' || cps[i] == 'O') && (cps[i + 1] == 'u' || cps[i + 1] == 'U')) {
                targetIdx = i;
                break;
            }
        }
    }
    if (targetIdx == std::string::npos) {
        for (size_t i = cps.size(); i > 0; --i) {
            if (isPinyinVowelCp(cps[i - 1])) {
                targetIdx = i - 1;
                break;
            }
        }
    }
    if (targetIdx == std::string::npos) {
        for (size_t i = 0; i < cps.size(); ++i) {
            if (cps[i] == 'm' || cps[i] == 'M' || cps[i] == 'n' || cps[i] == 'N') {
                targetIdx = i;
                break;
            }
        }
    }

    for (size_t i = 0; i < cps.size(); ++i) {
        if (i == targetIdx) appendToneMarkedCp(cps[i], tone, outMarked);
        else encodeUtf8Codepoint(cps[i], outMarked);
    }
    return true;
}

bool isPinyinBaseCharAt(const std::string& s, size_t pos, size_t& outLen) {
    unsigned char c = static_cast<unsigned char>(s[pos]);
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
        outLen = 1;
        return true;
    }
    if (c == ':' && pos > 0 && (s[pos - 1] == 'u' || s[pos - 1] == 'U')) {
        outLen = 1;
        return true;
    }
    // UTF-8 ü (C3 BC) or Ü (C3 9C)
    if (c == 0xC3 && pos + 1 < s.size() &&
        (static_cast<unsigned char>(s[pos + 1]) == 0xBC || static_cast<unsigned char>(s[pos + 1]) == 0x9C)) {
        outLen = 2;
        return true;
    }
    return false;
}

std::string normalizeIpaQuirks(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    size_t pos = 0;
    uint32_t prevCp = 0;
    while (pos < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (cp == 0x04D9) {
            // ECDICT uses Cyrillic small schwa 'ә' -> IPA schwa 'ə'
            encodeUtf8Codepoint(0x0259, out);
            prevCp = 0x0259;
            continue;
        }
        if (cp == '\'' && pos < s.size()) {
            size_t peek = pos;
            uint32_t nextCp = decodeUtf8Codepoint(s, peek);
            bool nextIsPhonetic = isAsciiLetterCp(nextCp) || nextCp >= 0x00C0;
            if (nextIsPhonetic) {
                encodeUtf8Codepoint(0x02C8, out); // ˈ primary stress
                prevCp = 0x02C8;
                continue;
            }
        }
        if (cp == ':') {
            bool prevIsLowerOrIpa = (prevCp >= 'a' && prevCp <= 'z') || prevCp >= 0x00C0;
            if (prevIsLowerOrIpa) {
                encodeUtf8Codepoint(0x02D0, out); // ː IPA length mark
                prevCp = 0x02D0;
                continue;
            }
        }
        encodeUtf8Codepoint(cp, out);
        prevCp = cp;
    }
    return out;
}

std::string stripForDedupCompare(const std::string& s) {
    // Take part before parenthetical explanation '(' or '（'
    size_t cut = s.size();
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == '(' || (c == 0xEF && i + 2 < s.size() &&
                         static_cast<unsigned char>(s[i + 1]) == 0xBC &&
                         static_cast<unsigned char>(s[i + 2]) == 0x88)) {
            cut = i;
            break;
        }
    }
    std::string low = toLowerUtf8(trimAscii(s.substr(0, cut)));
    std::string out;
    out.reserve(low.size());
    for (unsigned char c : low) {
        if (c <= 0x20 || c == '.' || c == ',' || c == ';' || c == ':' || c == '!' || c == '?') continue;
        out.push_back(static_cast<char>(c));
    }
    return out;
}

bool isAlphanumericCodeWord(const std::string& word) {
    if (word.empty()) return false;
    ScriptCounts sc = countScriptsUtf8(word);
    if (sc.cjkAll() > 0) return false; // Allow CJK+ASCII terms like "C盘" or "T恤"
    bool hasAlpha = false, hasDigit = false, hasInternalUpper = false;
    bool prevWasLower = false;
    for (unsigned char c : word) {
        if (c >= '0' && c <= '9') {
            hasDigit = true;
            prevWasLower = false;
        } else if (c >= 'A' && c <= 'Z') {
            hasAlpha = true;
            if (prevWasLower) hasInternalUpper = true;
            prevWasLower = false;
        } else if (c >= 'a' && c <= 'z') {
            hasAlpha = true;
            prevWasLower = true;
        } else {
            prevWasLower = false;
        }
    }
    return hasAlpha && hasDigit && (hasInternalUpper || word.size() >= 4);
}

} // namespace

bool hasPinyinUniqueToneMark(const std::string& s) {
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (cp == 0x0100 || cp == 0x0101 || cp == 0x01CD || cp == 0x01CE ||
            cp == 0x0112 || cp == 0x0113 || cp == 0x011A || cp == 0x011B ||
            cp == 0x012A || cp == 0x012B || cp == 0x01CF || cp == 0x01D0 ||
            cp == 0x014C || cp == 0x014D || cp == 0x01D1 || cp == 0x01D2 ||
            cp == 0x016A || cp == 0x016B || cp == 0x01D3 || cp == 0x01D4 ||
            (cp >= 0x01D5 && cp <= 0x01DC)) {
            return true;
        }
    }
    return false;
}

bool looksLikeChinesePinyinForNonChineseWord(const std::string& word, const std::string& phonetic) {
    const std::string s = trimAscii(phonetic);
    if (s.empty() || hasKanaOrHangul(s) || hasIpaSpecificChars(s)) return false;

    bool sawNonOuToneMark = false;
    bool sawOuMacron = false;
    std::vector<std::string> baseSyls;
    std::string cur;
    auto flushSyl = [&]() {
        if (!cur.empty()) {
            baseSyls.push_back(std::move(cur));
            cur.clear();
        }
    };

    for (size_t pos = 0; pos < s.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (cp == ' ' || cp == '\'' || cp == '-') {
            flushSyl();
            continue;
        }
        if (cp == 0x0300 || cp == 0x0301 || cp == 0x030C) { sawNonOuToneMark = true; continue; }
        if (cp == 0x0304) { sawOuMacron = true; continue; }
        const uint32_t lo = toLowerCodepoint(cp);
        if (lo >= 'a' && lo <= 'z') {
            cur.push_back(static_cast<char>(lo));
            continue;
        }
        if (lo == 0x014D || lo == 0x016B) { // ō ū (shared with Japanese Hepburn Romaji)
            sawOuMacron = true;
            cur.push_back(lo == 0x014D ? 'o' : 'u');
        } else if (lo == 0x0101 || lo == 0x00E1 || lo == 0x01CE || lo == 0x00E0) {
            sawNonOuToneMark = true; cur.push_back('a');
        } else if (lo == 0x0113 || lo == 0x00E9 || lo == 0x011B || lo == 0x00E8) {
            sawNonOuToneMark = true; cur.push_back('e');
        } else if (lo == 0x012B || lo == 0x00ED || lo == 0x01D0 || lo == 0x00EC) {
            sawNonOuToneMark = true; cur.push_back('i');
        } else if (lo == 0x00F3 || lo == 0x01D2 || lo == 0x00F2) {
            sawNonOuToneMark = true; cur.push_back('o');
        } else if (lo == 0x00FA || lo == 0x01D4 || lo == 0x00F9) {
            sawNonOuToneMark = true; cur.push_back('u');
        } else if (lo == 0x00FC || (lo >= 0x01D5 && lo <= 0x01DC)) {
            sawNonOuToneMark = true; cur += "\xC3\xBC";
        } else if (lo == 0x0144 || lo == 0x0148 || lo == 0x01F9) {
            sawNonOuToneMark = true; cur.push_back('n');
        } else if (lo == 0x1E3F) {
            sawNonOuToneMark = true; cur.push_back('m');
        } else {
            return false;
        }
    }
    flushSyl();
    if (baseSyls.empty() || (!sawNonOuToneMark && !sawOuMacron)) return false;

    auto canSegmentPinyinBase = [](const std::string& tok) -> bool {
        if (tok.empty()) return false;
        if (isValidPinyinSyllableBase(tok)) return true;
        if (tok.size() > 36) return false;
        std::vector<uint8_t> dp(tok.size() + 1, 0);
        dp[0] = 1;
        for (size_t i = 0; i < tok.size(); ++i) {
            if (!dp[i]) continue;
            for (size_t len = 1; len <= 7 && i + len <= tok.size(); ++len) {
                if (isValidPinyinSyllableBase(tok.substr(i, len))) {
                    dp[i + len] = 1;
                }
            }
        }
        return dp[tok.size()] != 0;
    };

    for (const auto& syl : baseSyls) {
        if (!canSegmentPinyinBase(syl)) return false;
    }
    if (sawNonOuToneMark) return true;
    const size_t wordCps = countUtf8Codepoints(trimAscii(word));
    return (baseSyls.size() >= 2 && baseSyls.size() == wordCps);
}

bool isCrossScriptInvalidLemma(const std::string& word, const std::string& lemma) {
    if (word.empty() || lemma.empty()) return false;
    const ScriptCounts wSc = countScriptsUtf8(word);
    const ScriptCounts lSc = countScriptsUtf8(lemma);
    if (wSc.total() == 0 || lSc.total() == 0) return true;
    if ((wSc.cjk + wSc.kana) > 0 && wSc.latin == 0) return (lSc.cjk + lSc.kana) == 0 || lSc.latin > 0;
    if (wSc.hangul > 0 && wSc.latin == 0) return lSc.hangul == 0 || lSc.latin > 0;
    if (wSc.cyrillic > 0 && wSc.latin == 0) return lSc.cyrillic == 0 || lSc.latin > 0;
    if (wSc.arabic > 0 && wSc.latin == 0) return lSc.arabic == 0 || lSc.latin > 0;
    if (wSc.hebrew > 0 && wSc.latin == 0) return lSc.hebrew == 0 || lSc.latin > 0;
    if (wSc.greek > 0 && wSc.latin == 0) return lSc.greek == 0 || lSc.latin > 0;
    if (wSc.indic > 0 && wSc.latin == 0) return lSc.indic == 0 || lSc.latin > 0;
    if (wSc.unspacedBrahmic > 0 && wSc.latin == 0) return lSc.unspacedBrahmic == 0 || lSc.latin > 0;
    if (wSc.latin > 0 && (wSc.cjk + wSc.kana + wSc.hangul + wSc.cyrillic + wSc.arabic) == 0) {
        return lSc.latin == 0 || (lSc.cjk + lSc.kana + lSc.hangul + lSc.cyrillic + lSc.arabic) > 0;
    }
    return false;
}

bool isPureInflectionStubEntry(const DictEntry& entry) {
    if (entry.senses.empty()) return true;
    if (entry.senses.size() != 1) return false;
    const auto& s = entry.senses[0];
    if (!s.zh.empty()) {
        if (s.zh.size() > 72) return false;
        static constexpr const char* kZhStubMarkers[] = {
            "\xE7\x9A\x84\xE8\xBF\x87\xE5\x8E\xBB\xE5\xBC\x8F",             // 的过去式
            "\xE7\x9A\x84\xE8\xBF\x87\xE5\x8E\xBB\xE5\x88\x86\xE8\xAF\x8D", // 的过去分词
            "\xE7\x9A\x84\xE7\x8E\xB0\xE5\x9C\xA8\xE5\x88\x86\xE8\xAF\x8D", // 的现在分词
            "\xE7\x9A\x84\xE5\xA4\x8D\xE6\x95\xB0",                         // 的复数
            "\xE7\x9A\x84\xE7\xAC\xAC\xE4\xB8\x89\xE4\xBA\xBA\xE7\xA7\xB0", // 的第三人称
            "\xE7\x9A\x84\xE6\xAF\x94\xE8\xBE\x83\xE7\xBA\xA7",             // 的比较级
            "\xE7\x9A\x84\xE6\x9C\x80\xE9\xAB\x98\xE7\xBA\xA7",             // 的最高级
            "\xE8\xAF\x8D\xE5\xBD\xA2\xE8\xBF\x98\xE5\x8E\x9F"              // 词形还原
        };
        // Only a pure stub when the entire gloss is an inflection pointer (no real gloss before '(' or ';' or '；')
        if (s.zh.find('(') != std::string::npos || s.zh.find("\xEF\xBC\x88") != std::string::npos ||
            s.zh.find(';') != std::string::npos || s.zh.find("\xEF\xBC\x9B") != std::string::npos) {
            return false;
        }
        for (const char* m : kZhStubMarkers) {
            if (s.zh.find(m) != std::string::npos) return true;
        }
        return false;
    }
    if (!s.en.empty() && s.en.size() <= 72 && s.en.find(';') == std::string::npos) {
        std::string low = toLowerAscii(trimAscii(s.en));
        static constexpr const char* kEnStubPrefixes[] = {
            "plural of ", "past tense of ", "past participle of ", "present participle of ",
            "third-person singular", "third person singular", "simple past of ",
            "comparative of ", "superlative of ", "inflection of "
        };
        for (const char* p : kEnStubPrefixes) {
            if (low.rfind(p, 0) == 0) return true;
        }
    }
    return false;
}

std::string convertNumberedPinyinToToneMarks(const std::string& input, bool chineseContext) {
    std::string s = trimAscii(input);
    if (s.empty()) return {};
    if (isAllUnknownXx5(s)) return {};

    // Quick exit: if there are no digits 1..5 and no u:/U:, nothing to convert
    bool hasToneDigitOrUColon = false;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c >= '1' && c <= '5') { hasToneDigitOrUColon = true; break; }
        if (c == ':' && i > 0 && (s[i - 1] == 'u' || s[i - 1] == 'U')) { hasToneDigitOrUColon = true; break; }
    }
    if (!hasToneDigitOrUColon) return s;

    // Never touch IPA strings
    if (!chineseContext && hasIpaSpecificChars(s)) return s;

    std::string out;
    out.reserve(s.size() + 16);
    bool prevWasConvertedPinyin = false;
    int convertedCount = 0;

    size_t i = 0;
    while (i < s.size()) {
        size_t chLen = 0;
        if (isPinyinBaseCharAt(s, i, chLen)) {
            size_t start = i;
            size_t cur = i;
            while (cur < s.size()) {
                size_t step = 0;
                if (!isPinyinBaseCharAt(s, cur, step)) break;
                cur += step;
            }
            if (cur < s.size() && s[cur] >= '1' && s[cur] <= '5') {
                // Ensure the tone digit is NOT part of a multi-digit number (e.g. "B12")
                bool followedByDigit = (cur + 1 < s.size() && s[cur + 1] >= '0' && s[cur + 1] <= '9');
                if (!followedByDigit) {
                    int tone = s[cur] - '0';
                    std::string rawBase = s.substr(start, cur - start);
                    std::string marked;
                    bool isErhua = false;
                    // For single-letter uppercase + digit like "A4", require chineseContext or prior pinyin
                    bool singleUpper = (rawBase.size() == 1 && rawBase[0] >= 'A' && rawBase[0] <= 'Z');
                    if ((!singleUpper || chineseContext || convertedCount > 0) &&
                        convertSingleSyllable(rawBase, tone, chineseContext, marked, isErhua)) {
                        if (isErhua && prevWasConvertedPinyin && !out.empty() && out.back() == ' ') {
                            out.pop_back();
                        }
                        out += marked;
                        prevWasConvertedPinyin = true;
                        ++convertedCount;
                        i = cur + 1;
                        continue;
                    }
                }
            }
            // Copy non-matching letter run untouched (and handle bare u:/U: in chineseContext)
            if (chineseContext) {
                for (size_t k = start; k < cur; ++k) {
                    if ((s[k] == 'u' || s[k] == 'U') && k + 1 < cur && s[k + 1] == ':') {
                        encodeUtf8Codepoint(s[k] == 'u' ? 0x00FCu : 0x00DCu, out);
                        ++k;
                    } else {
                        out.push_back(s[k]);
                    }
                }
            } else {
                out.append(s, start, cur - start);
            }
            prevWasConvertedPinyin = false;
            i = cur;
            continue;
        }

        // Collapse CC-CEDICT's " , " -> ", " once we've converted pinyin
        if (s[i] == ',' && convertedCount > 0 && !out.empty() && out.back() == ' ') {
            out.pop_back();
            out.push_back(',');
            prevWasConvertedPinyin = false;
            ++i;
            continue;
        }

        if (s[i] == ' ') {
            if (!out.empty() && out.back() != ' ') out.push_back(' ');
            // Keep prevWasConvertedPinyin across a single space so "xia4 r5" -> "xiàr"
            ++i;
            continue;
        }

        prevWasConvertedPinyin = false;
        out.push_back(s[i++]);
    }

    return (convertedCount > 0 || chineseContext) ? trimAscii(out) : s;
}

std::string convertInlineBracketedPinyin(const std::string& text) {
    if (text.find('[') == std::string::npos) return text;

    std::string out;
    out.reserve(text.size() + 16);
    size_t pos = 0;
    while (pos < text.size()) {
        size_t lb = text.find('[', pos);
        if (lb == std::string::npos) {
            out.append(text, pos, text.size() - pos);
            break;
        }
        out.append(text, pos, lb - pos);
        size_t rb = text.find(']', lb + 1);
        if (rb == std::string::npos) {
            out.append(text, lb, text.size() - lb);
            break;
        }
        std::string inner = text.substr(lb + 1, rb - lb - 1);
        bool looksCandidate = !inner.empty() && inner.size() <= 96;
        bool hasDigit15 = false;
        if (looksCandidate) {
            for (unsigned char c : inner) {
                if (c >= '1' && c <= '5') hasDigit15 = true;
                else if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                           c == ' ' || c == ':' || c == ',' || c == '\'' || c == '-' || c == 0xC3 || c == 0xBC || c == 0x9C)) {
                    looksCandidate = false;
                    break;
                }
            }
        }
        out.push_back('[');
        if (looksCandidate && hasDigit15) {
            std::string conv = convertNumberedPinyinToToneMarks(inner, true);
            out += conv.empty() ? inner : conv;
        } else {
            out += inner;
        }
        out.push_back(']');
        pos = rb + 1;
    }
    return out;
}

bool isMissingOrStubPhonetic(const std::string& phonetic, const std::string& headword) {
    std::string s = trimAscii(phonetic);
    if (s.empty()) return true;
    if (isAllUnknownXx5(s)) return true;

    std::string low = toLowerAscii(s);
    if (low == "n/a" || low == "none" || low == "null" || low == "-" || low == "--" ||
        low == "unknown" || low == "//" || low == "[]") {
        return true;
    }

    // Strip outer slashes/brackets for stub inspection
    if (s.size() >= 2 && ((s.front() == '/' && s.back() == '/') || (s.front() == '[' && s.back() == ']'))) {
        s = trimAscii(s.substr(1, s.size() - 2));
        if (s.empty()) return true;
    }

    // ECDICT has truncated suffix-only phonetics like "-tiv" for full words like "coactive"
    std::string hw = trimAscii(headword);
    if (s.front() == '-' && (hw.empty() || hw.front() != '-')) {
        return true;
    }
    return false;
}

std::string normalizePhoneticForWord(const std::string& word, const std::string& rawPhonetic) {
    std::string s = trimAscii(rawPhonetic);
    if (s.empty() || s.size() > 120) return {};
    for (unsigned char c : s) {
        if (c == '\r' || c == '\n' || c == '\t') return {};
    }
    if (isMissingOrStubPhonetic(s, word)) return {};

    // Strip redundant outer /.../ or [...] (only when they wrap the ENTIRE string,
    // NOT mixed strings like "にほんご /ɲihoŋɡo/" where '/' starts mid-string)
    while (s.size() >= 2) {
        bool wrappedSlash = (s.front() == '/' && s.back() == '/' && s.find('/', 1) == s.size() - 1);
        bool wrappedBrack = (s.front() == '[' && s.back() == ']' && s.find(']', 1) == s.size() - 1);
        if (wrappedSlash || wrappedBrack) {
            s = trimAscii(s.substr(1, s.size() - 2));
        } else {
            break;
        }
    }
    if (isMissingOrStubPhonetic(s, word)) return {};

    const bool zhWord = isChineseWord(word);
    if (zhWord || (!hasIpaSpecificChars(s) && !hasKanaOrHangul(s))) {
        std::string conv = convertNumberedPinyinToToneMarks(s, zhWord);
        if (conv.empty()) return {};
        s = std::move(conv);
    }

    if (isMissingOrStubPhonetic(s, word)) return {};

    // Reject raw-word / hyphenated spelling echoes lacking IPA symbols across all scripts
    // (e.g. Hangul "작업파일" echoed as phonetic, or "çocuk-lar-ın" on "çocukların").
    if (!zhWord && !hasIpaSpecificChars(s)) {
        const std::string hw = trimAscii(word);
        if (!hw.empty()) {
            auto flattenEcho = [](const std::string& v) {
                std::string flat;
                for (size_t pos = 0; pos < v.size(); ) {
                    const size_t b0 = pos;
                    const uint32_t cp = decodeUtf8Codepoint(v, pos);
                    if (cp == '-' || cp == '.' || cp == ' ' || cp == '\'' || cp == 0x00B7) continue;
                    flat.append(v, b0, pos - b0);
                }
                return flat;
            };
            const bool trMode = hasTurkishSpecificChars(hw) || hasTurkishSpecificChars(s);
            const std::string flatS = toLowerUtf8(flattenEcho(s), trMode);
            const std::string flatHw = toLowerUtf8(flattenEcho(hw), trMode);
            if (!flatS.empty() && flatS == flatHw) {
                return {};
            }
        }
    }

    // Normalize ECDICT IPA quirks only for non-Chinese phonetic transcriptions
    if (!zhWord) {
        s = normalizeIpaQuirks(s);
    }
    return s;
}

std::string formatPhoneticForDisplay(const std::string& word, const std::string& phonetic) {
    std::string norm = normalizePhoneticForWord(word, phonetic);
    if (norm.empty()) return {};

    // 1) Chinese headword (without IPA symbols) -> bare tone-marked Pinyin, NO IPA slashes
    if (isChineseWord(word) && !hasIpaSpecificChars(norm)) {
        return norm;
    }
    // 2) Non-word / numeric headword (e.g. CEDICT "110" -> "yāo yāo líng") with Pinyin-unique tone marks
    if (hasPinyinUniqueToneMark(norm) && !hasIpaSpecificChars(norm) && !hasKanaOrHangul(norm)) {
        return norm;
    }
    // 3) Kana / Hangul / Zhuyin readings or mixed readings like "にほんご /ɲihoŋɡo/" -> display cleanly as-is
    if (hasKanaOrHangul(norm) || norm.find('/') != std::string::npos) {
        return norm;
    }
    // 4) Standard IPA (English, Turkish, French, German, Spanish, Russian, Arabic, Korean IPA, etc.) -> /.../
    return "/" + norm + "/";
}

bool isChineseHeadwordDictSource(const std::string& source, const std::string& phonetic) {
    const std::string low = toLowerAscii(source);
    const bool explicitNonZh =
        low.find("jpn") != std::string::npos || low.find("japanese") != std::string::npos ||
        low.find("jmdict") != std::string::npos || low.find("kor") != std::string::npos ||
        source.find("\xE6\x97\xA5") != std::string::npos || // 日
        source.find("\xE9\x9F\xA9") != std::string::npos || // 韩
        source.find("\xE9\x9F\x93") != std::string::npos;   // 韓
    if (explicitNonZh) return false;
    if (low.find("cedict") != std::string::npos || low.rfind("zho-", 0) == 0 ||
        low.find("chinese") != std::string::npos ||
        source.find("\xE6\xB1\x89") != std::string::npos || // 汉
        source.find("\xE6\xBC\xA2") != std::string::npos) { // 漢
        return true;
    }
    return !phonetic.empty() && hasPinyinUniqueToneMark(phonetic) &&
           !hasKanaOrHangul(phonetic) && phonetic.find('/') == std::string::npos;
}

bool stripMismatchedChineseDictForContext(DictEntry& dict,
                                          const std::string& contextSentence,
                                          const std::string& aiPhonetic,
                                          const std::string& aiSourceLang) {
    if (!dict.found) return false;
    const ScriptCounts ctxSc = countScriptsUtf8(contextSentence);
    const std::string lowLang = toLowerAscii(trimAscii(aiSourceLang));
    const size_t dashPos = lowLang.find('-');
    const std::string baseLang = (dashPos == std::string::npos) ? lowLang : lowLang.substr(0, dashPos);
    const bool hasExplicitAiLang = (baseLang.size() == 2 && baseLang[0] >= 'a' && baseLang[0] <= 'z' &&
                                    baseLang[1] >= 'a' && baseLang[1] <= 'z');
    const bool langIsJaOrKo = (baseLang == "ja" || baseLang == "ko");
    const bool isJaOrKo = (ctxSc.kana > 0 || ctxSc.hangul > 0 || hasKanaOrHangul(aiPhonetic) || langIsJaOrKo);
    const bool langIsNonEn = hasExplicitAiLang && baseLang != "en";

    // Language-neutral proclitic fallback (e.g. "L'intelligence", "d'aujourd'hui", "qu'une" resolved via lemma):
    // exact English entries like "o'clock" have empty lemma and normal contractions like "don't" have apostrophe >= 3.
    const size_t apos = dict.queriedWord.find('\'');
    const bool procliticLemmaFallback = !dict.lemma.empty() && apos >= 1 && apos <= 2 && dict.queriedWord.size() >= 4;

    const std::string hw = !dict.headword.empty() ? dict.headword : dict.queriedWord;
    const bool hwHasLatin = countScriptsUtf8(hw).latin > 0;
    const bool stripZhDict = isJaOrKo && !hwHasLatin;
    const bool stripEnDict = hwHasLatin && (langIsNonEn || (lowLang.empty() && procliticLemmaFallback));
    if (!stripZhDict && !stripEnDict && !hasExplicitAiLang) return false;

    auto shouldStrip = [&](const std::string& src, const std::string& ph, const std::string& hwLang) {
        if (hasExplicitAiLang && !hwLang.empty() && hwLang != baseLang) return true;
        if (stripZhDict && (hwLang == "zh" || isChineseHeadwordDictSource(src, ph))) return true;
        if (stripEnDict && (hwLang == "en" || toLowerAscii(trimAscii(src)).find("ecdict") != std::string::npos)) return true;
        return false;
    };

    bool strippedAny = false;
    if (!dict.dictBlocks.empty()) {
        std::vector<DictSourceBlock> kept;
        kept.reserve(dict.dictBlocks.size());
        for (auto& blk : dict.dictBlocks) {
            if (shouldStrip(blk.source, blk.phonetic, blk.headwordLang)) strippedAny = true;
            else kept.push_back(std::move(blk));
        }
        if (!kept.empty()) {
            if (!strippedAny) return false;
            dict.dictBlocks = std::move(kept);
            const auto& top = dict.dictBlocks.front();
            dict.source = top.source;
            dict.headwordLang = top.headwordLang;
            if (!top.headword.empty()) dict.headword = top.headword;
            dict.phonetic = top.phonetic;
            dict.tags = top.tags;
            dict.senses = top.senses;
            dict.enSenses = top.enSenses;
            dict.rawFallback = top.rawFallback;
            return true;
        }
    }

    if (strippedAny || shouldStrip(dict.source, dict.phonetic, dict.headwordLang)) {
        const std::string qw = !dict.queriedWord.empty() ? dict.queriedWord : hw;
        dict = DictEntry{};
        dict.headword = qw;
        dict.queriedWord = qw;
        return true;
    }
    return false;
}

bool applyAiDictionaryGaps(DictEntry& dict,
                           const AiExplainResult& ai,
                           const std::string& targetLang,
                           const std::function<DictEntry(const std::string&)>& dictLookup) {
    if (!ai.ok) return false;
    bool changed = false;

    const std::string headword = !dict.headword.empty() ? dict.headword
                               : (!dict.queriedWord.empty() ? dict.queriedWord : ai.word);
    if (dict.headword.empty() && !headword.empty()) {
        dict.headword = headword;
        if (dict.queriedWord.empty()) dict.queriedWord = headword;
    }

    const bool trMode = hasTurkishSpecificChars(headword) || hasTurkishSpecificChars(ai.lemma);
    std::string cleanLemma = sanitizeAiWord(ai.lemma);
    if (!cleanLemma.empty() &&
        (isCrossScriptInvalidLemma(headword, cleanLemma) ||
         toLowerUtf8(cleanLemma, trMode) == toLowerUtf8(headword, trMode))) {
        cleanLemma.clear();
    }

    // 1) If offline dictionary lacked real senses and AI identified a base lemma, try looking up
    //    that lemma in local offline dictionaries first (e.g. Turkish/German/French inflections in FreeDict!).
    const bool needsSensesInitially =
        (dict.senses.empty() && dict.rawFallback.empty()) || isPureInflectionStubEntry(dict);
    if (needsSensesInitially && !cleanLemma.empty() && dictLookup) {
        DictEntry base = dictLookup(cleanLemma);
        stripMismatchedChineseDictForContext(base, {}, ai.phonetic);
        if (base.found && (!base.senses.empty() || !base.rawFallback.empty())) {
            dict.found = true;
            dict.senses = std::move(base.senses);
            dict.enSenses = std::move(base.enSenses);
            dict.rawFallback = std::move(base.rawFallback);
            if (dict.tags.empty() && !base.tags.empty()) dict.tags = std::move(base.tags);
            if (dict.source.empty() && !base.source.empty()) dict.source = std::move(base.source);
            dict.lemma = base.headword.empty() ? cleanLemma : base.headword;
            dict.aiFilledSenses = false;
            changed = true;
        }
    }

    // 2) Fill missing/stub phonetic from LLM (Pinyin for Chinese, Kana+IPA for Japanese, IPA for others)
    if (isMissingOrStubPhonetic(dict.phonetic, headword) && !ai.phonetic.empty() && !isAlphanumericCodeWord(headword)) {
        std::string normPh = normalizePhoneticForWord(headword, ai.phonetic);
        if (!normPh.empty()) {
            dict.phonetic = std::move(normPh);
            dict.aiFilledPhonetic = true;
            changed = true;
        }
    }

    // 3) Fill missing lemma from LLM when inflected
    if (dict.lemma.empty() && !cleanLemma.empty()) {
        dict.lemma = cleanLemma;
        changed = true;
    }

    // 4) Fill missing lexical senses from LLM when offline dictionary still has no definitions
    if (dict.senses.empty() && dict.rawFallback.empty() && !ai.dictDef.empty()) {
        auto parsed = parseEcdictSenses(ai.dictDef, "");
        if (parsed.size() > 4) parsed.resize(4);

        bool redundant = false;
        if (parsed.size() == 1 && parsed[0].pos.empty() && !ai.contextMeaning.empty()) {
            std::string kDef = stripForDedupCompare(parsed[0].zh);
            std::string kCtx = stripForDedupCompare(ai.contextMeaning);
            if (!kDef.empty() && kDef == kCtx) redundant = true;
        }

        if (!parsed.empty() && !redundant) {
            dict.senses = std::move(parsed);
            dict.enSenses.clear(); // Ensure DictSenseBlock displays targetLang AI senses directly
            dict.aiFilledSenses = true;
            changed = true;
        }
    }

    (void)targetLang;
    return changed;
}

} // namespace hoverdict
