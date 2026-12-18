#include "test_harness.h"

#include "ai/ai_client.h"
#include "ai/runtime_downloader.h"
#include "app/app_services.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/i18n.h"
#include "common/i18n_internal.h"
#include "common/json_lite.h"
#include "common/key_codes.h"
#include "common/startup.h"
#include "common/types.h"
#include "common/updater.h"
#include "common/utf8.h"
#include "common/version.h"
#include "platform/platform.h"
#include "platform/process.h"

#ifdef _WIN32
#include <windows.h>
#endif
#include <fstream>
#include <string>

using namespace hoverdict;

void testJson() {
    std::string raw = R"({"word":"ephemeral","zh":"\u8f6c\u77ac\u5373\u901d","arr":[1,true,null,-3.5]})";
    JsonValue v;
    EXPECT_TRUE(JsonValue::parse(raw, v));
    EXPECT_TRUE(v.isObject());
    EXPECT_EQ(v.get("word").asString(), std::string("ephemeral"));
    EXPECT_EQ(v.get("zh").asString(), std::string("\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D"));
    EXPECT_EQ(v.get("arr").asArray().size(), static_cast<size_t>(4));
    EXPECT_EQ(v.get("arr").asArray()[0].asInt(), 1);
    EXPECT_TRUE(v.get("arr").asArray()[1].asBool());
    EXPECT_TRUE(v.get("arr").asArray()[2].isNull());

    JsonValue roundtrip;
    EXPECT_TRUE(JsonValue::parse(v.dump(2), roundtrip));
    EXPECT_EQ(roundtrip.get("zh").asString(), v.get("zh").asString());

    // Portable UTF-8 <-> wide / UTF-16LE / UTF-16 span round-trip (including supplementary plane emoji!)
    const std::string mixed = "Hi \xE6\xB5\x8B\xE8\xAF\x95 \xF0\x9F\x9A\x80!"; // "Hi 测试 🚀!"
    EXPECT_EQ(wideToUtf8(utf8ToWide(mixed)), mixed);
    auto u16le = utf8ToUtf16LeBytes(mixed);
    EXPECT_EQ(utf16LeToUtf8(u16le.data(), u16le.size()), mixed);
    uint32_t s16 = 0, l16 = 0;
    utf8SpanToUtf16Span(mixed, 10, 4, s16, l16); // 🚀 is 4 UTF-8 bytes -> 2 UTF-16 code units
    EXPECT_EQ(s16, 6u);
    EXPECT_EQ(l16, 2u);

    // Hardened UTF-8 invariants: reject overlongs, UTF-16 surrogates, and >U+10FFFF with exact UTF-16 span parity
    {
        const std::string badSeqs[] = {
            std::string("\xC0\x80", 2),             // 2-byte overlong NUL
            std::string("\xE0\x80\x80", 3),         // 3-byte overlong NUL
            std::string("\xED\xA0\x80", 3),         // CESU-8 high surrogate U+D800
            std::string("\xF0\x80\x80\x80", 4),     // 4-byte overlong
            std::string("\xF5\x80\x80\x80", 4),     // > U+10FFFF out-of-range
            std::string("A\xF5\x80\x80\x80Z", 6)    // embedded > U+10FFFF between ASCII
        };
        for (const auto& bad : badSeqs) {
            size_t p = 0;
            uint32_t firstCp = decodeUtf8Codepoint(bad, p);
            if (bad[0] != 'A') EXPECT_EQ(firstCp, 0xFFFDu);
            auto u16Bytes = utf8ToUtf16LeBytes(bad);
            uint32_t st16 = 0, len16 = 0;
            utf8SpanToUtf16Span(bad, 0, bad.size(), st16, len16);
            EXPECT_EQ(st16, 0u);
            EXPECT_EQ(u16Bytes.size(), static_cast<size_t>(len16) * 2u);
            if constexpr (sizeof(wchar_t) == 2) {
                EXPECT_EQ(utf8ToWide(bad).size(), static_cast<size_t>(len16));
            }
        }

        // Unpaired UTF-16 surrogates sanitize to U+FFFD instead of emitting illegal CESU-8
        const uint8_t unpairedLe[] = { 0x00, 0xD8, 'X', 0x00 };
        EXPECT_EQ(utf16LeToUtf8(unpairedLe, sizeof(unpairedLe)), std::string("\xEF\xBF\xBDX"));
        if constexpr (sizeof(wchar_t) == 2) {
            std::wstring unpairedW;
            unpairedW.push_back(static_cast<wchar_t>(0xD800));
            unpairedW.push_back(L'Y');
            EXPECT_EQ(wideToUtf8(unpairedW), std::string("\xEF\xBF\xBDY"));
        }

        // collapseSpacesUtf8 never slices multi-byte UTF-8 sequences mid-codepoint
        const std::string cjkEmoji = "Hi   \xE6\xB5\x8B\xE8\xAF\x95 \xF0\x9F\x9A\x80"; // "Hi   测试 🚀"
        EXPECT_EQ(collapseSpacesUtf8(cjkEmoji, true, 4), std::string("Hi"));
        EXPECT_EQ(collapseSpacesUtf8(cjkEmoji, true, 5), std::string("Hi"));
        EXPECT_EQ(collapseSpacesUtf8(cjkEmoji, true, 6), std::string("Hi \xE6\xB5\x8B"));
        EXPECT_EQ(collapseSpacesUtf8(cjkEmoji, true, 11), std::string("Hi \xE6\xB5\x8B\xE8\xAF\x95"));
        EXPECT_EQ(collapseSpacesUtf8(cjkEmoji, true, 14), std::string("Hi \xE6\xB5\x8B\xE8\xAF\x95 \xF0\x9F\x9A\x80"));

        // Polish/Czech/German/Cyrillic uppercase <-> lowercase parity
        EXPECT_TRUE(isUnicodeUpperCp(0x0141));  // Ł
        EXPECT_TRUE(!isUnicodeUpperCp(0x0142)); // ł
        EXPECT_TRUE(isUnicodeUpperCp(0x0179));  // Ź
        EXPECT_TRUE(!isUnicodeUpperCp(0x017A)); // ź
        EXPECT_TRUE(isUnicodeUpperCp(0x017B));  // Ż
        EXPECT_TRUE(!isUnicodeUpperCp(0x017C)); // ż
        EXPECT_TRUE(isUnicodeUpperCp(0x017D));  // Ž
        EXPECT_TRUE(!isUnicodeUpperCp(0x017E)); // ž
        EXPECT_TRUE(isUnicodeUpperCp(0x1E9E));  // ẞ
        EXPECT_EQ(toLowerUtf8("\xC5\x81\xC3\xB3" "d\xC5\xBA \xC5\xBB\xC3\xB3\xC5\x82w"),
                  std::string("\xC5\x82\xC3\xB3" "d\xC5\xBA \xC5\xBC\xC3\xB3\xC5\x82w"));

        // asciiStartsWithIgnoreCase
        EXPECT_TRUE(asciiStartsWithIgnoreCase("TOPIC: Quantum Mechanics", "topic:"));
        EXPECT_TRUE(asciiStartsWithIgnoreCase("GLOSSARY: a=b", "GLOSSARY:"));
        EXPECT_TRUE(!asciiStartsWithIgnoreCase("TOP", "topic:"));
        EXPECT_TRUE(!asciiStartsWithIgnoreCase("ASR_HINT:", "ASR:"));
    }

    // Cross-platform macOS modifier aliases
    EXPECT_EQ(keyNameToVk("cmd"), KeyCode::Super);
    EXPECT_EQ(keyNameToVk("command"), KeyCode::Super);
    EXPECT_EQ(keyNameToVk("option"), KeyCode::Alt);
    EXPECT_EQ(keyNameToVk("opt"), KeyCode::Alt);
    EXPECT_EQ(keyNameToVk("lbutton"), KeyCode::LButton);
    EXPECT_EQ(vkToKeyName(KeyCode::LButton), std::string("LButton"));

    // Verify isAiEffectivelyConfigured guards unconfigured BuiltinLocal cleanly
    {
        AppConfig c;
        c.ai.enabled = true;
        c.ai.provider = "builtin_local";
        c.ai.managedLlama.modelPath.clear();
        c.ai.managedLlama.autoStart = false;
        c.ai.managedLlama.port = 59997; // unused port
        EXPECT_TRUE(!isAiEffectivelyConfigured(c));

        c.ai.provider = "off";
        c.ai.enabled = false;
        EXPECT_TRUE(!isAiEffectivelyConfigured(c));

        c.ai.enabled = true;
        c.ai.provider = "cloud_api";
        c.ai.cloudEndpoint = "https://api.openai.com/v1/chat/completions";
        c.ai.cloudModel = "gpt-4o-mini";
        EXPECT_TRUE(isAiEffectivelyConfigured(c));
    }
}

