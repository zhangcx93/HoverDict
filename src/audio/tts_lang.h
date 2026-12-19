#pragma once

#include <string>
#include <vector>

namespace hoverdict {

struct TtsLanguageInfo {
    std::string shortLang;   // Canonical code: "en", "ja", "ko", "zh-CN", "zh-TW", "fr", "de", "es", "it", "pt", "ru", "uk", "tr", "ar", ...
    std::string langPrefix;  // 2-letter primary language subtag: "en", "ja", "ko", "zh", "fr", "de", ...
    std::string bcp47;       // Full region BCP-47 tag for OS synthesizers: "en-US"/"en-GB", "ja-JP", "ko-KR", "zh-CN", "zh-TW", "fr-FR", ...
    std::string lfmLang;     // LFM3-Audio 19-language tag ("ja", "ko", "zh", "fr", "de", "en", "en-gb", ...) or "" if unsupported
    std::string englishName; // Human-readable English name for Cloud TTS pronunciation instructions ("Japanese", "French", ...)
};

// Normalizes an ISO-639-1/3 code, BCP-47 tag, or English language name (e.g. "ja", "ja-JP", "Japanese",
// "Simplified Chinese", "zh-Hant", "fr", "French") into a canonical `shortLang` (or "" if unrecognized).
std::string normalizeLanguageHintTag(const std::string& rawLangOrName);

// Fast (<0.05ms) contextual language inference from the word, its surrounding sentence/paragraph,
// optional dictionary/AI phonetic string, and configured source languages. Used on the instant offline
// path before the LLM completes (or when an external model omits `"lang"`).
std::string inferContextualSourceLanguage(const std::string& word,
                                          const std::string& sentenceContext = {},
                                          const std::string& phonetic = {},
                                          const std::vector<std::string>& sourceLanguages = {});

// Resolves the authoritative TTS language metadata for `text`, honoring `langHint` across all shared-script
// languages (e.g. pure-Kanji Japanese "警戒" under "ja" vs Chinese "zh", French "pain" / German "Gift" /
// Turkish "kitap" under "fr"/"de"/"tr" vs English "en", Ukrainian vs Russian) while guarding against
// cross-script mismatches (e.g. embedded ASCII "Python" inside a Japanese sentence speaks in English).
TtsLanguageInfo resolveTtsLanguage(const std::string& text,
                                   const std::string& langHint = {},
                                   const std::string& accent = "us");

} // namespace hoverdict
