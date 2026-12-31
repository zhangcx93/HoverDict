#pragma once

#include "common/types.h"

#include <string>
#include <vector>

namespace hoverdict {

enum class UiLang : uint8_t {
    En = 0,
    ZhHans,
    ZhHant,
    Tr,
    Ja,
    Ko,
    Es,
    Fr,
    De,
    Ru,
    Ar,
    Pt,
    It,
    Count
};

constexpr size_t kUiLangCount = static_cast<size_t>(UiLang::Count);

struct UiLangPreset {
    const char* code;           // "auto", "en", "zh-Hans", "tr", ...
    const wchar_t* nativeLabel; // Native display name for Settings picker
};

struct SourceLangPreset {
    const char* code;           // "en", "zh", "tr", "ja", "ko", "es", "fr", "de", "ru", "ar", "pt", "it"
    const char* englishName;    // "English", "Chinese", "Turkish", ...
    const wchar_t* nativeLabel; // "English", "中文", "Türkçe", ...
    const char* ocrPrefix;      // WinRT OCR BCP-47 prefix
};

struct TargetLangPreset {
    const char* value;          // Canonical config & LLM prompt name
    const wchar_t* label;       // Bilingual display label in dropdown
};

// Registries
const std::vector<UiLangPreset>& uiLanguagePresets();
const std::vector<SourceLangPreset>& sourceLanguagePresets();
const std::vector<TargetLangPreset>& targetLanguagePresets();

// System UI language detection & normalization
UiLang parseUiLanguageCode(const std::string& code);
UiLang detectSystemUiLanguage();
UiLang resolveUiLanguage(const std::string& configPref);

// Smart fresh-install defaults derived from system UI language
std::string defaultTargetLanguageForUiLang(UiLang lang);
std::vector<std::string> defaultSourceLanguagesForUiLang(UiLang lang);
void applyFreshInstallLanguageDefaults(AppConfig& cfg);

// Helpers
bool isChineseTargetLanguage(const std::string& targetLanguage);
std::string normalizeSourceLanguageCode(const std::string& raw);
std::string sourceLanguageEnglishName(const std::string& code);
std::string formatSourceLanguagesForPrompt(const std::vector<std::string>& codes);
std::wstring formatSourceLanguagesSummary(const std::vector<std::string>& codes);
const char* uiLanguageCode(UiLang lang);
const wchar_t* preferredLocaleForUiLang(UiLang lang);

enum class StrId : uint16_t {
#define HOVERDICT_STR(name, enText) name,
#include "common/i18n_en.inc"
#undef HOVERDICT_STR
    Count
};

const char* trUtf8(UiLang lang, StrId id);
std::string trFmtUtf8(UiLang lang, StrId id,
                      const std::string& a0,
                      const std::string& a1 = "",
                      const std::string& a2 = "");
std::wstring trW(UiLang lang, StrId id);
std::wstring trFmtW(UiLang lang, StrId id,
                    const std::wstring& a0,
                    const std::wstring& a1 = L"",
                    const std::wstring& a2 = L"");

// Localized catalog metadata helpers
std::wstring localizedModelTierBadge(UiLang lang, const std::string& modelId, const std::string& fallback);
std::wstring localizedModelSummary(UiLang lang, const std::string& modelId, const std::string& fallback);
std::wstring localizedDictWordsLabel(UiLang lang, uint32_t headwords, const std::string& fallback);
std::wstring localizedDictSummary(UiLang lang, const std::string& dictId, uint32_t headwords, const std::string& fallback);
std::wstring localizedDictLanguageName(UiLang lang, const std::string& isoCode);
std::wstring localizedDemoLanguageName(UiLang lang, const std::string& demoLangCode);
std::wstring localizedTtsVoiceSubtitle(UiLang lang,
                                       const std::string& gender,
                                       const std::string& styleTag,
                                       const std::string& languageTag,
                                       bool isAuto);
std::wstring localizedUiLangAutoLabel(UiLang lang);

} // namespace hoverdict
