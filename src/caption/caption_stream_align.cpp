#include "caption/caption_stream_align.h"
#include "caption/caption_translator.h"
#include "common/utf8.h"

namespace hoverdict {

namespace {

struct LatinWordStats {
    int totalWords = 0;
    int nonAcronymWords = 0;
    int diacriticWords = 0;
};

LatinWordStats analyzeLatinWordsUtf8(const std::string& text) {
    LatinWordStats st;
    size_t i = 0;
    int len = 0;
    bool allUpper = true;
    bool hasDiacritic = false;
    auto flush = [&]() {
        if (len >= 2) {
            ++st.totalWords;
            if (hasDiacritic) ++st.diacriticWords;
            if (!allUpper || hasDiacritic || len >= 6) {
                ++st.nonAcronymWords;
            }
        }
        len = 0;
        allUpper = true;
        hasDiacritic = false;
    };
    while (i < text.size()) {
        const uint32_t cp = decodeUtf8Codepoint(text, i);
        if ((cp >= 'A' && cp <= 'Z')) {
            ++len;
        } else if (cp >= 'a' && cp <= 'z') {
            ++len;
            allUpper = false;
        } else if (cp >= 0x00C0u && cp <= 0x024Fu && isUnicodeLetterCp(cp)) {
            ++len;
            hasDiacritic = true;
            allUpper = false;
        } else {
            flush();
        }
    }
    flush();
    return st;
}

bool isKnownLatinTargetLanguageName(const std::string& low) {
    static constexpr const char* kLatinTargets[] = {
        "english", "spanish", "french", "german", "portuguese", "italian",
        "turkish", "dutch", "polish", "swedish", "vietnamese", "indonesian", "malay"
    };
    for (const char* name : kLatinTargets) {
        if (low.find(name) != std::string::npos) return true;
    }
    return isLatinLanguageCode(low);
}

bool isClosingQuoteOrBracketCp(uint32_t cp) {
    return cp == '"' || cp == '\'' || cp == ')' || cp == ']' ||
           cp == 0x201Du || cp == 0x2019u || cp == 0x00BBu ||
           cp == 0x300Du || cp == 0x300Fu || cp == 0xFF09u ||
           cp == 0x3011u || cp == 0x300Bu;
}

bool isNonSentenceDot(const std::string& s, size_t dotPos) {
    if (dotPos > 0 && dotPos + 1 < s.size() &&
        s[dotPos - 1] >= '0' && s[dotPos - 1] <= '9' &&
        s[dotPos + 1] >= '0' && s[dotPos + 1] <= '9') {
        return true;
    }
    if ((dotPos >= 1 && s[dotPos - 1] == '.') ||
        (dotPos + 1 < s.size() && s[dotPos + 1] == '.')) {
        return true;
    }
    return false;
}

} // namespace

std::string normalizeCaptionCompareKey(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const uint32_t cp = decodeUtf8Codepoint(s, i);
        if (cp >= 'A' && cp <= 'Z') {
            out.push_back(static_cast<char>(cp - 'A' + 'a'));
        } else if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) {
            out.push_back(static_cast<char>(cp));
        } else if (cp >= 0x0080u && isUnicodeLetterCp(cp)) {
            encodeUtf8Codepoint(toLowerCodepoint(cp), out);
        }
    }
    return out;
}

bool hasCaptionSpokenToken(const std::string& s) {
    return !normalizeCaptionCompareKey(s).empty();
}

std::vector<std::string> splitCaptionSentences(const std::string& text) {
    const std::string t = trimAscii(text);
    if (t.empty()) return {};
    std::vector<std::string> out;
    size_t segStart = 0;
    size_t i = 0;
    while (i < t.size()) {
        const size_t charPos = i;
        const uint32_t cp = decodeUtf8Codepoint(t, i);
        bool isSplit = false;
        size_t pieceEnd = i;
        if (cp == '\n' || cp == '\r') {
            pieceEnd = charPos;
            isSplit = true;
        } else if (cp == '.' || cp == '?' || cp == '!') {
            if (cp == '.' && isNonSentenceDot(t, charPos)) continue;
            while (i < t.size()) {
                size_t peek = i;
                const uint32_t ncp = decodeUtf8Codepoint(t, peek);
                if (ncp == '!' || ncp == '?' || isClosingQuoteOrBracketCp(ncp)) {
                    i = peek;
                } else {
                    break;
                }
            }
            pieceEnd = i;
            if (i >= t.size() || t[i] == ' ' || t[i] == '\t' || t[i] == '\n' || t[i] == '\r') {
                isSplit = true;
            } else {
                size_t peek = i;
                const uint32_t nextCp = decodeUtf8Codepoint(t, peek);
                if (isCjkIdeographCp(nextCp) || isKanaCp(nextCp) || isHangulCp(nextCp)) {
                    isSplit = true;
                }
            }
        } else if (cp == 0x3002u || cp == 0xFF1Fu || cp == 0xFF01u || cp == 0x061Fu || cp == 0x06D4u || cp == 0x0964u) {
            while (i < t.size()) {
                size_t peek = i;
                const uint32_t ncp = decodeUtf8Codepoint(t, peek);
                if (ncp == 0x3002u || ncp == 0xFF1Fu || ncp == 0xFF01u || isClosingQuoteOrBracketCp(ncp)) {
                    i = peek;
                } else {
                    break;
                }
            }
            pieceEnd = i;
            isSplit = true;
        }
        if (isSplit) {
            std::string piece = trimAscii(t.substr(segStart, pieceEnd - segStart));
            if (hasCaptionSpokenToken(piece)) out.push_back(std::move(piece));
            while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\n' || t[i] == '\r')) ++i;
            segStart = i;
        }
    }
    if (segStart < t.size()) {
        std::string tail = trimAscii(t.substr(segStart));
        if (hasCaptionSpokenToken(tail)) out.push_back(std::move(tail));
    }
    return out;
}