void testI18nAndDefaults() {
    const StrId keyIds[] = {
        StrId::Ok, StrId::Cancel, StrId::Close, StrId::SaveAndApply, StrId::SetFooterSaved, StrId::Settings,
        StrId::TraySetupGuide, StrId::PopupFallbackTitle, StrId::PopupFallbackLoading,
        StrId::PopupFallbackFailed, StrId::PopupAiHeader, StrId::PopupAiContextHeader, StrId::SetLblUiLanguage,
        StrId::SetLblSourceLanguages, StrId::SetLblTargetLanguage, StrId::SetSecStartup,
        StrId::SetToggleLaunchStartupTitle, StrId::SetToggleLaunchStartupSub,
        StrId::SetToggleStartMinimizedTitle, StrId::SetToggleStartMinimizedSub,
        StrId::OnbWindowTitle, StrId::OnbStep1Title, StrId::OnbStep2Title, StrId::OnbStep3Title,
        StrId::OnbStep4Title, StrId::OnbBtnStart,
        StrId::PopupParagraphOcrLabel, StrId::PopupParagraphOcrOnlyHint,
        StrId::MainSnipRegion, StrId::OnbMacStep2Title, StrId::OnbMacBtnRelaunch,
        StrId::SetLblTrackpadGesture, StrId::SetToggleUseSystemDict,
        StrId::SetTabLanguages, StrId::SetHdrLangTitle, StrId::SetHdrLangSub,
        StrId::SetSecLangDisplay, StrId::SetSecLangLookup, StrId::SetSecAppearanceHistory,
        StrId::SetToggleHistoryTitle, StrId::SetToggleHistorySub,
        StrId::SetBtnOpenModelLibrary, StrId::SetModelLibRowSubEmpty, StrId::SetModelLibRowSubFmt,
        StrId::SetAutoRuntimeReadyFmt, StrId::SetAutoRuntimeDefault,
        StrId::SetLibDownloadSource, StrId::SetLibSourceMirror,
        StrId::MainAiStatusStandby
    };
    // Verify all binary-searched i18n override tables remain strictly sorted by StrId!
    {
        const auto* zh = i18n_detail::zhTableData();
        for (size_t i = 1; i < i18n_detail::zhTableSize(); ++i) {
            EXPECT_TRUE(static_cast<uint16_t>(zh[i - 1].id) < static_cast<uint16_t>(zh[i].id));
        }
        const auto* tr = i18n_detail::trTableData();
        for (size_t i = 1; i < i18n_detail::trTableSize(); ++i) {
            EXPECT_TRUE(static_cast<uint16_t>(tr[i - 1].id) < static_cast<uint16_t>(tr[i].id));
        }
        const auto* loc = i18n_detail::localeTableData();
        for (size_t i = 1; i < i18n_detail::localeTableSize(); ++i) {
            EXPECT_TRUE(static_cast<uint16_t>(loc[i - 1].id) < static_cast<uint16_t>(loc[i].id));
        }
    }
    for (size_t li = 0; li < kUiLangCount; ++li) {
        UiLang lang = static_cast<UiLang>(li);
        for (StrId id : keyIds) {
            const char* s = trUtf8(lang, id);
            EXPECT_TRUE(s != nullptr && s[0] != '\0');
            EXPECT_TRUE(!trW(lang, id).empty());
        }
    }

    EXPECT_TRUE(parseUiLanguageCode("en-US") == UiLang::En);
    EXPECT_TRUE(parseUiLanguageCode("zh-CN") == UiLang::ZhHans);
    EXPECT_TRUE(parseUiLanguageCode("zh-Hans") == UiLang::ZhHans);
    EXPECT_TRUE(parseUiLanguageCode("zh-TW") == UiLang::ZhHant);
    EXPECT_TRUE(parseUiLanguageCode("tr-TR") == UiLang::Tr);
    EXPECT_TRUE(parseUiLanguageCode("ar-SA") == UiLang::Ar);
    EXPECT_TRUE(parseUiLanguageCode("ja-JP") == UiLang::Ja);
    EXPECT_TRUE(parseUiLanguageCode("ko-KR") == UiLang::Ko);
    EXPECT_TRUE(parseUiLanguageCode("de-DE") == UiLang::De);
    EXPECT_TRUE(parseUiLanguageCode("fr-FR") == UiLang::Fr);
    EXPECT_TRUE(parseUiLanguageCode("es-ES") == UiLang::Es);
    EXPECT_TRUE(parseUiLanguageCode("ru-RU") == UiLang::Ru);
    EXPECT_TRUE(parseUiLanguageCode("pt-BR") == UiLang::Pt);
    EXPECT_TRUE(parseUiLanguageCode("it-IT") == UiLang::It);

    EXPECT_EQ(trFmtW(UiLang::En, StrId::MainHoverActiveFmt, L"Ctrl + Alt", L"200"),
              std::wstring(L"Hover: Ctrl + Alt \x00B7 200ms"));

    AppConfig fresh;
    applyFreshInstallLanguageDefaults(fresh);
    EXPECT_EQ(fresh.uiLanguage, std::string("auto"));
    EXPECT_TRUE(!fresh.onboardingCompleted);
    EXPECT_TRUE(!fresh.sourceLanguages.empty());
    EXPECT_TRUE(!fresh.targetLanguage.empty());

    EXPECT_EQ(defaultTargetLanguageForUiLang(UiLang::ZhHans), std::string("Simplified Chinese"));
    EXPECT_EQ(defaultTargetLanguageForUiLang(UiLang::Tr), std::string("Turkish"));
    EXPECT_EQ(defaultTargetLanguageForUiLang(UiLang::En), std::string("English"));
    auto trSources = defaultSourceLanguagesForUiLang(UiLang::Tr);
    EXPECT_TRUE(!trSources.empty() && trSources[0] == "en");

    // Verify clean UTF-8 dictionary language labels (no garbled mojibake in Turkish/European entries)
    EXPECT_EQ(localizedDictLanguageName(UiLang::En, "tr"), utf8ToWide("Turkish (T\xC3\xBCrk\xC3\xA7" "e)"));
    EXPECT_EQ(localizedDictLanguageName(UiLang::En, "fr"), utf8ToWide("French (Fran\xC3\xA7" "ais)"));
    EXPECT_EQ(localizedDictLanguageName(UiLang::En, "cs"), utf8ToWide("Czech (\xC4\x8C" "e\xC5\xA1tina)"));
    EXPECT_EQ(localizedDictLanguageName(UiLang::Tr, "tr"), utf8ToWide("T\xC3\xBCrk\xC3\xA7" "e"));
    EXPECT_EQ(localizedDictLanguageName(UiLang::Tr, "cs"), utf8ToWide("\xC3\x87" "ek\xC3\xA7" "e (Czech)"));
    EXPECT_EQ(localizedDictLanguageName(UiLang::Tr, "he"), utf8ToWide("\xC4\xB0" "branice (Hebrew)"));
    const char* kCheckedIso[] = {
        "tr", "fr", "ru", "ar", "nl", "pl", "sv", "hi", "cs", "no", "hr", "sk",
        "sr", "ku", "mg", "nn", "sa", "wo", "fa", "he", "sq", "bs", "eu"
    };
    for (const char* code : kCheckedIso) {
        for (UiLang ul : { UiLang::En, UiLang::ZhHans, UiLang::Tr }) {
            std::wstring lbl = localizedDictLanguageName(ul, code);
            EXPECT_TRUE(!lbl.empty());
            for (wchar_t ch : lbl) {
                uint32_t cp = static_cast<uint32_t>(ch);
                bool garbled = (cp >= 0x0E00 && cp <= 0x0E7F) ||
                               (cp >= 0x0C00 && cp <= 0x0C7F) ||
                               (cp >= 0x10A0 && cp <= 0x10FF) ||
                               (cp >= 0x1200 && cp <= 0x137F);
                EXPECT_TRUE(!garbled);
            }
        }
    }
}

