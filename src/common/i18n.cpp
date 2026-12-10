#include "common/i18n.h"
#include "common/i18n_internal.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstring>
#include <cwchar>

namespace hoverdict {

namespace {

constexpr size_t kStrCount = static_cast<size_t>(StrId::Count);

constexpr const char* kEnStrings[kStrCount] = {
#define HOVERDICT_STR(name, enText) enText,
#include "common/i18n_en.inc"
#undef HOVERDICT_STR
};

struct UiLangMeta {
    UiLang lang;
    const char* code;
    const char* prefix;
    const wchar_t* uiLabel;
    const char* targetValue;
    const wchar_t* targetLabel;
    const wchar_t* bcp47Locale;
    const wchar_t* autoLabel;
};

constexpr UiLangMeta kUiLangMeta[kUiLangCount] = {
    { UiLang::En,     "en",      "en", L"English",                    "English",             L"English",                       L"en-us", L"System Default (Auto)" },
    { UiLang::ZhHans, "zh-Hans", "zh", L"简体中文 (Simplified Chinese)",  "Simplified Chinese",  L"Simplified Chinese (简体中文)",   L"zh-cn", L"跟随系统 (自动)" },
    { UiLang::ZhHant, "zh-Hant", "zh", L"繁體中文 (Traditional Chinese)", "Traditional Chinese", L"Traditional Chinese (繁體中文)",  L"zh-tw", L"跟隨系統 (自動)" },
    { UiLang::Tr,     "tr",      "tr", L"Türkçe (Turkish)",           "Turkish",             L"Turkish (Türkçe)",              L"tr-tr", L"Sistem Varsayılanı (Otomatik)" },
    { UiLang::Ja,     "ja",      "ja", L"日本語 (Japanese)",             "Japanese",            L"Japanese (日本語)",               L"ja-jp", L"システム既定 (自動)" },
    { UiLang::Ko,     "ko",      "ko", L"한국어 (Korean)",               "Korean",              L"Korean (한국어)",                 L"ko-kr", L"시스템 기본값 (자동)" },
    { UiLang::Es,     "es",      "es", L"Español (Spanish)",          "Spanish",             L"Spanish (Español)",             L"es-es", L"System Default (Auto)" },
    { UiLang::Fr,     "fr",      "fr", L"Français (French)",          "French",              L"French (Français)",             L"fr-fr", L"System Default (Auto)" },
    { UiLang::De,     "de",      "de", L"Deutsch (German)",           "German",              L"German (Deutsch)",              L"de-de", L"System Default (Auto)" },
    { UiLang::Ru,     "ru",      "ru", L"Русский (Russian)",          "Russian",             L"Russian (Русский)",             L"ru-ru", L"System Default (Auto)" },
    { UiLang::Ar,     "ar",      "ar", L"العربية (Arabic)",           "Arabic",              L"Arabic (العربية)",              L"ar-sa", L"System Default (Auto)" },
    { UiLang::Pt,     "pt",      "pt", L"Português (Portuguese)",     "Portuguese",          L"Portuguese (Português)",        L"pt-br", L"System Default (Auto)" },
    { UiLang::It,     "it",      "it", L"Italiano (Italian)",         "Italian",             L"Italian (Italiano)",            L"it-it", L"System Default (Auto)" },
};

const UiLangMeta& metaFor(UiLang lang) {
    size_t idx = static_cast<size_t>(lang);
    return kUiLangMeta[idx < kUiLangCount ? idx : 0];
}

template <typename Row>
const Row* findById(const Row* data, size_t n, StrId id) {
    const Row* it = std::lower_bound(data, data + n, id,
        [](const Row& r, StrId target) { return r.id < target; });
    return (it != data + n && it->id == id) ? it : nullptr;
}

} // namespace

const std::vector<UiLangPreset>& uiLanguagePresets() {
    static const std::vector<UiLangPreset> kList = [] {
        std::vector<UiLangPreset> v;
        v.reserve(kUiLangCount + 1);
        v.push_back({ "auto", L"System Default (Auto)" });
        for (const auto& m : kUiLangMeta) v.push_back({ m.code, m.uiLabel });
        return v;
    }();
    return kList;
}

const std::vector<SourceLangPreset>& sourceLanguagePresets() {
    static const std::vector<SourceLangPreset> kList = {
        { "en", "English",    L"English",           "en" },
        { "zh", "Chinese",    L"中文 (Chinese)",     "zh" },
        { "tr", "Turkish",    L"Türkçe (Turkish)",  "tr" },
        { "ja", "Japanese",   L"日本語 (Japanese)",   "ja" },
        { "ko", "Korean",     L"한국어 (Korean)",     "ko" },
        { "es", "Spanish",    L"Español",           "es" },
        { "fr", "French",     L"Français",          "fr" },
        { "de", "German",     L"Deutsch",           "de" },
        { "ru", "Russian",    L"Русский",           "ru" },
        { "ar", "Arabic",     L"العربية",           "ar" },
        { "pt", "Portuguese", L"Português",         "pt" },
        { "it", "Italian",    L"Italiano",          "it" },
    };
    return kList;
}

const std::vector<TargetLangPreset>& targetLanguagePresets() {
    static const std::vector<TargetLangPreset> kList = [] {
        // Keep Simplified/Traditional Chinese first, then English, then remaining locales
        std::vector<TargetLangPreset> v;
        v.reserve(kUiLangCount);
        v.push_back({ kUiLangMeta[1].targetValue, kUiLangMeta[1].targetLabel });
        v.push_back({ kUiLangMeta[2].targetValue, kUiLangMeta[2].targetLabel });
        v.push_back({ kUiLangMeta[0].targetValue, kUiLangMeta[0].targetLabel });
        for (size_t i = 3; i < kUiLangCount; ++i) {
            v.push_back({ kUiLangMeta[i].targetValue, kUiLangMeta[i].targetLabel });
        }
        return v;
    }();
    return kList;
}

UiLang parseUiLanguageCode(const std::string& raw) {
    std::string s = toLowerAscii(trimAscii(raw));
    for (char& c : s) if (c == '_') c = '-';
    if (s.rfind("zh-hant", 0) == 0 || s == "zh-tw" || s == "zh-hk" || s == "zh-mo") return UiLang::ZhHant;
    if (s.rfind("zh", 0) == 0) return UiLang::ZhHans;
    for (size_t i = 3; i < kUiLangCount; ++i) {
        if (s.rfind(kUiLangMeta[i].prefix, 0) == 0) return kUiLangMeta[i].lang;
    }
    return UiLang::En;
}

UiLang detectSystemUiLanguage() {
    std::string code = platform::detectSystemUiLanguageCode();
    return code.empty() ? UiLang::En : parseUiLanguageCode(code);
}

UiLang resolveUiLanguage(const std::string& configPref) {
    std::string p = toLowerAscii(trimAscii(configPref));
    if (p.empty() || p == "auto" || p == "system") return detectSystemUiLanguage();
    return parseUiLanguageCode(p);
}

std::string defaultTargetLanguageForUiLang(UiLang lang) {
    return metaFor(lang).targetValue;
}

std::vector<std::string> defaultSourceLanguagesForUiLang(UiLang lang) {
    return (lang == UiLang::En) ? std::vector<std::string>{ "en", "zh" }
                                : std::vector<std::string>{ "en" };
}

void applyFreshInstallLanguageDefaults(AppConfig& cfg) {
    cfg.uiLanguage = "auto";
    UiLang sys = detectSystemUiLanguage();
    cfg.targetLanguage = defaultTargetLanguageForUiLang(sys);
    cfg.sourceLanguages = defaultSourceLanguagesForUiLang(sys);
}

bool isChineseTargetLanguage(const std::string& targetLanguage) {
    std::string low = toLowerAscii(trimAscii(targetLanguage));
    return low.find("chinese") != std::string::npos || low.rfind("zh", 0) == 0;
}

std::string normalizeSourceLanguageCode(const std::string& raw) {
    std::string s = toLowerAscii(trimAscii(raw));
    for (char& c : s) if (c == '_') c = '-';
    if (s.find("chinese") != std::string::npos) return "zh";
    for (const auto& p : sourceLanguagePresets()) {
        if (s.rfind(p.code, 0) == 0 || s == toLowerAscii(p.englishName)) return p.code;
    }
    return {};
}

std::string sourceLanguageEnglishName(const std::string& code) {
    std::string norm = normalizeSourceLanguageCode(code);
    for (const auto& p : sourceLanguagePresets()) {
        if (norm == p.code) return p.englishName;
    }
    return code;
}

std::wstring sourceLanguageNativeLabel(const std::string& code) {
    std::string norm = normalizeSourceLanguageCode(code);
    for (const auto& p : sourceLanguagePresets()) {
        if (norm == p.code) return p.nativeLabel;
    }
    return utf8ToWide(code);
}

std::string formatSourceLanguagesForPrompt(const std::vector<std::string>& codes) {
    std::string out;
    for (const auto& c : codes) {
        std::string name = sourceLanguageEnglishName(c);
        if (name.empty()) continue;
        if (!out.empty()) out += ", ";
        out += name;
    }
    return out.empty() ? "English" : out;
}

std::wstring formatSourceLanguagesSummary(const std::vector<std::string>& codes) {
    std::wstring out;
    for (const auto& c : codes) {
        std::wstring lbl = sourceLanguageNativeLabel(c);
        if (lbl.empty()) continue;
        if (!out.empty()) out += L", ";
        out += lbl;
    }
    return out.empty() ? L"English" : out;
}

const wchar_t* preferredLocaleForUiLang(UiLang lang) {
    return metaFor(lang).bcp47Locale;
}

std::wstring localizedUiLangAutoLabel(UiLang lang) {
    return metaFor(lang).autoLabel;
}

const char* trUtf8(UiLang lang, StrId id) {
    size_t si = static_cast<size_t>(id);
    if (si >= kStrCount) return "";
    if (lang == UiLang::ZhHans || lang == UiLang::ZhHant) {
        if (const auto* row = findById(i18n_detail::zhTableData(), i18n_detail::zhTableSize(), id)) {
            if (lang == UiLang::ZhHant && row->hant) return row->hant;
            if (row->hans) return row->hans;
        }
    } else if (lang == UiLang::Tr) {
        if (const auto* row = findById(i18n_detail::trTableData(), i18n_detail::trTableSize(), id)) {
            if (row->val) return row->val;
        }
    } else if (lang >= UiLang::Ja && lang < UiLang::Count) {
        if (const auto* row = findById(i18n_detail::localeTableData(), i18n_detail::localeTableSize(), id)) {
            size_t col = static_cast<size_t>(lang) - static_cast<size_t>(UiLang::Ja);
            if (row->v[col]) return row->v[col];
        }
    }
    return kEnStrings[si];
}

std::string trFmtUtf8(UiLang lang, StrId id,
                      const std::string& a0,
                      const std::string& a1,
                      const std::string& a2) {
    std::string s = trUtf8(lang, id);
    auto replaceAll = [&](const char* tok, const std::string& val) {
        size_t pos = 0;
        size_t tlen = std::strlen(tok);
        while ((pos = s.find(tok, pos)) != std::string::npos) {
            s.replace(pos, tlen, val);
            pos += val.size();
        }
    };
    replaceAll("{0}", a0);
    replaceAll("{1}", a1);
    replaceAll("{2}", a2);
    return s;
}

std::wstring trW(UiLang lang, StrId id) {
    return utf8ToWide(trUtf8(lang, id));
}

std::wstring trFmtW(UiLang lang, StrId id,
                    const std::wstring& a0,
                    const std::wstring& a1,
                    const std::wstring& a2) {
    std::wstring s = trW(lang, id);
    auto replaceAll = [&](const wchar_t* tok, const std::wstring& val) {
        size_t pos = 0;
        size_t tlen = std::wcslen(tok);
        while ((pos = s.find(tok, pos)) != std::wstring::npos) {
            s.replace(pos, tlen, val);
            pos += val.size();
        }
    };
    replaceAll(L"{0}", a0);
    replaceAll(L"{1}", a1);
    replaceAll(L"{2}", a2);
    return s;
}

} // namespace hoverdict
