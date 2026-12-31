#include "caption/caption_stream_align.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_translator.h"
#include "caption/realtime_caption_session.h"
#include "common/utf8.h"

#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace hoverdict {

namespace {

enum class TargetScriptFamily : uint8_t {
    HanSimplified,
    HanTraditional,
    Japanese,
    Korean,
    Cyrillic,
    Arabic,
    Greek,
    Hebrew,
    Indic,
    UnspacedBrahmic,
    Latin,
    Unknown
};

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

TargetScriptFamily resolveTargetScriptFamily(const std::string& targetLang) {
    const std::string eff = targetLang.empty() ? "Simplified Chinese" : targetLang;
    const std::string bcp = toLowerAscii(mapTargetLanguageToBcp47(eff));
    const std::string low = toLowerAscii(eff);

    if (bcp == "zh-hant" || bcp == "zh-tw" || bcp == "zh-hk" ||
        low.find("traditional") != std::string::npos || low.find("taiwan") != std::string::npos ||
        low.find("hong kong") != std::string::npos ||
        eff.find("\xE7\xB9\x81\xE4\xBD\x93") != std::string::npos ||
        eff.find("\xE7\xB9\x81\xE9\xAB\x94") != std::string::npos) {
        return TargetScriptFamily::HanTraditional;
    }
    if (bcp.rfind("zh", 0) == 0 || bcp == "yue" ||
        low.find("chinese") != std::string::npos || low.find("zh") != std::string::npos ||
        eff.find("\xE4\xB8\xAD\xE6\x96\x87") != std::string::npos) {
        return TargetScriptFamily::HanSimplified;
    }
    if (bcp.rfind("ja", 0) == 0 || low.find("japanese") != std::string::npos) return TargetScriptFamily::Japanese;
    if (bcp.rfind("ko", 0) == 0 || low.find("korean") != std::string::npos) return TargetScriptFamily::Korean;
    if (bcp.rfind("ru", 0) == 0 || bcp.rfind("uk", 0) == 0 || bcp.rfind("bg", 0) == 0 ||
        bcp.rfind("sr", 0) == 0 || bcp.rfind("be", 0) == 0 || bcp.rfind("kk", 0) == 0 ||
        low.find("russian") != std::string::npos || low.find("ukrainian") != std::string::npos) {
        return TargetScriptFamily::Cyrillic;
    }
    if (bcp.rfind("ar", 0) == 0 || bcp.rfind("fa", 0) == 0 || bcp.rfind("ur", 0) == 0 ||
        low.find("arabic") != std::string::npos || low.find("persian") != std::string::npos ||
        low.find("urdu") != std::string::npos) {
        return TargetScriptFamily::Arabic;
    }
    if (bcp.rfind("el", 0) == 0 || low.find("greek") != std::string::npos) return TargetScriptFamily::Greek;
    if (bcp.rfind("he", 0) == 0 || bcp.rfind("iw", 0) == 0 || low.find("hebrew") != std::string::npos) {
        return TargetScriptFamily::Hebrew;
    }
    if (bcp.rfind("th", 0) == 0 || bcp.rfind("lo", 0) == 0 || bcp.rfind("km", 0) == 0 ||
        bcp.rfind("my", 0) == 0 || bcp.rfind("bo", 0) == 0 ||
        low.find("thai") != std::string::npos) {
        return TargetScriptFamily::UnspacedBrahmic;
    }
    if (bcp.rfind("hi", 0) == 0 || bcp.rfind("bn", 0) == 0 || bcp.rfind("ta", 0) == 0 ||
        bcp.rfind("te", 0) == 0 || bcp.rfind("mr", 0) == 0 ||
        low.find("hindi") != std::string::npos) {
        return TargetScriptFamily::Indic;
    }
    if (isKnownLatinTargetLanguageName(low) || (!bcp.empty() && isLatinLanguageCode(bcp))) {
        return TargetScriptFamily::Latin;
    }
    return TargetScriptFamily::Unknown;
}

struct LatinTokenStats {
    int totalWords = 0;
    int techTokens = 0;
    int lowercaseWords = 0;
    int diacriticWords = 0;
    bool hasInvPunct = false;
    bool hasEnye = false;
    bool hasEszett = false;
    bool hasTurkishGlyph = false;
};

LatinTokenStats analyzeLatinTokensUtf8(const std::string& text) {
    LatinTokenStats st;
    size_t i = 0;
    int letterLen = 0, digitLen = 0, upperCount = 0;
    bool firstIsUpper = false, hasInteriorUpper = false;
    bool hasDiacritic = false, hasTechConnector = false;

    auto flush = [&]() {
        if (letterLen >= 1) {
            ++st.totalWords;
            if (hasDiacritic) ++st.diacriticWords;
            const bool allUpper = (upperCount == letterLen && letterLen >= 2);
            const bool isTech = !hasDiacritic && (
                hasTechConnector ||
                digitLen >= 1 ||
                allUpper ||
                hasInteriorUpper);
            if (isTech) {
                ++st.techTokens;
            } else if (upperCount == 0 && !firstIsUpper) {
                ++st.lowercaseWords;
            }
        }
        letterLen = digitLen = upperCount = 0;
        firstIsUpper = hasInteriorUpper = hasDiacritic = hasTechConnector = false;
    };

    while (i < text.size()) {
        const uint32_t cp = decodeUtf8Codepoint(text, i);
        if (cp == 0x00BFu || cp == 0x00A1u) st.hasInvPunct = true;
        else if (cp == 0x00F1u || cp == 0x00D1u) st.hasEnye = true;
        else if (cp == 0x00DFu || cp == 0x1E9Eu) st.hasEszett = true;
        else if (isTurkishSpecialCp(cp)) st.hasTurkishGlyph = true;

        if (cp >= 'A' && cp <= 'Z') {
            if (letterLen == 0) firstIsUpper = true;
            else if (upperCount < letterLen) hasInteriorUpper = true;
            ++letterLen;
            ++upperCount;
        } else if (cp >= 'a' && cp <= 'z') {
            ++letterLen;
        } else if (cp >= '0' && cp <= '9') {
            ++digitLen;
        } else if (isLatinExtendedLetterCp(cp)) {
            ++letterLen;
            hasDiacritic = true;
        } else if ((cp == '.' || cp == '_' || cp == '/' || cp == '+') &&
                   (letterLen + digitLen) > 0 && i < text.size() &&
                   ((text[i] >= 'A' && text[i] <= 'Z') || (text[i] >= 'a' && text[i] <= 'z') ||
                    (text[i] >= '0' && text[i] <= '9') || text[i] == '+')) {
            hasTechConnector = true;
        } else if ((cp == '\'' || cp == 0x2019u) && letterLen > 0 && i < text.size() &&
                   ((text[i] >= 'A' && text[i] <= 'Z') || (text[i] >= 'a' && text[i] <= 'z'))) {
            // Keep contractions like "let's" / "don't" as a single plain word token.
        } else {
            flush();
        }
    }
    flush();
    return st;
}

bool hasIncompatibleLatinOrthography(const std::string& lowTarget, const LatinTokenStats& lat) {
    if (lowTarget.find("english") != std::string::npos || lowTarget == "en" || lowTarget.rfind("en-", 0) == 0) {
        return lat.hasInvPunct || lat.hasEnye || lat.hasEszett || lat.hasTurkishGlyph || lat.diacriticWords >= 2;
    }
    if (lowTarget.find("spanish") != std::string::npos || lowTarget == "es" || lowTarget.rfind("es-", 0) == 0) {
        return lat.hasEszett || lat.hasTurkishGlyph;
    }
    if (lowTarget.find("german") != std::string::npos || lowTarget == "de" || lowTarget.rfind("de-", 0) == 0) {
        return lat.hasInvPunct || lat.hasEnye || lat.hasTurkishGlyph;
    }
    if (lowTarget.find("turkish") != std::string::npos || lowTarget == "tr" || lowTarget.rfind("tr-", 0) == 0) {
        return lat.hasInvPunct || lat.hasEnye || lat.hasEszett;
    }
    if (lowTarget.find("french") != std::string::npos || lowTarget == "fr" ||
        lowTarget.find("portuguese") != std::string::npos || lowTarget == "pt" ||
        lowTarget.find("italian") != std::string::npos || lowTarget == "it") {
        return lat.hasInvPunct || lat.hasEszett || lat.hasTurkishGlyph;
    }
    return false;
}

bool hasNonRussianCyrillicUtf8(const std::string& text) {
    for (size_t i = 0; i < text.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(text, i);
        if (cp == 0x0404u || cp == 0x0406u || cp == 0x0407u || cp == 0x040Eu || cp == 0x0454u ||
            cp == 0x0456u || cp == 0x0457u || cp == 0x045Eu || cp == 0x0490u || cp == 0x0491u) return true;
    }
    return false;
}

bool hasNonArabicPersianUrduUtf8(const std::string& text) {
    for (size_t i = 0; i < text.size(); ) {
        switch (decodeUtf8Codepoint(text, i)) {
            case 0x0679u: case 0x067Eu: case 0x0686u: case 0x0688u: case 0x0691u: case 0x0698u:
            case 0x06A9u: case 0x06AFu: case 0x06BAu: case 0x06C1u: case 0x06CCu: case 0x06D2u: return true;
            default: break;
        }
    }
    return false;
}

int targetScriptCountForFamily(TargetScriptFamily fam, const ScriptCounts& sc, bool requireJapaneseKana) {
    switch (fam) {
        case TargetScriptFamily::HanSimplified:
        case TargetScriptFamily::HanTraditional: return sc.cjk;
        case TargetScriptFamily::Japanese:       return (requireJapaneseKana && sc.kana == 0) ? 0 : (sc.cjk + sc.kana);
        case TargetScriptFamily::Korean:         return sc.hangul;
        case TargetScriptFamily::Cyrillic:       return sc.cyrillic;
        case TargetScriptFamily::Arabic:         return sc.arabic;
        case TargetScriptFamily::Greek:          return sc.greek;
        case TargetScriptFamily::Hebrew:         return sc.hebrew;
        case TargetScriptFamily::Indic:          return sc.indic;
        case TargetScriptFamily::UnspacedBrahmic:return sc.unspacedBrahmic;
        case TargetScriptFamily::Latin:          return sc.latin;
        case TargetScriptFamily::Unknown:
        default:                                 return 0;
    }
}

bool hasForeignNonLatinScriptForFamily(TargetScriptFamily fam, const ScriptCounts& sc) {
    const int totalNonLatin = sc.total() - sc.latin;
    switch (fam) {
        case TargetScriptFamily::HanSimplified:
        case TargetScriptFamily::HanTraditional: return totalNonLatin != sc.cjk;
        case TargetScriptFamily::Japanese:       return totalNonLatin != (sc.cjk + sc.kana);
        case TargetScriptFamily::Korean:         return totalNonLatin != sc.hangul;
        case TargetScriptFamily::Cyrillic:       return totalNonLatin != sc.cyrillic;
        case TargetScriptFamily::Arabic:         return totalNonLatin != sc.arabic;
        case TargetScriptFamily::Greek:          return totalNonLatin != sc.greek;
        case TargetScriptFamily::Hebrew:         return totalNonLatin != sc.hebrew;
        case TargetScriptFamily::Indic:          return totalNonLatin != sc.indic;
        case TargetScriptFamily::UnspacedBrahmic:return totalNonLatin != sc.unspacedBrahmic;
        case TargetScriptFamily::Latin:          return totalNonLatin > 0;
        case TargetScriptFamily::Unknown:
        default:                                 return false;
    }
}

// Structural orthography check for Latin tokens embedded inside a non-Latin target utterance:
// proper nouns ("Windows Vista", "Visual Studio Code") and technical identifiers ("imageres.dll", "5950X")
// have zero lowercase prose words and zero non-ASCII Latin diacritics, whereas code-switched foreign
// clauses ("let's move on", "is a broken state") introduce multi-word lowercase prose.
bool isEmbeddedLatinCompatible(const LatinTokenStats& lat, int latinChars, int nativeChars) {
    if (latinChars == 0) return true;
    return nativeChars >= 1 && lat.diacriticWords == 0 && !lat.hasInvPunct && lat.lowercaseWords < 2;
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
    return (dotPos >= 1 && s[dotPos - 1] == '.') ||
           (dotPos + 1 < s.size() && s[dotPos + 1] == '.');
}

bool isShortBrandOrProperToken(const std::string& s) {
    int totalWords = 0, alphaWords = 0;
    bool hasUpperOrDigit = false;
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c0 = static_cast<unsigned char>(s[i]);
        if (c0 >= 0x80u) return false;
        if (c0 == ' ' || c0 == '\t') { ++i; continue; }
        ++totalWords;
        bool wordHasAlpha = false;
        while (i < s.size()) {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            if (c >= 0x80u) return false;
            if (c == ' ' || c == '\t') break;
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) wordHasAlpha = true;
            if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) hasUpperOrDigit = true;
            ++i;
        }
        if (wordHasAlpha) ++alphaWords;
    }
    return alphaWords <= 1 && totalWords >= 1 && totalWords <= 2 && hasUpperOrDigit && s.size() <= 20u;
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