void testMultilingualConfigRoundTrip() {
    std::wstring tmpDir = tempTestDirW();
    std::wstring cfgPath = tmpDir + L"hoverdict_test_i18n_cfg.json";

    AppConfig out;
    out.uiLanguage = "tr";
    out.sourceLanguages = { "en", "zh", "tr" };
    out.targetLanguage = "Turkish";
    out.onboardingCompleted = true;
    out.historyEnabled = false;
    out.dictionaries.clear();
    EXPECT_TRUE(saveConfig(cfgPath, out));

    AppConfig in;
    EXPECT_TRUE(loadConfig(cfgPath, in));
    EXPECT_EQ(in.uiLanguage, std::string("tr"));
    EXPECT_EQ(in.sourceLanguages.size(), static_cast<size_t>(3));
    EXPECT_EQ(in.sourceLanguages[0], std::string("en"));
    EXPECT_EQ(in.sourceLanguages[1], std::string("zh"));
    EXPECT_EQ(in.sourceLanguages[2], std::string("tr"));
    EXPECT_EQ(in.targetLanguage, std::string("Turkish"));
    EXPECT_TRUE(in.onboardingCompleted);
    EXPECT_TRUE(!in.historyEnabled);
    EXPECT_TRUE(in.dictionaries.empty());

    out.historyEnabled = true;
    EXPECT_TRUE(saveConfig(cfgPath, out));
    EXPECT_TRUE(loadConfig(cfgPath, in));
    EXPECT_TRUE(in.historyEnabled);

    std::wstring legacyPath = tmpDir + L"hoverdict_test_legacy_cfg.json";
    {
        std::ofstream ofs(fsPathFromWide(legacyPath), std::ios::binary);
        ofs << R"({"enabled":true,"target_language":"Simplified Chinese","dictionaries":["dicts/ecdict.hdict"]})";
    }
    AppConfig legacy;
    legacy.historyEnabled = false;
    EXPECT_TRUE(loadConfig(legacyPath, legacy));
    EXPECT_TRUE(legacy.onboardingCompleted);
    EXPECT_TRUE(legacy.historyEnabled);
    EXPECT_EQ(legacy.uiLanguage, std::string("auto"));

    removeFileIfExistsW(cfgPath);
    removeFileIfExistsW(legacyPath);

    // Coalesced AppServices::saveConfigAsync flushes the final config on stopWorkers() without evicting bgWorker_ tasks
    {
        std::wstring asyncCfgPath = tmpDir + L"hoverdict_test_coalesced_cfg.json";
        removeFileIfExistsW(asyncCfgPath);
        AppServices svc;
        svc.startWorkers();
        std::atomic<int> bgTasksRan{ 0 };
        for (int k = 0; k < 4; ++k) {
            svc.bgWorker().submit([&bgTasksRan](const std::atomic<bool>&) {
                platform::sleepMs(8);
                bgTasksRan.fetch_add(1, std::memory_order_acq_rel);
            });
        }
        for (int i = 1; i <= 45; ++i) {
            AppConfig c;
            c.captionPosX = 100 + i * 5;
            c.captionFontSize = 14 + (i % 10);
            svc.saveConfigAsync(asyncCfgPath, c);
        }
        const uint64_t bgDeadline = platform::monotonicMs() + 2000ULL;
        while (bgTasksRan.load(std::memory_order_acquire) < 4 && platform::monotonicMs() < bgDeadline) {
            platform::sleepMs(5);
        }
        svc.stopWorkers();
        EXPECT_EQ(bgTasksRan.load(std::memory_order_acquire), 4);
        AppConfig persisted;
        EXPECT_TRUE(loadConfig(asyncCfgPath, persisted));
        EXPECT_EQ(persisted.captionPosX, 100 + 45 * 5);
        EXPECT_EQ(persisted.captionFontSize, 14 + (45 % 10));
        removeFileIfExistsW(asyncCfgPath);
    }
}