bool captionTextAlreadyPureTargetLang(const std::string& text, const std::string& targetLang) {
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty()) return true;

    const ScriptCounts sc = countScriptsUtf8(trimmed);
    if (sc.total() == 0) return true;

    const int otherScripts = sc.hebrew + sc.indic + sc.unspacedBrahmic + sc.otherAlpha;
    const std::string low = toLowerAscii(targetLang.empty() ? "Simplified Chinese" : targetLang);
    const LatinWordStats lat = analyzeLatinWordsUtf8(trimmed);

    const bool isZhTarget = (low.find("chinese") != std::string::npos ||
                             low.find("zh") != std::string::npos ||
                             low.find("\xE4\xB8\xAD\xE6\x96\x87") != std::string::npos);
    if (isZhTarget) {
        if (sc.cjk == 0) return false;
        if (sc.kana > 0 || sc.hangul > 0 || sc.arabic > 0 || sc.cyrillic > 0 || sc.greek > 0 || otherScripts > 0) {
            return false;
        }
        if (lat.diacriticWords > 0) return false;
        if (lat.nonAcronymWords >= 2) return false;
        if (lat.nonAcronymWords == 1 && sc.cjk < 3) return false;
        if (sc.latin >= 12 && sc.cjk < sc.latin) return false;
        return true;
    }
    if (low.find("japanese") != std::string::npos || low == "ja") {
        if (sc.kana == 0) return false;
        if (sc.hangul > 0 || sc.arabic > 0 || sc.cyrillic > 0 || sc.greek > 0 || otherScripts > 0) return false;
        return lat.diacriticWords == 0 && lat.nonAcronymWords <= 1 && (sc.cjkAll() >= sc.latin);
    }
    if (low.find("korean") != std::string::npos || low == "ko") {
        if (sc.hangul == 0) return false;
        if (sc.kana > 0 || sc.cjk > 0 || sc.arabic > 0 || sc.cyrillic > 0 || sc.greek > 0 || otherScripts > 0) return false;
        return lat.diacriticWords == 0 && lat.nonAcronymWords <= 1 && (sc.hangul >= sc.latin);
    }
    if (low.find("russian") != std::string::npos || low == "ru") {
        if (sc.cyrillic == 0) return false;
        if (sc.cjkAll() > 0 || sc.arabic > 0 || sc.greek > 0 || otherScripts > 0) return false;
        return lat.diacriticWords == 0 && lat.nonAcronymWords <= 1 && (sc.cyrillic >= sc.latin);
    }
    if (low.find("arabic") != std::string::npos || low == "ar") {
        if (sc.arabic == 0) return false;
        if (sc.cjkAll() > 0 || sc.cyrillic > 0 || sc.greek > 0 || otherScripts > 0) return false;
        return lat.diacriticWords == 0 && lat.nonAcronymWords <= 1 && (sc.arabic >= sc.latin);
    }
    return false;
}