bool isUnspacedCjkUtf8(const std::string& s) {
    const ScriptCounts sc = countScriptsUtf8(s);
    const int unspaced = sc.cjk + sc.kana;
    if (unspaced == 0) return false;
    const int spaced = sc.total() - unspaced;
    return unspaced * 2 >= spaced;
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

    const TargetScriptFamily fam = resolveTargetScriptFamily(targetLang);
    // Never declare an untagged Latin-script or Traditional-Han sentence already pure target language
    // without ASR BCP-47 confirmation or Stage-2 S/[SAME] confirmation.
    if (fam == TargetScriptFamily::Latin || fam == TargetScriptFamily::HanTraditional ||
        fam == TargetScriptFamily::Unknown) {
        return false;
    }
    if (hasForeignNonLatinScriptForFamily(fam, sc)) return false;

    const std::string low = toLowerAscii(targetLang.empty() ? "Simplified Chinese" : targetLang);
    if (fam == TargetScriptFamily::Cyrillic &&
        (low.find("russian") != std::string::npos || low == "ru") &&
        hasNonRussianCyrillicUtf8(trimmed)) {
        return false;
    }
    if (fam == TargetScriptFamily::Arabic &&
        (low.find("arabic") != std::string::npos || low == "ar") &&
        hasNonArabicPersianUrduUtf8(trimmed)) {
        return false;
    }

    const int nativeCount = targetScriptCountForFamily(fam, sc, /*requireJapaneseKana=*/true);
    if (nativeCount == 0) return false;
    if (sc.latin == 0) return true;

    const LatinTokenStats lat = analyzeLatinTokensUtf8(trimmed);
    return isEmbeddedLatinCompatible(lat, sc.latin, nativeCount);
}