void testStartupConfigAndRegistry() {
    AppConfig defCfg;
    EXPECT_TRUE(!defCfg.launchAtStartup);
    EXPECT_TRUE(!defCfg.startMinimized);

    std::wstring cfgPath = tempTestDirW() + L"hoverdict_test_startup_cfg.json";
    AppConfig out;
    out.launchAtStartup = true;
    out.startMinimized = true;
    EXPECT_TRUE(saveConfig(cfgPath, out));

    AppConfig in;
    EXPECT_TRUE(loadConfig(cfgPath, in));
    EXPECT_TRUE(in.launchAtStartup);
    EXPECT_TRUE(in.startMinimized);

    out.launchAtStartup = false;
    out.startMinimized = false;
    EXPECT_TRUE(saveConfig(cfgPath, out));
    EXPECT_TRUE(loadConfig(cfgPath, in));
    EXPECT_TRUE(!in.launchAtStartup);
    EXPECT_TRUE(!in.startMinimized);

    {
        std::ofstream ofs(fsPathFromWide(cfgPath), std::ios::binary | std::ios::trunc);
        ofs << R"({"enabled":true,"hold_ms":200})";
    }
    AppConfig legacy;
    legacy.launchAtStartup = false;
    legacy.startMinimized = false;
    EXPECT_TRUE(loadConfig(cfgPath, legacy));
    EXPECT_TRUE(!legacy.launchAtStartup);
    EXPECT_TRUE(!legacy.startMinimized);
    removeFileIfExistsW(cfgPath);

    EXPECT_EQ(buildStartupCommand(L"C:\\Program Files\\HoverDict\\HoverDict.exe"),
              std::wstring(L"\"C:\\Program Files\\HoverDict\\HoverDict.exe\""));
    EXPECT_EQ(buildStartupCommand(L"  \"C:\\Tools\\HoverDict.exe\"  "),
              std::wstring(L"\"C:\\Tools\\HoverDict.exe\""));
    EXPECT_EQ(buildStartupCommand(L"   "), std::wstring(L""));
    EXPECT_TRUE(!getCurrentExePathW().empty());

    EXPECT_TRUE(!resolveStartMinimized(false, false, false, false));
    EXPECT_TRUE(resolveStartMinimized(true, false, false, false));
    EXPECT_TRUE(resolveStartMinimized(false, true, false, false));
    EXPECT_TRUE(!resolveStartMinimized(true, false, true, false));
    EXPECT_TRUE(!resolveStartMinimized(true, false, false, true));
    EXPECT_TRUE(!resolveStartMinimized(false, true, false, true));

#ifdef _WIN32
    const wchar_t* testRunKey = L"Software\\HoverDict_UnitTest_Startup\\Run";
    const wchar_t* testAppKey = L"Software\\HoverDict_UnitTest_Startup\\Approved";
    const wchar_t* testVal = L"HoverDictTest";
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\HoverDict_UnitTest_Startup");

    std::string err;
    std::wstring readCmd;
    EXPECT_TRUE(!readStartupCommandFromReg(testRunKey, testVal, readCmd));
    EXPECT_TRUE(syncStartupRegistrationInReg(testRunKey, testAppKey, testVal, L"", false, false, &err));

    EXPECT_TRUE(syncStartupRegistrationInReg(
        testRunKey, testAppKey, testVal, L"C:\\Dir One\\HoverDict.exe", true, false, &err));
    EXPECT_TRUE(readStartupCommandFromReg(testRunKey, testVal, readCmd));
    EXPECT_EQ(readCmd, std::wstring(L"\"C:\\Dir One\\HoverDict.exe\""));

    EXPECT_TRUE(syncStartupRegistrationInReg(
        testRunKey, testAppKey, testVal, L"D:\\Moved\\HoverDict.exe", true, false, &err));
    EXPECT_TRUE(readStartupCommandFromReg(testRunKey, testVal, readCmd));
    EXPECT_EQ(readCmd, std::wstring(L"\"D:\\Moved\\HoverDict.exe\""));

    {
        HKEY hApp = nullptr;
        EXPECT_EQ(RegCreateKeyExW(HKEY_CURRENT_USER, testAppKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hApp, nullptr),
                  static_cast<LONG>(ERROR_SUCCESS));
        const BYTE disabledBlob[12] = { 0x03, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
        EXPECT_EQ(RegSetValueExW(hApp, testVal, 0, REG_BINARY, disabledBlob, sizeof(disabledBlob)),
                  static_cast<LONG>(ERROR_SUCCESS));
        RegCloseKey(hApp);
    }
    EXPECT_TRUE(syncStartupRegistrationInReg(
        testRunKey, testAppKey, testVal, L"D:\\Moved\\HoverDict.exe", true, false, &err));
    EXPECT_EQ(RegGetValueW(HKEY_CURRENT_USER, testAppKey, testVal, RRF_RT_ANY, nullptr, nullptr, nullptr),
              static_cast<LONG>(ERROR_SUCCESS));

    EXPECT_TRUE(syncStartupRegistrationInReg(
        testRunKey, testAppKey, testVal, L"D:\\Moved\\HoverDict.exe", true, true, &err));
    EXPECT_EQ(RegGetValueW(HKEY_CURRENT_USER, testAppKey, testVal, RRF_RT_ANY, nullptr, nullptr, nullptr),
              static_cast<LONG>(ERROR_FILE_NOT_FOUND));

    EXPECT_TRUE(syncStartupRegistrationInReg(testRunKey, testAppKey, testVal, L"", false, true, &err));
    EXPECT_TRUE(!readStartupCommandFromReg(testRunKey, testVal, readCmd));

    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\HoverDict_UnitTest_Startup");
#elif defined(__APPLE__)
    std::string plist = buildMacLaunchAgentPlist("com.hoverdict.app", "/Applications/HoverDict.app/Contents/MacOS/HoverDict");
    EXPECT_TRUE(plist.find("<string>com.hoverdict.app</string>") != std::string::npos);
    EXPECT_TRUE(plist.find("/Applications/HoverDict.app/Contents/MacOS/HoverDict") != std::string::npos);
    EXPECT_TRUE(plist.find("<key>RunAtLoad</key>") != std::string::npos);
#endif
}

void testVersionUpdaterAndRuntimeDownloader() {
    // 1. SemVer parsing & ordering
    SemVer v100 = SemVer::parse("1.0.0");
    SemVer v101 = SemVer::parse("v1.0.1");
    SemVer v110 = SemVer::parse("1.1.0");
    SemVer v200 = SemVer::parse("2.0.0+build42");
    SemVer vPre1 = SemVer::parse("1.1.0-alpha.1");
    SemVer vPre2 = SemVer::parse("1.1.0-beta.2");
    EXPECT_TRUE(v100.valid && v101.valid && v110.valid && v200.valid && vPre1.valid && vPre2.valid);
    EXPECT_TRUE(v100 < v101 && v101 < vPre1 && vPre1 < vPre2 && vPre2 < v110 && v110 < v200);
    EXPECT_EQ(v200.toString(), std::string("2.0.0"));
    EXPECT_TRUE(!SemVer::parse("not-a-ver").valid);
    EXPECT_TRUE(!SemVer::parse("1.0.0-").valid);

    // 2. FIPS 180-4 SHA-256 test vectors + file hashing
    EXPECT_EQ(sha256Hex(""), std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    EXPECT_EQ(sha256Hex("abc"), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    {
        std::string tmpHashFile = wideToUtf8(tempTestDirW() + L"hoverdict_sha256_test.bin");
        {
            std::ofstream ofs(fsPathFromUtf8(tmpHashFile), std::ios::binary | std::ios::trunc);
            ofs << "abc";
        }
        std::string fileDigest;
        EXPECT_TRUE(sha256FileUtf8(tmpHashFile, fileDigest));
        EXPECT_EQ(fileDigest, std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
        removeFileIfExistsUtf8(tmpHashFile);
    }

    // 3. Compiled version metadata & embedded 13-locale changelog
    const auto& vinfo = appVersionInfo();
    EXPECT_TRUE(SemVer::parse(vinfo.version).valid);
    EXPECT_TRUE(!vinfo.platformId.empty());
    EXPECT_TRUE(vinfo.manifestUrl.find("/releases/latest/download/update-manifest.json") != std::string::npos);

    auto embedded = parseReleasesJson(embeddedReleasesJson());
    EXPECT_TRUE(!embedded.empty());
    EXPECT_EQ(embedded[0].version, vinfo.version);
    for (size_t i = 0; i < kUiLangCount; ++i) {
        auto lines = embedded[0].highlightsFor(static_cast<UiLang>(i));
        EXPECT_TRUE(!lines.empty());
    }

    // 4. Update manifest parsing, multi-version selection, and i18n fallback
    const std::string sampleManifest = R"({
      "schema_version": 1,
      "version": "1.2.0",
      "tag": "v1.2.0",
      "published_at": "2026-12-20",
      "release_url": "https://github.com/zhangcx93/HoverDict/releases/tag/v1.2.0",
      "platforms": {
        "win-x64": {
          "update": { "url": "https://example.com/upd-win.tar.gz", "sha256": "deadbeef", "size": 1150000, "format": "tar.gz" },
          "full":   { "url": "https://example.com/full-win.zip", "sha256": "cafebabe", "size": 1200000, "format": "zip" }
        },
        "macos-arm64": {
          "update": { "url": "https://example.com/upd-mac.tar.gz", "sha256": "11223344", "size": 1350000, "format": "tar.gz" },
          "full":   { "url": "https://example.com/full-mac.dmg", "sha256": "55667788", "size": 1800000, "format": "dmg" }
        }
      },
      "releases": [
        { "version": "1.2.0", "date": "2026-12-20", "highlights": { "en": ["Feature B"], "zh-Hans": ["新功能 B"], "tr": ["Özellik B"] } },
        { "version": "1.1.0", "date": "2026-12-15", "highlights": { "en": ["Feature A"], "zh-Hans": ["新功能 A"] } },
        { "version": "1.0.0", "date": "2026-12-11", "highlights": { "en": ["Initial"] } }
      ]
    })";
    UpdateManifest parsed;
    std::string parseErr;
    EXPECT_TRUE(parseUpdateManifestJson(sampleManifest, "win-x64", parsed, parseErr));
    EXPECT_EQ(parsed.version, std::string("1.2.0"));
    EXPECT_EQ(parsed.updatePkg.url, std::string("https://example.com/upd-win.tar.gz"));
    EXPECT_EQ(parsed.updatePkg.sha256, std::string("deadbeef"));
    EXPECT_EQ(parsed.updatePkg.sizeBytes, static_cast<uint64_t>(1150000));
    EXPECT_EQ(parsed.fullPkg.format, std::string("zip"));

    auto newer = selectChangelogsForDisplay(parsed.releases, "1.0.0", true);
    EXPECT_EQ(newer.size(), static_cast<size_t>(2));
    EXPECT_EQ(newer[0].version, std::string("1.2.0"));
    EXPECT_EQ(newer[1].version, std::string("1.1.0"));
    EXPECT_EQ(newer[0].highlightsFor(UiLang::ZhHans)[0], std::string("\xE6\x96\xB0\xE5\x8A\x9F\xE8\x83\xBD B"));
    EXPECT_EQ(newer[0].highlightsFor(UiLang::ZhHant)[0], std::string("\xE6\x96\xB0\xE5\x8A\x9F\xE8\x83\xBD B")); // ZhHant -> ZhHans fallback
    EXPECT_EQ(newer[0].highlightsFor(UiLang::Ja)[0], std::string("Feature B")); // Missing Ja -> En fallback
    std::string formatted = formatLocalizedChangelogUtf8(newer, UiLang::En);
    EXPECT_TRUE(formatted.find("v1.2.0") != std::string::npos && formatted.find("Feature A") != std::string::npos);

    // 5. Config round-trip for auto_check_updates
    {
        std::wstring cfgPath = tempTestDirW() + L"hoverdict_upd_cfg_test.json";
        AppConfig c1;
        EXPECT_TRUE(c1.autoCheckUpdates);
        c1.autoCheckUpdates = false;
        EXPECT_TRUE(saveConfig(cfgPath, c1));
        AppConfig c2;
        EXPECT_TRUE(loadConfig(cfgPath, c2));
        EXPECT_TRUE(!c2.autoCheckUpdates);
        removeFileIfExistsW(cfgPath);
    }

    // 6. On-demand llama.cpp runtime path detection & selective archive staging
    EXPECT_TRUE(isDefaultManagedRuntimePath(""));
    EXPECT_TRUE(isDefaultManagedRuntimePath("runtime/llama-server.exe"));
    EXPECT_TRUE(isDefaultManagedRuntimePath("runtime\\llama-server"));
    EXPECT_TRUE(!isDefaultManagedRuntimePath("C:/custom/llama-server.exe"));
    EXPECT_TRUE(defaultLlamaRuntimeRelease("win-x64").archiveUrl.find("win-vulkan-x64.zip") != std::string::npos);
    EXPECT_TRUE(defaultLlamaRuntimeRelease("macos-arm64").archiveUrl.find("macos-arm64.tar.gz") != std::string::npos);
    EXPECT_TRUE(defaultLlamaRuntimeRelease("macos-x64").archiveUrl.find("macos-x64.tar.gz") != std::string::npos);

    {
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::path root = fsPathFromWide(tempTestDirW()) / "hoverdict_rt_stage_test";
        fs::remove_all(root, ec);
        fs::path nested = root / "extract" / "llama-b13146";
        fs::path dst = root / "runtime";
        fs::create_directories(nested, ec);

        auto touch = [](const fs::path& p, const char* data) {
            std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
            ofs << data;
        };
#ifdef _WIN32
        touch(nested / "llama-server.exe", "bin");
        touch(nested / "ggml.dll", "dll");
        touch(nested / "ggml-vulkan.dll", "vk");
        touch(nested / "llama-cli.exe", "unused");
        touch(nested / "llama-bench.exe", "unused");
#else
        touch(nested / "llama-server", "bin");
        touch(nested / "libllama.dylib", "dylib");
        touch(nested / "libggml-metal.so", "metal");
        touch(nested / "llama-cli", "unused");
#endif

        std::string rtErr;
        EXPECT_TRUE(installLlamaRuntimeFromExtractedDir(pathToUtf8(root / "extract"), pathToUtf8(dst), "b13146", rtErr));
#ifdef _WIN32
        EXPECT_TRUE(fs::is_regular_file(dst / "llama-server.exe", ec));
        EXPECT_TRUE(fs::is_regular_file(dst / "ggml.dll", ec));
        EXPECT_TRUE(fs::is_regular_file(dst / "ggml-vulkan.dll", ec));
        EXPECT_TRUE(!fs::exists(dst / "llama-cli.exe", ec));
        EXPECT_TRUE(!fs::exists(dst / "llama-bench.exe", ec));
#else
        EXPECT_TRUE(fs::is_regular_file(dst / "llama-server", ec));
        EXPECT_TRUE(fs::is_regular_file(dst / "libllama.dylib", ec));
        EXPECT_TRUE(fs::is_regular_file(dst / "libggml-metal.so", ec));
        EXPECT_TRUE(!fs::exists(dst / "llama-cli", ec));
#endif
        EXPECT_TRUE(fs::is_regular_file(dst / "runtime_version.txt", ec));
        fs::remove_all(root, ec);
    }

    // 7. Real detached self-updater execution (replaces target binary, preserves user data, cleans up staged dir)
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::path root = fsPathFromWide(tempTestDirW()) / "hoverdict selfupd [test]";
        fs::remove_all(root, ec);
        fs::path staged = root / "v9.9.9" / "staged";
        fs::path target = root / "install";
        fs::create_directories(staged, ec);
        fs::create_directories(target, ec);

#ifdef _WIN32
        const char* binName = "HoverDict.exe";
#else
        const char* binName = "HoverDict";
#endif
        auto writeFile = [](const fs::path& p, const std::string& data) {
            std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
            ofs << data;
        };
        auto readFile = [](const fs::path& p) {
            std::ifstream ifs(p, std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        };

        writeFile(target / binName, "OLD_BINARY_V100");
        writeFile(target / "config.json", "{\"keep\":true}");
        writeFile(staged / binName, "NEW_BINARY_V101");

        std::string updErr;
        EXPECT_TRUE(platform::launchDetachedSelfUpdate(
            pathToUtf8(staged), pathToUtf8(target), pathToUtf8(target / "no_relaunch_test.bin"), updErr, 0));

        // Wait up to 12s for the detached OS helper (PowerShell on Win / sh on macOS) to finish applying & cleanup.
        bool replaced = false;
        const uint64_t deadline = platform::monotonicMs() + 12000ULL;
        while (platform::monotonicMs() < deadline) {
            if (readFile(target / binName) == "NEW_BINARY_V101" && !fs::exists(staged, ec)) {
                replaced = true;
                break;
            }
            platform::sleepMs(100);
        }
        EXPECT_TRUE(replaced);
        EXPECT_EQ(readFile(target / binName), std::string("NEW_BINARY_V101"));
        EXPECT_EQ(readFile(target / "config.json"), std::string("{\"keep\":true}"));
        EXPECT_TRUE(!fs::exists(target / (std::string(binName) + ".update_bak"), ec));
        EXPECT_TRUE(!fs::exists(staged, ec));
        for (int i = 0; i < 15; ++i) {
            if (platform::cleanupSelfUpdateArtifacts()) break;
            platform::sleepMs(100);
        }
        EXPECT_TRUE(platform::cleanupSelfUpdateArtifacts());
        fs::remove_all(root, ec);
    }
}
