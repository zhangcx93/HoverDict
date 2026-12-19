#include "audio/tts_lang.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstring>
#include <initializer_list>

namespace hoverdict {

namespace {

bool containsAnyUtf8(const std::string& s, std::initializer_list<const char*> needles) {
    for (const char* n : needles) {
        if (s.find(n) != std::string::npos) return true;
    }
    return false;
}

bool hasThaiCp(const std::string& s) {
    for (size_t pos = 0; pos < s.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (cp >= 0x0E00u && cp <= 0x0E7Fu) return true;
    }
    return false;
}

bool hasDevanagariCp(const std::string& s) {
    for (size_t pos = 0; pos < s.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (cp >= 0x0900u && cp <= 0x097Fu) return true;
    }
    return false;
}

bool hasUkrainianSpecificCp(const std::string& s) {
    for (size_t pos = 0; pos < s.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (cp == 0x0404u || cp == 0x0454u || // Є є
            cp == 0x0406u || cp == 0x0456u || // І і
            cp == 0x0407u || cp == 0x0457u || // Ї ї
            cp == 0x0490u || cp == 0x0491u) { // Ґ ґ
            return true;
        }
    }
    return false;
}

bool hasVietnameseSpecificCp(const std::string& s) {
    for (size_t pos = 0; pos < s.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (cp == 0x0110u || cp == 0x0111u || // Đ đ
            cp == 0x01A0u || cp == 0x01A1u || // Ơ ơ
            cp == 0x01AFu || cp == 0x01B0u || // Ư ư
            (cp >= 0x1EA0u && cp <= 0x1EF9u)) {
            return true;
        }
    }
    return false;
}

bool hasTraditionalDistinctHanzi(const std::string& s) {
    for (size_t pos = 0; pos < s.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (cp >= 0x3400u && cp <= 0x9FFFu && platform::toSimplifiedChineseCodepoint(cp) != cp) {
            return true;
        }
    }
    return false;
}

int countLatinStopwordHits(const std::string& lowText, std::initializer_list<const char*> words) {
    int hits = 0;
    size_t i = 0;
    while (i < lowText.size()) {
        while (i < lowText.size()) {
            size_t p = i;
            uint32_t cp = decodeUtf8Codepoint(lowText, p);
            if (isLatinLetterCp(cp)) break;
            i = p;
        }
        if (i >= lowText.size()) break;
        const size_t start = i;
        while (i < lowText.size()) {
            size_t p = i;
            uint32_t cp = decodeUtf8Codepoint(lowText, p);
            if (!isLatinLetterCp(cp) && cp != '\'') break;
            i = p;
        }
        const std::string tok = lowText.substr(start, i - start);
        for (const char* w : words) {
            if (tok == w) { ++hits; break; }
        }
    }
    return hits;
}

bool isLatinScriptLanguage(const std::string& shortLang) {
    return shortLang == "en" || shortLang == "fr" || shortLang == "de" || shortLang == "es" ||
           shortLang == "it" || shortLang == "pt" || shortLang == "tr" || shortLang == "nl" ||
           shortLang == "pl" || shortLang == "sv" || shortLang == "da" || shortLang == "fi" ||
           shortLang == "vi" || shortLang == "id" || shortLang == "cs" || shortLang == "ro" ||
           shortLang == "hu";
}

bool isScriptCompatibleWithLanguage(const std::string& text, const std::string& shortLang) {
    const ScriptCounts sc = countScriptsUtf8(text);
    if (sc.total() == 0) return true;
    if (isLatinScriptLanguage(shortLang)) {
        return sc.latin > 0 && sc.latin * 2 >= sc.total();
    }
    if (shortLang == "ja") {
        // Pure-Kanji Japanese words ("警戒", "一見", "素朴") have sc.cjk > 0 and sc.kana == 0 -> compatible!
        // Pure-ASCII embedded tokens ("Python") have sc.cjk + sc.kana == 0 -> incompatible (speak in English).
        return (sc.kana + sc.cjk) > 0 && sc.hangul == 0;
    }
    if (shortLang == "zh-CN" || shortLang == "zh-TW") {
        return sc.cjk > 0 && sc.kana == 0 && sc.hangul == 0;
    }
    if (shortLang == "ko") {
        return (sc.hangul + sc.cjk) > 0 && sc.kana == 0;
    }
    if (shortLang == "ru" || shortLang == "uk" || shortLang == "bg" || shortLang == "sr") {
        return sc.cyrillic > 0;
    }
    if (shortLang == "ar") return sc.arabic > 0;
    if (shortLang == "he") return sc.hebrew > 0;
    if (shortLang == "el") return sc.greek > 0;
    if (shortLang == "th") return hasThaiCp(text) || sc.unspacedBrahmic > 0;
    if (shortLang == "hi") return hasDevanagariCp(text) || sc.indic > 0;
    return true;
}

TtsLanguageInfo makeLanguageInfo(const std::string& shortLang, const std::string& accent) {
    const bool isUk = (toLowerAscii(trimAscii(accent)) == "uk");
    if (shortLang == "ja")    return { "ja",    "ja", "ja-JP", "ja", "Japanese" };
    if (shortLang == "ko")    return { "ko",    "ko", "ko-KR", "ko", "Korean" };
    if (shortLang == "zh-TW") return { "zh-TW", "zh", "zh-TW", "zh", "Traditional Mandarin Chinese" };
    if (shortLang == "zh-CN") return { "zh-CN", "zh", "zh-CN", "zh", "Mandarin Chinese" };
    if (shortLang == "fr")    return { "fr",    "fr", "fr-FR", "fr", "French" };
    if (shortLang == "de")    return { "de",    "de", "de-DE", "de", "German" };
    if (shortLang == "es")    return { "es",    "es", "es-ES", "es", "Spanish" };
    if (shortLang == "it")    return { "it",    "it", "it-IT", "it", "Italian" };
    if (shortLang == "pt")    return { "pt",    "pt", "pt-BR", "pt", "Portuguese" };
    if (shortLang == "ru")    return { "ru",    "ru", "ru-RU", "",   "Russian" };
    if (shortLang == "uk")    return { "uk",    "uk", "uk-UA", "",   "Ukrainian" };
    if (shortLang == "tr")    return { "tr",    "tr", "tr-TR", "tr", "Turkish" };
    if (shortLang == "ar")    return { "ar",    "ar", "ar-SA", "ar", "Arabic" };
    if (shortLang == "he")    return { "he",    "he", "he-IL", "he", "Hebrew" };
    if (shortLang == "el")    return { "el",    "el", "el-GR", "el", "Greek" };
    if (shortLang == "nl")    return { "nl",    "nl", "nl-NL", "nl", "Dutch" };
    if (shortLang == "pl")    return { "pl",    "pl", "pl-PL", "pl", "Polish" };
    if (shortLang == "sv")    return { "sv",    "sv", "sv-SE", "sv", "Swedish" };
    if (shortLang == "da")    return { "da",    "da", "da-DK", "da", "Danish" };
    if (shortLang == "fi")    return { "fi",    "fi", "fi-FI", "fi", "Finnish" };
    if (shortLang == "vi")    return { "vi",    "vi", "vi-VN", "",   "Vietnamese" };
    if (shortLang == "th")    return { "th",    "th", "th-TH", "",   "Thai" };
    if (shortLang == "hi")    return { "hi",    "hi", "hi-IN", "",   "Hindi" };
    if (shortLang == "id")    return { "id",    "id", "id-ID", "",   "Indonesian" };
    if (shortLang == "cs")    return { "cs",    "cs", "cs-CZ", "",   "Czech" };
    if (shortLang == "ro")    return { "ro",    "ro", "ro-RO", "",   "Romanian" };
    if (shortLang == "hu")    return { "hu",    "hu", "hu-HU", "",   "Hungarian" };
    if (shortLang == "bg")    return { "bg",    "bg", "bg-BG", "",   "Bulgarian" };
    if (shortLang == "sr")    return { "sr",    "sr", "sr-RS", "",   "Serbian" };
    if (shortLang == "en-GB" || (shortLang == "en" && isUk)) {
        return { "en", "en", "en-GB", "en-gb", "British English" };
    }
    return { "en", "en", "en-US", "en", "American English" };
}

} // namespace

std::string normalizeLanguageHintTag(const std::string& rawLangOrName) {
    std::string low = toLowerAscii(trimAscii(rawLangOrName));
    if (low.empty()) return {};
    for (char& c : low) if (c == '_') c = '-';

    if (low == "ja" || low.rfind("ja-", 0) == 0 || low == "jpn" || low.find("japanese") != std::string::npos) return "ja";
    if (low == "ko" || low.rfind("ko-", 0) == 0 || low == "kor" || low.find("korean") != std::string::npos) return "ko";
    if (low == "zh-tw" || low == "zh-hk" || low == "zh-mo" || low == "zh-hant" ||
        low.find("traditional") != std::string::npos || low.find("cantonese") != std::string::npos) {
        return "zh-TW";
    }
    if (low == "zh" || low.rfind("zh-", 0) == 0 || low == "zho" || low == "cmn" ||
        low.find("chinese") != std::string::npos) {
        return "zh-CN";
    }
    if (low == "en-gb" || low == "en-uk" || low.find("british") != std::string::npos) return "en-GB";
    if (low == "en" || low.rfind("en-", 0) == 0 || low == "eng" || low.find("english") != std::string::npos) return "en";
    if (low == "fr" || low.rfind("fr-", 0) == 0 || low == "fra" || low == "fre" || low.find("french") != std::string::npos) return "fr";
    if (low == "de" || low.rfind("de-", 0) == 0 || low == "deu" || low == "ger" || low.find("german") != std::string::npos) return "de";
    if (low == "es" || low.rfind("es-", 0) == 0 || low == "spa" || low.find("spanish") != std::string::npos) return "es";
    if (low == "it" || low.rfind("it-", 0) == 0 || low == "ita" || low.find("italian") != std::string::npos) return "it";
    if (low == "pt" || low.rfind("pt-", 0) == 0 || low == "por" || low.find("portuguese") != std::string::npos) return "pt";
    if (low == "ru" || low.rfind("ru-", 0) == 0 || low == "rus" || low.find("russian") != std::string::npos) return "ru";
    if (low == "uk" || low.rfind("uk-", 0) == 0 || low == "ukr" || low.find("ukrainian") != std::string::npos) return "uk";
    if (low == "tr" || low.rfind("tr-", 0) == 0 || low == "tur" || low.find("turkish") != std::string::npos) return "tr";
    if (low == "ar" || low.rfind("ar-", 0) == 0 || low == "ara" || low.find("arabic") != std::string::npos) return "ar";
    if (low == "he" || low.rfind("he-", 0) == 0 || low == "iw" || low == "heb" || low.find("hebrew") != std::string::npos) return "he";
    if (low == "el" || low.rfind("el-", 0) == 0 || low == "ell" || low == "gre" || low.find("greek") != std::string::npos) return "el";
    if (low == "nl" || low.rfind("nl-", 0) == 0 || low == "nld" || low == "dut" || low.find("dutch") != std::string::npos) return "nl";
    if (low == "pl" || low.rfind("pl-", 0) == 0 || low == "pol" || low.find("polish") != std::string::npos) return "pl";
    if (low == "sv" || low.rfind("sv-", 0) == 0 || low == "swe" || low.find("swedish") != std::string::npos) return "sv";
    if (low == "da" || low.rfind("da-", 0) == 0 || low == "dan" || low.find("danish") != std::string::npos) return "da";
    if (low == "fi" || low.rfind("fi-", 0) == 0 || low == "fin" || low.find("finnish") != std::string::npos) return "fi";
    if (low == "vi" || low.rfind("vi-", 0) == 0 || low == "vie" || low.find("vietnamese") != std::string::npos) return "vi";
    if (low == "th" || low.rfind("th-", 0) == 0 || low == "tha" || low.find("thai") != std::string::npos) return "th";
    if (low == "hi" || low.rfind("hi-", 0) == 0 || low == "hin" || low.find("hindi") != std::string::npos) return "hi";
    if (low == "id" || low.rfind("id-", 0) == 0 || low == "ind" || low.find("indonesian") != std::string::npos) return "id";
    if (low == "cs" || low.rfind("cs-", 0) == 0 || low == "ces" || low.find("czech") != std::string::npos) return "cs";
    if (low == "ro" || low.rfind("ro-", 0) == 0 || low == "ron" || low.find("romanian") != std::string::npos) return "ro";
    if (low == "hu" || low.rfind("hu-", 0) == 0 || low == "hun" || low.find("hungarian") != std::string::npos) return "hu";
    if (low == "bg" || low.rfind("bg-", 0) == 0 || low == "bul" || low.find("bulgarian") != std::string::npos) return "bg";
    if (low == "sr" || low.rfind("sr-", 0) == 0 || low == "srp" || low.find("serbian") != std::string::npos) return "sr";
    return {};
}

std::string inferContextualSourceLanguage(const std::string& word,
                                          const std::string& sentenceContext,
                                          const std::string& phonetic,
                                          const std::vector<std::string>& sourceLanguages) {
    const ScriptCounts wSc = countScriptsUtf8(word);
    const ScriptCounts sSc = countScriptsUtf8(sentenceContext);
    const ScriptCounts pSc = countScriptsUtf8(phonetic);

    // 1) Word script takes priority when unambiguous (e.g. Kana, Hangul, Cyrillic, Arabic, Hebrew, Greek, Thai, Hindi).
    if (wSc.kana > 0) return "ja";
    if (wSc.hangul > 0 && wSc.hangul >= wSc.latin) return "ko";
    if (wSc.arabic > 0 && wSc.arabic >= wSc.latin) return "ar";
    if (wSc.hebrew > 0 && wSc.hebrew >= wSc.latin) return "he";
    if (wSc.greek > 0 && wSc.greek >= wSc.latin) return "el";
    if (hasThaiCp(word)) return "th";
    if (hasDevanagariCp(word)) return "hi";
    if (wSc.cyrillic > 0 && wSc.cyrillic >= wSc.latin) {
        return (hasUkrainianSpecificCp(word) || hasUkrainianSpecificCp(sentenceContext)) ? "uk" : "ru";
    }

    // 2) Pure-Kanji / Han ideograph word ("警戒", "一見", "大模型"): disambiguate Japanese vs Korean Hanja vs Chinese
    //    via sentence context, dictionary/AI phonetic Kana reading, and configured source languages!
    if (wSc.cjk > 0 && wSc.cjk * 2 >= wSc.latin) {
        if (sSc.kana > 0 || pSc.kana > 0) return "ja";
        if (sSc.hangul > 0 && sSc.cjk <= sSc.hangul) return "ko";
        bool hasJaCfg = false, hasZhCfg = false, hasZhTwCfg = false;
        for (const auto& sl : sourceLanguages) {
            const std::string norm = normalizeLanguageHintTag(sl);
            if (norm == "ja") hasJaCfg = true;
            else if (norm == "zh-TW") { hasZhCfg = true; hasZhTwCfg = true; }
            else if (norm == "zh-CN") hasZhCfg = true;
        }
        if (hasJaCfg && !hasZhCfg && sSc.cjk <= 4) return "ja";
        if (hasZhTwCfg || hasTraditionalDistinctHanzi(word) || hasTraditionalDistinctHanzi(sentenceContext)) {
            return "zh-TW";
        }
        return "zh-CN";
    }

    // 3) Empty word (sentence-level inference): check non-Latin scripts on `sentenceContext`.
    if (wSc.total() == 0 && sSc.total() > 0) {
        if (sSc.kana > 0) return "ja";
        if (sSc.hangul > 0 && sSc.hangul >= sSc.latin) return "ko";
        if (sSc.cjk > 0 && sSc.cjk * 2 >= sSc.latin) {
            return hasTraditionalDistinctHanzi(sentenceContext) ? "zh-TW" : "zh-CN";
        }
        if (sSc.arabic > 0 && sSc.arabic >= sSc.latin) return "ar";
        if (sSc.hebrew > 0 && sSc.hebrew >= sSc.latin) return "he";
        if (sSc.greek > 0 && sSc.greek >= sSc.latin) return "el";
        if (hasThaiCp(sentenceContext)) return "th";
        if (hasDevanagariCp(sentenceContext)) return "hi";
        if (sSc.cyrillic > 0 && sSc.cyrillic >= sSc.latin) {
            return hasUkrainianSpecificCp(sentenceContext) ? "uk" : "ru";
        }
    }

    // 4) Latin-script word ("pain", "Gift", "kitap", "mundo", "ubiquitous"): combine word + sentence evidence!
    const std::string combined = sentenceContext.empty() ? word : (word + " " + sentenceContext);
    if (hasTurkishSpecificChars(combined)) return "tr";
    if (hasVietnameseSpecificCp(combined)) return "vi";
    if (containsAnyUtf8(combined, { "\xC5\x82", "\xC5\x81", "\xC4\x85", "\xC4\x99", "\xC5\x9B", "\xC5\xBA", "\xC5\xBC" })) return "pl";
    if (containsAnyUtf8(combined, { "\xC3\xB8", "\xC3\x98", "\xC3\xA6", "\xC3\x86" })) return "da";
    if (containsAnyUtf8(combined, { "\xC3\xA5", "\xC3\x85" })) return "sv";
    if (containsAnyUtf8(combined, { "\xC3\x9F" })) return "de"; // ß
    if (containsAnyUtf8(combined, { "\xC3\xB1", "\xC3\x91", "\xC2\xBF", "\xC2\xA1" })) return "es";
    if (containsAnyUtf8(combined, { "\xC3\xA3", "\xC3\xB5", "\xC3\x83", "\xC3\x95" })) return "pt";
    if (containsAnyUtf8(combined, { "\xC5\x93", "\xC5\x92" })) return "fr"; // œ Œ

    const std::string lowSent = toLowerUtf8(combined, false);
    const bool hasCedilla = containsAnyUtf8(combined, { "\xC3\xA7", "\xC3\x87" }); // ç Ç
    const bool hasOuUmlaut = containsAnyUtf8(combined, { "\xC3\xB6", "\xC3\xBC", "\xC3\x96", "\xC3\x9C" }); // ö ü Ö Ü
    const int enHits = countLatinStopwordHits(lowSent, { "the", "and", "with", "from", "that", "this", "have", "are", "was", "for", "not" }) * 2;
    const int frHits = countLatinStopwordHits(lowSent, { "le", "la", "les", "des", "une", "est", "dans", "pour", "avec", "pas", "sur", "du", "au", "ce", "c'est", "j'ai" }) * 2 +
                       (containsAnyUtf8(combined, { "\xC3\xA8", "\xC3\xAA", "\xC3\xA0", "\xC3\xB9" }) ? 2 : 0) +
                       (hasCedilla ? 1 : 0);
    const int deHits = countLatinStopwordHits(lowSent, { "der", "die", "das", "und", "ist", "nicht", "mit", "ein", "eine", "auf", "für", "dem", "den", "sich" }) * 2 +
                       (containsAnyUtf8(combined, { "\xC3\xA4", "\xC3\x84" }) ? 2 : 0) +
                       (hasOuUmlaut ? 1 : 0);
    const int esHits = countLatinStopwordHits(lowSent, { "el", "los", "las", "una", "del", "por", "para", "con", "pero", "como", "esta", "este", "muy" }) * 2;
    const int ptHits = countLatinStopwordHits(lowSent, { "uma", "para", "com", "não", "são", "muito", "pelo", "pela", "dos", "das", "isso" }) * 2;
    const int itHits = countLatinStopwordHits(lowSent, { "il", "gli", "della", "nella", "sono", "questo", "questa", "anche", "degli", "dello", "alla" }) * 2;
    const int trHits = countLatinStopwordHits(lowSent, { "bir", "ve", "bu", "için", "ile", "olan", "çok", "daha", "gibi" }) * 2 +
                       ((hasCedilla && hasOuUmlaut) ? 3 : 0);

    int bestHits = enHits;
    std::string bestLang = "en";
    auto consider = [&](int hits, const char* code) {
        if (hits > bestHits) { bestHits = hits; bestLang = code; }
    };
    consider(frHits, "fr");
    consider(deHits, "de");
    consider(esHits, "es");
    consider(ptHits, "pt");
    consider(itHits, "it");
    consider(trHits, "tr");
    if (bestLang != "en") return bestLang;

    // If isolated single Latin word with zero sentence stopwords and user configured ONLY one non-English Latin source language:
    if (enHits == 0 && sentenceContext.empty() && sourceLanguages.size() == 1) {
        const std::string onlySrc = normalizeLanguageHintTag(sourceLanguages[0]);
        if (isLatinScriptLanguage(onlySrc)) return onlySrc;
    }
    return "en";
}

TtsLanguageInfo resolveTtsLanguage(const std::string& text,
                                   const std::string& langHint,
                                   const std::string& accent) {
    const std::string normHint = normalizeLanguageHintTag(langHint);
    if (!normHint.empty() && isScriptCompatibleWithLanguage(text, normHint)) {
        return makeLanguageInfo(normHint, accent);
    }
    const std::string inferred = inferContextualSourceLanguage(text);
    return makeLanguageInfo(inferred, accent);
}

} // namespace hoverdict