bool captionTextCanPlausiblyBeTargetLang(const std::string& text, const std::string& targetLang) {
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty()) return true;
    const ScriptCounts sc = countScriptsUtf8(trimmed);
    if (sc.total() == 0) return true;

    const TargetScriptFamily fam = resolveTargetScriptFamily(targetLang);
    if (fam == TargetScriptFamily::Unknown) {
        return (sc.hebrew + sc.indic + sc.unspacedBrahmic + sc.otherAlpha + sc.latin) > 0;
    }
    if (hasForeignNonLatinScriptForFamily(fam, sc)) return false;
    const int nativeCount = targetScriptCountForFamily(fam, sc, /*requireJapaneseKana=*/false);
    if (nativeCount == 0) return false;
    if (fam == TargetScriptFamily::Latin || sc.latin == 0) return true;

    const LatinTokenStats lat = analyzeLatinTokensUtf8(trimmed);
    return isEmbeddedLatinCompatible(lat, sc.latin, nativeCount);
}

bool isUntranslatedCaptionEcho(const std::string& originalText,
                               const std::string& candidateTrans,
                               const std::string& targetLang) {
    const std::string orig = trimAscii(originalText);
    const std::string trans = trimAscii(candidateTrans);
    if (orig.empty() || trans.empty()) return false;
    if (captionTextAlreadyPureTargetLang(orig, targetLang)) return false;
    if (isShortBrandOrProperToken(orig) && isShortBrandOrProperToken(trans)) return false;

    const std::string nOrig = normalizeCaptionCompareKey(orig);
    const std::string nTrans = normalizeCaptionCompareKey(trans);
    if (nOrig.size() >= 2 && nOrig == nTrans) return true;

    const ScriptCounts oSc = countScriptsUtf8(orig);
    const ScriptCounts tSc = countScriptsUtf8(trans);
    if (tSc.total() == 0) return false;

    const TargetScriptFamily fam = resolveTargetScriptFamily(targetLang);
    if (fam == TargetScriptFamily::Unknown) return false;

    if (fam == TargetScriptFamily::Latin) {
        return tSc.latin == 0 && tSc.total() > 0;
    }

    const int tNative = targetScriptCountForFamily(fam, tSc, /*requireJapaneseKana=*/false);
    const int tForeignNonLatin = tSc.total() - tSc.latin - tNative;
    if (tNative == 0 && (tForeignNonLatin > 0 || (tSc.latin >= 3 && oSc.latin >= 3))) {
        return true;
    }
    if (fam == TargetScriptFamily::HanSimplified || fam == TargetScriptFamily::HanTraditional) {
        if ((tSc.hangul > 0 && oSc.hangul > 0) || (tSc.kana > 0 && oSc.kana > 0)) return true;
        if (tSc.hangul > 0 && tSc.hangul >= tSc.cjk) return true;
        if (tSc.kana > 0 && tSc.kana >= tSc.cjk) return true;
        const int tOther = tSc.hebrew + tSc.indic + tSc.unspacedBrahmic + tSc.otherAlpha;
        if (tOther > 0 && tOther >= tSc.cjk) return true;
    }
    return false;
}