bool captionTextCanPlausiblyBeTargetLang(const std::string& text, const std::string& targetLang) {
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty()) return true;
    const ScriptCounts sc = countScriptsUtf8(trimmed);
    if (sc.total() == 0) return true;

    const int otherScripts = sc.hebrew + sc.indic + sc.unspacedBrahmic + sc.otherAlpha;
    const std::string low = toLowerAscii(targetLang.empty() ? "Simplified Chinese" : targetLang);
    const bool isZhTarget = (low.find("chinese") != std::string::npos ||
                             low.find("zh") != std::string::npos ||
                             low.find("\xE4\xB8\xAD\xE6\x96\x87") != std::string::npos);
    if (isZhTarget) {
        if (sc.cjk == 0) return false;
        if (sc.kana > 0 || sc.hangul > 0 || sc.cyrillic > 0 || sc.arabic > 0 || sc.greek > 0 || otherScripts > 0) {
            return false;
        }
        return sc.cjk * 2 >= sc.latin;
    }
    if (low.find("japanese") != std::string::npos || low == "ja") {
        return (sc.kana > 0 || sc.cjk > 0) && sc.hangul == 0 && sc.cyrillic == 0 && sc.arabic == 0 && otherScripts == 0;
    }
    if (low.find("korean") != std::string::npos || low == "ko") {
        return sc.hangul > 0 && sc.kana == 0 && sc.cyrillic == 0 && sc.arabic == 0 && otherScripts == 0;
    }
    if (low.find("russian") != std::string::npos || low == "ru") {
        return sc.cyrillic > 0 && sc.cjkAll() == 0 && sc.arabic == 0 && otherScripts == 0;
    }
    if (low.find("arabic") != std::string::npos || low == "ar") {
        return sc.arabic > 0 && sc.cjkAll() == 0 && sc.cyrillic == 0 && otherScripts == 0;
    }
    if (low.find("greek") != std::string::npos || low == "el") {
        return sc.greek > 0 && sc.cjkAll() == 0 && sc.cyrillic == 0 && sc.arabic == 0 && otherScripts == 0;
    }
    if (isKnownLatinTargetLanguageName(low)) {
        return sc.latin > 0 && sc.cjkAll() == 0 && sc.cyrillic == 0 && sc.arabic == 0 && sc.greek == 0 && otherScripts == 0;
    }
    return otherScripts > 0 || sc.latin > 0;
}

bool isUntranslatedCaptionEcho(const std::string& originalText,
                               const std::string& candidateTrans,
                               const std::string& targetLang) {
    const std::string orig = trimAscii(originalText);
    const std::string trans = trimAscii(candidateTrans);
    if (orig.empty() || trans.empty()) return false;
    if (captionTextAlreadyPureTargetLang(orig, targetLang)) return false;

    const std::string nOrig = normalizeCaptionCompareKey(orig);
    const std::string nTrans = normalizeCaptionCompareKey(trans);
    if (nOrig.size() >= 2 && nOrig == nTrans) return true;

    const ScriptCounts oSc = countScriptsUtf8(orig);
    const ScriptCounts tSc = countScriptsUtf8(trans);
    if (tSc.total() == 0) return false;

    const int tOther = tSc.hebrew + tSc.indic + tSc.unspacedBrahmic + tSc.otherAlpha;
    const std::string low = toLowerAscii(targetLang.empty() ? "Simplified Chinese" : targetLang);
    const bool isZh = (low.find("chinese") != std::string::npos ||
                       low.find("zh") != std::string::npos ||
                       low.find("\xE4\xB8\xAD\xE6\x96\x87") != std::string::npos);
    if (isZh) {
        if (tSc.cjk == 0 &&
            (tSc.hangul > 0 || tSc.kana > 0 || tSc.cyrillic > 0 || tSc.arabic > 0 || tSc.greek > 0 || tOther > 0 ||
             (tSc.latin >= 3 && oSc.latin >= 3))) {
            return true;
        }
        if (tSc.hangul > 0 && tSc.hangul >= tSc.cjk) return true;
        if (tSc.kana > 0 && tSc.kana >= tSc.cjk) return true;
        if (tOther > 0 && tOther >= tSc.cjk) return true;
        return false;
    }
    if (low.find("japanese") != std::string::npos || low == "ja") {
        return (tSc.kana == 0 && tSc.cjk == 0) &&
               (tSc.hangul > 0 || tSc.cyrillic > 0 || tSc.arabic > 0 || tOther > 0 || (tSc.latin >= 3 && oSc.latin >= 3));
    }
    if (low.find("korean") != std::string::npos || low == "ko") {
        return tSc.hangul == 0 &&
               (tSc.cjk > 0 || tSc.kana > 0 || tSc.cyrillic > 0 || tSc.arabic > 0 || tOther > 0 || (tSc.latin >= 3 && oSc.latin >= 3));
    }
    if (low.find("russian") != std::string::npos || low == "ru") {
        return tSc.cyrillic == 0 && (tSc.cjkAll() > 0 || tSc.arabic > 0 || tOther > 0 || (tSc.latin >= 3 && oSc.latin >= 3));
    }
    if (low.find("arabic") != std::string::npos || low == "ar") {
        return tSc.arabic == 0 && (tSc.cjkAll() > 0 || tSc.cyrillic > 0 || tOther > 0 || (tSc.latin >= 3 && oSc.latin >= 3));
    }
    if (isKnownLatinTargetLanguageName(low)) {
        return tSc.latin == 0 && (tSc.cjkAll() > 0 || tSc.cyrillic > 0 || tSc.arabic > 0 || tSc.greek > 0 || tOther > 0);
    }
    return false;
}

} // namespace hoverdict