bool captionVerifiedApiSameLanguage(const std::string& inLang,
                                    const std::string& targetLanguage,
                                    const std::string& text) {
    const std::string trimmed = trimAscii(text);
    if (inLang.empty() || trimmed.empty()) return false;
    const std::string effTarget = targetLanguage.empty() ? "Simplified Chinese" : targetLanguage;
    const std::string targetBcp = mapTargetLanguageToBcp47(effTarget);
    if (!bcp47MatchesTargetLanguage(inLang, targetBcp.empty() ? effTarget : targetBcp)) return false;
    if (!captionTextCanPlausiblyBeTargetLang(trimmed, effTarget)) return false;

    const TargetScriptFamily fam = resolveTargetScriptFamily(effTarget);
    const std::string low = toLowerAscii(effTarget);
    const LatinTokenStats lat = analyzeLatinTokensUtf8(trimmed);
    if (fam == TargetScriptFamily::Latin) {
        return !hasIncompatibleLatinOrthography(low, lat);
    }
    const ScriptCounts sc = countScriptsUtf8(trimmed);
    const int nativeCount = targetScriptCountForFamily(fam, sc, /*requireJapaneseKana=*/false);
    return isEmbeddedLatinCompatible(lat, sc.latin, nativeCount);
}

bool captionTextCanBeUnmarkedSameLanguage(const std::string& text, const std::string& targetLanguage) {
    const std::string trimmed = trimAscii(text);
    const std::string effTarget = targetLanguage.empty() ? "Simplified Chinese" : targetLanguage;
    if (!captionTextCanPlausiblyBeTargetLang(trimmed, effTarget)) return false;
    if (resolveTargetScriptFamily(effTarget) == TargetScriptFamily::Latin) {
        return !hasIncompatibleLatinOrthography(toLowerAscii(effTarget), analyzeLatinTokensUtf8(trimmed));
    }
    return true;
}

bool evaluateCaptionTurnSameLanguage(const std::string& detectedLanguageCode,
                                     const std::string& targetLanguage,
                                     const std::string& text,
                                     bool isFinal,
                                     bool& ioStreamSameLang) {
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty() || !hasCaptionSpokenToken(trimmed)) return ioStreamSameLang;

    const std::string effTarget = targetLanguage.empty() ? "Simplified Chinese" : targetLanguage;
    const std::string targetBcp = mapTargetLanguageToBcp47(effTarget);
    const std::string matchCode = targetBcp.empty() ? effTarget : targetBcp;

    const TargetScriptFamily fam = resolveTargetScriptFamily(effTarget);
    const ScriptCounts sc = countScriptsUtf8(trimmed);
    const LatinTokenStats lat = analyzeLatinTokensUtf8(trimmed);

    // Pure shared CJK ideographs without Kana ("期待", "警戒") share identical codepoints across
    // Chinese and Japanese; inside an already-confirmed Chinese/Japanese stream, an auto-detected
    // zh<->ja tag alone cannot disambiguate them unless Kana or another script is present.
    const bool sharedPureCjkTagAmbiguous =
        ioStreamSameLang && sc.cjk > 0 && sc.total() == sc.cjk &&
        (((fam == TargetScriptFamily::HanSimplified || fam == TargetScriptFamily::HanTraditional) &&
          bcp47MatchesTargetLanguage(detectedLanguageCode, "ja")) ||
         (fam == TargetScriptFamily::Japanese && bcp47MatchesTargetLanguage(detectedLanguageCode, "zh")));

    // 1. Explicit foreign ASR BCP-47 tag breaks same-language mode immediately.
    if (!detectedLanguageCode.empty() && !bcp47MatchesTargetLanguage(detectedLanguageCode, matchCode) &&
        !sharedPureCjkTagAmbiguous) {
        ioStreamSameLang = false;
        return false;
    }

    // 2. Incompatible script presence breaks same-language mode immediately, except a 1-token
    //    technical identifier/acronym onset ("5950X", "XP", "imageres.dll") inside an active non-Latin stream.
    if (!captionTextCanPlausiblyBeTargetLang(trimmed, effTarget)) {
        if (ioStreamSameLang && !isFinal && fam != TargetScriptFamily::Latin &&
            sc.latin > 0 && sc.total() == sc.latin &&
            lat.totalWords == 1 && lat.techTokens == 1 && lat.diacriticWords == 0) {
            return true;
        }
        ioStreamSameLang = false;
        return false;
    }

    // 3. Authoritative BCP-47 + script match OR unambiguous non-Latin target script purity confirms immediately.
    if (captionVerifiedApiSameLanguage(detectedLanguageCode, effTarget, trimmed) ||
        captionTextAlreadyPureTargetLang(trimmed, effTarget)) {
        ioStreamSameLang = true;
        return true;
    }

    // 4. Sticky confirmed stream across tagless same-script updates until foreign tag/script/orthography arrives.
    if (!ioStreamSameLang) return false;

    if (fam == TargetScriptFamily::Latin) {
        if (!detectedLanguageCode.empty() && !hasIncompatibleLatinOrthography(toLowerAscii(effTarget), lat)) {
            return true;
        }
        ioStreamSameLang = false;
        return false;
    }

    if (fam == TargetScriptFamily::Japanese && sc.kana == 0) {
        if (!isFinal && sc.cjk > 0 && sc.cjk <= 6 && lat.lowercaseWords == 0 && lat.diacriticWords == 0) {
            return true;
        }
        ioStreamSameLang = false;
        return false;
    }
    const int nativeCount = targetScriptCountForFamily(fam, sc, /*requireJapaneseKana=*/false);
    if (nativeCount > 0 && isEmbeddedLatinCompatible(lat, sc.latin, nativeCount)) {
        return true;
    }

    ioStreamSameLang = false;
    return false;
}

namespace {

std::vector<uint32_t> decodeNormCodepoints(const std::string& normUtf8) {
    std::vector<uint32_t> cps;
    cps.reserve(normUtf8.size());
    for (size_t i = 0; i < normUtf8.size(); ) cps.push_back(decodeUtf8Codepoint(normUtf8, i));
    return cps;
}

uint64_t packCpNgram(const std::vector<uint32_t>& cps, size_t start, size_t n) {
    uint64_t h = 0;
    for (size_t k = 0; k < n; ++k) h = (h << 21) | (cps[start + k] & 0x1FFFFFu);
    return h;
}

} // namespace

bool doesLineCoverPrevPrefix(const std::string& prevOrig, const std::string& candidateLine) {
    const std::string normPrev = normalizeCaptionCompareKey(prevOrig);
    const std::string normCand = normalizeCaptionCompareKey(candidateLine);
    if (normPrev.empty() || normCand.empty()) return false;
    const auto prevCps = decodeNormCodepoints(normPrev);
    const auto candCps = decodeNormCodepoints(normCand);
    const size_t gramN = (prevCps.size() >= 6u) ? 3u : ((prevCps.size() >= 2u) ? 2u : 1u);
    if (candCps.size() < gramN) return normCand == normPrev;

    const size_t winEnd = std::min(candCps.size(), prevCps.size() + 24u);
    std::unordered_set<uint64_t> candGrams;
    candGrams.reserve(winEnd);
    for (size_t i = 0; i + gramN <= winEnd; ++i) candGrams.insert(packCpNgram(candCps, i, gramN));

    const size_t total = prevCps.size() - gramN + 1u;
    size_t matched = 0;
    for (size_t i = 0; i < total; ++i) {
        if (candGrams.find(packCpNgram(prevCps, i, gramN)) != candGrams.end()) ++matched;
    }
    return matched * 10u >= total * 5u;
}

bool areCommittedLinesGroundedInSource(const std::string& sourceText,
                                       const std::vector<CaptionCommittedLine>& lines) {
    if (lines.empty()) return false;
    const std::string srcNorm = normalizeCaptionCompareKey(sourceText);
    const auto srcCps = decodeNormCodepoints(srcNorm);
    if (srcCps.empty()) return false;

    const size_t gramN = (srcCps.size() >= 6u) ? 3u : ((srcCps.size() >= 2u) ? 2u : 1u);
    std::unordered_map<uint64_t, size_t> firstPos;
    std::unordered_map<uint64_t, size_t> lastPos;
    firstPos.reserve(srcCps.size());
    lastPos.reserve(srcCps.size());
    for (size_t i = 0; i + gramN <= srcCps.size(); ++i) {
        const uint64_t g = packCpNgram(srcCps, i, gramN);
        firstPos.emplace(g, i);
        lastPos[g] = i;
    }

    const size_t maxAllowedCps = srcCps.size() + std::max<size_t>(12u, srcCps.size() / 10u);
    size_t totalLineCps = 0;
    size_t minForwardCp = 0;
    bool checkedFirst = false;
    for (const auto& line : lines) {
        const std::string ln = normalizeCaptionCompareKey(line.orig);
        if (ln.empty()) continue;
        const auto lnCps = decodeNormCodepoints(ln);
        totalLineCps += lnCps.size();
        if (totalLineCps > maxAllowedCps) return false;

        size_t firstAnchorPos = std::string::npos;
        if (lnCps.size() < gramN) {
            const size_t bytePos = srcNorm.find(ln);
            if (bytePos == std::string::npos) return false;
            firstAnchorPos = countUtf8Codepoints(srcNorm.substr(0, bytePos));
            const size_t lastBytePos = srcNorm.rfind(ln);
            const size_t lastAnchorCp = countUtf8Codepoints(srcNorm.substr(0, lastBytePos));
            if (lastAnchorCp + 4u < minForwardCp) return false;
        } else {
            const size_t total = lnCps.size() - gramN + 1u;
            size_t matched = 0, forwardMatched = 0;
            for (size_t i = 0; i < total; ++i) {
                const uint64_t g = packCpNgram(lnCps, i, gramN);
                auto it = firstPos.find(g);
                if (it != firstPos.end()) {
                    ++matched;
                    if (firstAnchorPos == std::string::npos && i < 16u) firstAnchorPos = it->second;
                    if (lastPos[g] + 4u >= minForwardCp) ++forwardMatched;
                }
            }
            if (matched * 10u < total * 5u || forwardMatched * 10u < total * 4u) return false;
        }
        if (!checkedFirst) {
            if (firstAnchorPos == std::string::npos ||
                firstAnchorPos > std::max<size_t>(32u, srcCps.size() / 4u)) {
                return false;
            }
            checkedFirst = true;
        }
        minForwardCp = std::min(srcCps.size(), minForwardCp + (lnCps.size() * 2u) / 3u);
    }
    return totalLineCps > 0 && totalLineCps <= maxAllowedCps;
}

size_t countConfirmedLeadingLines(const std::string& prevUncommitted,
                                  const std::vector<CaptionCommittedLine>& lines,
                                  const std::string& currentTailAfterAll) {
    if (lines.empty()) return 0;
    const std::string prevNorm = normalizeCaptionCompareKey(prevUncommitted);
    const auto prevCps = decodeNormCodepoints(prevNorm);
    if (prevCps.empty()) return 0;

    size_t searchCp = 0;
    size_t confirmed = 0;
    for (size_t k = 0; k < lines.size(); ++k) {
        const std::string lnNorm = normalizeCaptionCompareKey(lines[k].orig);
        const auto lnCps = decodeNormCodepoints(lnNorm);
        if (lnCps.empty()) { ++confirmed; continue; }

        const size_t gramN = (lnCps.size() >= 12u) ? 3u : 2u;
        if (lnCps.size() < gramN) {
            size_t foundCp = std::string::npos;
            for (size_t p = searchCp; p < prevCps.size(); ++p) {
                if (prevCps[p] == lnCps[0]) { foundCp = p; break; }
            }
            if (foundCp == std::string::npos) break;
            searchCp = foundCp + 1u;
            ++confirmed;
            continue;
        }

        size_t headCp = std::string::npos;
        const size_t maxHeadOffset = std::min<size_t>(10u, lnCps.size() - gramN);
        for (size_t off = 0; off <= maxHeadOffset && headCp == std::string::npos; ++off) {
            const uint64_t g = packCpNgram(lnCps, off, gramN);
            for (size_t p = searchCp; p + gramN <= prevCps.size(); ++p) {
                if (packCpNgram(prevCps, p, gramN) == g) {
                    headCp = (p >= off) ? (p - off) : 0u;
                    break;
                }
            }
        }
        if (headCp == std::string::npos) break;

        const size_t winEnd = std::min(prevCps.size(), headCp + lnCps.size() + 14u);
        if (winEnd < headCp + gramN) break;
        std::unordered_map<uint64_t, size_t> winLastEnd;
        winLastEnd.reserve(winEnd - headCp);
        for (size_t p = headCp; p + gramN <= winEnd; ++p) {
            winLastEnd[packCpNgram(prevCps, p, gramN)] = p + gramN;
        }
        const size_t totalGrams = lnCps.size() - gramN + 1u;
        size_t bodyHits = 0;
        for (size_t i = 0; i < totalGrams; ++i) {
            if (winLastEnd.find(packCpNgram(lnCps, i, gramN)) != winLastEnd.end()) ++bodyHits;
        }
        if (bodyHits * 100u < totalGrams * 55u) break;

        bool tailConfirmed = false;
        size_t confirmedEndCp = headCp + lnCps.size();
        const size_t endSlack = std::max<size_t>(4u, lnCps.size() / 4u);
        const size_t minExpectedEnd = headCp + ((lnCps.size() > endSlack) ? (lnCps.size() - endSlack) : lnCps.size());
        const size_t tailGramStart = (totalGrams > 3u) ? (totalGrams - 3u) : 0u;
        for (size_t i = totalGrams; i > tailGramStart; --i) {
            auto it = winLastEnd.find(packCpNgram(lnCps, i - 1u, gramN));
            if (it != winLastEnd.end() && it->second >= minExpectedEnd) {
                tailConfirmed = true;
                confirmedEndCp = it->second;
                break;
            }
        }
        if (!tailConfirmed) {
            const std::string& nextOrig = (k + 1u < lines.size()) ? lines[k + 1u].orig : currentTailAfterAll;
            const auto nextCps = decodeNormCodepoints(normalizeCaptionCompareKey(nextOrig));
            if (nextCps.size() >= 6u) {
                const uint64_t nextHeadGram = packCpNgram(nextCps, 0, 3u);
                const size_t afterStart = headCp + (lnCps.size() * 3u) / 4u;
                const size_t afterLim = std::min(prevCps.size(), headCp + lnCps.size() + 14u);
                for (size_t p = afterStart; p + 3u <= afterLim; ++p) {
                    if (packCpNgram(prevCps, p, 3u) == nextHeadGram) {
                        tailConfirmed = true;
                        confirmedEndCp = p;
                        break;
                    }
                }
            }
        }
        if (!tailConfirmed) break;

        searchCp = std::min(prevCps.size(), confirmedEndCp);
        ++confirmed;
    }
    return confirmed;
}

} // namespace hoverdict
