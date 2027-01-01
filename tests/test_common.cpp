#include "test_harness.h"
#include "common/cancel_signal.h"

#include "ai/ai_client.h"
#include "ai/runtime_downloader.h"
#include "app/app_services.h"
#include "common/async_download.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/i18n.h"
#include "common/i18n_internal.h"
#include "common/json_lite.h"
#include "common/key_codes.h"
#include "common/latest_worker.h"
#include "common/log.h"
#include "common/startup.h"
#include "common/types.h"
#include "common/updater.h"
#include "common/utf8.h"
#include "common/version.h"
#include "dict/dict_downloader.h"
#include "platform/mapped_file.h"
#include "platform/platform.h"
#include "platform/process.h"
#include "ui/reactive_kit.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

using namespace hoverdict;

void testJsonAndUtf8Invariants() {
    const std::string raw = R"({"word":"ephemeral","zh":"\u8f6c\u77ac\u5373\u901d","arr":[1,true,null,-3.5]})";
    JsonValue v;
    EXPECT_TRUE(JsonValue::parse(raw, v) && v.isObject());
    EXPECT_EQ(v.get("word").asString(), std::string("ephemeral"));
    EXPECT_EQ(v.get("zh").asString(), std::string("\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D"));
    EXPECT_EQ(v.get("arr").asArray().size(), static_cast<size_t>(4));
    EXPECT_EQ(v.get("arr").asArray()[0].asInt(), 1);
    EXPECT_TRUE(v.get("arr").asArray()[1].asBool() && v.get("arr").asArray()[2].isNull());
    EXPECT_NEAR(v.get("arr").asArray()[3].asDouble(), -3.5, 1e-6);

    JsonValue roundtrip;
    EXPECT_TRUE(JsonValue::parse(v.dump(2), roundtrip));
    EXPECT_EQ(roundtrip.get("zh").asString(), v.get("zh").asString());

    // Portable UTF-8 <-> wide / UTF-16LE / UTF-16 span round-trip (including supplementary-plane emoji)
    const std::string mixed = "Hi \xE6\xB5\x8B\xE8\xAF\x95 \xF0\x9F\x9A\x80!"; // "Hi 测试 🚀!"
    EXPECT_EQ(wideToUtf8(utf8ToWide(mixed)), mixed);
    const auto u16le = utf8ToUtf16LeBytes(mixed);
    EXPECT_EQ(utf16LeToUtf8(u16le.data(), u16le.size()), mixed);
    uint32_t s16 = 0, l16 = 0;
    utf8SpanToUtf16Span(mixed, 10, 4, s16, l16); // 🚀 is 4 UTF-8 bytes -> 2 UTF-16 code units
    EXPECT_TRUE(s16 == 6u && l16 == 2u);

    // Reject overlongs, UTF-16 surrogates, truncated sequences, and >U+10FFFF with exact UTF-16 span parity
    const std::string badSeqs[] = {
        std::string("\xC0\x80", 2),           std::string("\xE0\x80\x80", 3),
        std::string("\xED\xA0\x80", 3),       std::string("\xF0\x80\x80\x80", 4),
        std::string("\xF5\x80\x80\x80", 4),   std::string("A\xF5\x80\x80\x80Z", 6),
        std::string("\xE6\xB5", 2),           std::string("\xF0\x9F\x9A", 3)
    };
    for (const auto& bad : badSeqs) {
        size_t p = 0;
        const uint32_t firstCp = decodeUtf8Codepoint(bad, p);
        if (bad[0] != 'A') EXPECT_EQ(firstCp, 0xFFFDu);
        const auto u16Bytes = utf8ToUtf16LeBytes(bad);
        uint32_t st16 = 0, len16 = 0;
        utf8SpanToUtf16Span(bad, 0, bad.size(), st16, len16);
        EXPECT_TRUE(st16 == 0u && u16Bytes.size() == static_cast<size_t>(len16) * 2u);
        if constexpr (sizeof(wchar_t) == 2) {
            EXPECT_EQ(utf8ToWide(bad).size(), static_cast<size_t>(len16));
        }
    }

    const uint8_t unpairedLe[] = { 0x00, 0xD8, 'X', 0x00 };
    EXPECT_EQ(utf16LeToUtf8(unpairedLe, sizeof(unpairedLe)), std::string("\xEF\xBF\xBDX"));
    if constexpr (sizeof(wchar_t) == 2) {
        std::wstring unpairedW{ static_cast<wchar_t>(0xD800), L'Y' };
        EXPECT_EQ(wideToUtf8(unpairedW), std::string("\xEF\xBF\xBDY"));
    }

    // collapseSpacesUtf8 and truncateUtf8Bytes never slice multi-byte UTF-8 sequences mid-codepoint
    const std::string cjkEmoji = "Hi   \xE6\xB5\x8B\xE8\xAF\x95 \xF0\x9F\x9A\x80";
    EXPECT_EQ(collapseSpacesUtf8(cjkEmoji, true, 4), std::string("Hi"));
    EXPECT_EQ(collapseSpacesUtf8(cjkEmoji, true, 5), std::string("Hi"));
    EXPECT_EQ(collapseSpacesUtf8(cjkEmoji, true, 6), std::string("Hi \xE6\xB5\x8B"));
    EXPECT_EQ(collapseSpacesUtf8(cjkEmoji, true, 11), std::string("Hi \xE6\xB5\x8B\xE8\xAF\x95"));
    EXPECT_EQ(collapseSpacesUtf8(cjkEmoji, true, 14), std::string("Hi \xE6\xB5\x8B\xE8\xAF\x95 \xF0\x9F\x9A\x80"));
    for (size_t cut = 0; cut <= mixed.size(); ++cut) {
        const std::string trunc = truncateUtf8Bytes(mixed, cut);
        EXPECT_TRUE(trunc.size() <= cut);
        for (size_t pos = 0; pos < trunc.size(); ) EXPECT_NE(decodeUtf8Codepoint(trunc, pos), 0xFFFDu);
    }

    // Unicode case-folding (Polish/Czech/German/Cyrillic/Turkish) & ASCII prefix matching
    EXPECT_TRUE(isUnicodeUpperCp(0x0141) && !isUnicodeUpperCp(0x0142));
    EXPECT_TRUE(isUnicodeUpperCp(0x0179) && !isUnicodeUpperCp(0x017A));
    EXPECT_TRUE(isUnicodeUpperCp(0x017B) && !isUnicodeUpperCp(0x017C));
    EXPECT_TRUE(isUnicodeUpperCp(0x017D) && !isUnicodeUpperCp(0x017E) && isUnicodeUpperCp(0x1E9E));
    EXPECT_EQ(toLowerUtf8("\xC5\x81\xC3\xB3" "d\xC5\xBA \xC5\xBB\xC3\xB3\xC5\x82w"),
              std::string("\xC5\x82\xC3\xB3" "d\xC5\xBA \xC5\xBC\xC3\xB3\xC5\x82w"));
    EXPECT_EQ(toLowerUtf8("I\xC5\x9F\xC4\xB1k \xC4\xB0stanbul", true),
              std::string("\xC4\xB1\xC5\x9F\xC4\xB1k istanbul"));
    EXPECT_TRUE(asciiStartsWithIgnoreCase("TOPIC: Quantum Mechanics", "topic:"));
    EXPECT_TRUE(asciiStartsWithIgnoreCase("GLOSSARY: a=b", "GLOSSARY:"));
    EXPECT_FALSE(asciiStartsWithIgnoreCase("TOP", "topic:") || asciiStartsWithIgnoreCase("ASR_HINT:", "ASR:"));
}

void testPlatformAndAsyncPrimitives() {
    const uint64_t t0 = platform::monotonicMs(), t1 = platform::monotonicMs();
    EXPECT_TRUE(t0 > 0 && t1 >= t0);
    EXPECT_EQ(platform::toSimplifiedChineseCodepoint(0x6642u), 0x65F6u);
    EXPECT_EQ(platform::toSimplifiedChineseCodepoint('A'), static_cast<uint32_t>('A'));

    const std::wstring tmpMap = tempTestDirW() + L"hoverdict_test_mmap.bin";
    const std::string payload = "HoverDict-MappedFile-CrossPlatform-Test-Payload-1234567890";
    {
        std::ofstream ofs(fsPathFromWide(tmpMap), std::ios::binary | std::ios::trunc);
        ofs.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    }
    {
        platform::MappedFile mf;
        EXPECT_TRUE(mf.open(wideToUtf8(tmpMap)) && mf.isOpen());
        EXPECT_EQ(mf.size(), static_cast<uint64_t>(payload.size()));
        EXPECT_EQ(std::string(reinterpret_cast<const char*>(mf.data()), static_cast<size_t>(mf.size())), payload);
        mf.close();
        EXPECT_FALSE(mf.isOpen());
    }
    removeFileIfExistsW(tmpMap);

    struct TestSnap { bool active = false; int progress = 0; };
    AsyncDownloadSlot<TestSnap> slot;
    int settingsNotifies = 0, modalNotifies = 0, lastSettingsProg = -1;
    const uint64_t settingsTok = slot.addObserver([&](const TestSnap& s) {
        ++settingsNotifies;
        lastSettingsProg = s.progress;
    });
    const uint64_t modalTok = slot.addObserver([&](const TestSnap&) { ++modalNotifies; });
    EXPECT_TRUE(settingsTok != 0 && modalTok != 0 && settingsTok != modalTok);
    slot.update([](TestSnap& s) { s.progress = 42; });
    EXPECT_TRUE(settingsNotifies == 1 && modalNotifies == 1 && lastSettingsProg == 42);

    slot.removeObserver(modalTok);
    slot.update([](TestSnap& s) { s.progress = 100; });
    EXPECT_TRUE(settingsNotifies == 2 && modalNotifies == 1 && lastSettingsProg == 100);
    slot.removeObserver(settingsTok);

    UpdateManager upd;
    const uint64_t u1 = upd.addObserver([](const UpdateSnapshot&) {});
    const uint64_t u2 = upd.addObserver([](const UpdateSnapshot&) {});
    EXPECT_TRUE(u1 != 0 && u2 != 0 && u1 != u2);
    upd.removeObserver(u2);
    upd.removeObserver(u1);

    auto waitUntil = [](const std::function<bool()>& pred, uint64_t timeoutMs = 2500ULL) {
        const uint64_t deadline = platform::monotonicMs() + timeoutMs;
        while (platform::monotonicMs() < deadline) {
            if (pred()) return true;
            platform::sleepMs(5);
        }
        return pred();
    };

    // AsyncDownloadSlot: thread-safe assignment + opportunistic reap of finished worker
    {
        std::atomic<bool> doneFlag{ false };
        EXPECT_TRUE(slot.start(nullptr,
            [](TestSnap& s) { s.progress = 10; },
            [&](std::atomic<bool>&) {
                slot.update([](TestSnap& s) { s.progress = 100; s.active = false; });
                doneFlag.store(true, std::memory_order_release);
            }));
        EXPECT_TRUE(waitUntil([&]() { return doneFlag.load(std::memory_order_acquire) && !slot.isActive(); }));
        EXPECT_EQ(slot.snapshot().progress, 100);
        slot.cancelAndJoin();
    }

    // LatestSlotWorker: lazy start, latest-slot coalescing, 40ms auto-retirement, respawn, and flushAndStop()
    {
        LatestSlotWorker<int> worker;
        std::mutex m;
        std::condition_variable cv;
        bool holdGate = true;
        bool inFirstJob = false;
        std::vector<int> executed;

        worker.start([&](int& job, const std::atomic<bool>&) {
            std::unique_lock<std::mutex> lk(m);
            if (job == 0) {
                inFirstJob = true;
                cv.notify_all();
                cv.wait_for(lk, std::chrono::milliseconds(2000), [&]() { return !holdGate; });
            }
            executed.push_back(job);
            cv.notify_all();
        }, false, true, 15);
        EXPECT_TRUE(worker.isRunning() && !worker.isWorkerActiveForTest());

        worker.submit(0);
        {
            std::unique_lock<std::mutex> lk(m);
            EXPECT_TRUE(cv.wait_for(lk, std::chrono::milliseconds(2000), [&]() { return inFirstJob; }));
        }
        EXPECT_TRUE(worker.isWorkerActiveForTest());
        for (int v = 1; v <= 5; ++v) worker.submit(v);
        {
            std::lock_guard<std::mutex> lk(m);
            holdGate = false;
        }
        cv.notify_all();
        {
            std::unique_lock<std::mutex> lk(m);
            EXPECT_TRUE(cv.wait_for(lk, std::chrono::milliseconds(2000), [&]() { return executed.size() == 2; }));
        }
        EXPECT_EQ(executed, (std::vector<int>{ 0, 5 }));
        EXPECT_TRUE(waitUntil([&]() { return !worker.isWorkerActiveForTest(); }));
        EXPECT_TRUE(worker.isRunning());

        // Respawn seamlessly after idle retirement
        worker.submit(42);
        {
            std::unique_lock<std::mutex> lk(m);
            EXPECT_TRUE(cv.wait_for(lk, std::chrono::milliseconds(2000), [&]() { return executed.size() == 3; }));
        }
        EXPECT_EQ(executed.back(), 42);

        // flushAndStop() guarantees pending job runs before stop completes
        {
            std::lock_guard<std::mutex> lk(m);
            holdGate = true;
            inFirstJob = false;
        }
        worker.submit(0);
        {
            std::unique_lock<std::mutex> lk(m);
            EXPECT_TRUE(cv.wait_for(lk, std::chrono::milliseconds(2000), [&]() { return inFirstJob; }));
        }
        worker.submit(99);
        {
            std::lock_guard<std::mutex> lk(m);
            holdGate = false;
        }
        cv.notify_all();
        worker.flushAndStop();
        EXPECT_FALSE(worker.isRunning() || worker.isWorkerActiveForTest());
        EXPECT_EQ(executed.back(), 99);
    }

    // BoundedTaskWorker: lazy start, chained task submission, 15ms auto-retirement, and respawn
    {
        BoundedTaskWorker bw(8);
        bw.start(15);
        EXPECT_FALSE(bw.isWorkerActiveForTest());

        std::mutex m;
        std::condition_variable cv;
        std::vector<int> order;
        auto pushVal = [&](int v) {
            std::lock_guard<std::mutex> lk(m);
            order.push_back(v);
            cv.notify_all();
        };

        bw.submit([&](const std::atomic<bool>&) {
            pushVal(1);
            bw.submit([&](const std::atomic<bool>&) { pushVal(2); });
        });
        {
            std::unique_lock<std::mutex> lk(m);
            EXPECT_TRUE(cv.wait_for(lk, std::chrono::milliseconds(2000), [&]() { return order.size() == 2; }));
        }
        EXPECT_EQ(order, (std::vector<int>{ 1, 2 }));
        EXPECT_TRUE(waitUntil([&]() { return !bw.isWorkerActiveForTest(); }));

        bw.submit([&](const std::atomic<bool>&) { pushVal(3); });
        {
            std::unique_lock<std::mutex> lk(m);
            EXPECT_TRUE(cv.wait_for(lk, std::chrono::milliseconds(2000), [&]() { return order.size() == 3; }));
        }
        EXPECT_EQ(order.back(), 3);
        bw.stop();
        EXPECT_FALSE(bw.isWorkerActiveForTest());
    }

    // Logger: lazy writer start, 40ms idle auto-retirement, respawn on subsequent log(), and post-shutdown guard
    {
        const std::wstring tmpLog = tempTestDirW() + L"hoverdict_test_lazy_logger.log";
        removeFileIfExistsW(tmpLog);
        Logger testLog;
        testLog.setIdleTimeoutForTest(15);
        testLog.init(tmpLog);
        EXPECT_FALSE(testLog.isWriterActiveForTest());

        testLog.log("INFO", "first-lazy-entry");
        EXPECT_TRUE(waitUntil([&]() { return !testLog.isWriterActiveForTest(); }));

        auto readLog = [&]() {
            std::ifstream ifs(fsPathFromWide(tmpLog), std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        };
        EXPECT_TRUE(readLog().find("first-lazy-entry") != std::string::npos);

        testLog.log("INFO", "respawned-entry");
        EXPECT_TRUE(waitUntil([&]() { return !testLog.isWriterActiveForTest(); }));
        testLog.shutdown();
        testLog.log("WARN", "ignored-after-shutdown");
        EXPECT_FALSE(testLog.isWriterActiveForTest());

        const std::string finalLog = readLog();
        EXPECT_TRUE(finalLog.find("respawned-entry") != std::string::npos);
        EXPECT_TRUE(finalLog.find("ignored-after-shutdown") == std::string::npos);
        removeFileIfExistsW(tmpLog);
    }
}

void testI18nFullCatalogInvariants() {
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

    auto placeholderMask = [](const char* s) -> uint8_t {
        if (!s) return 0;
        const std::string_view sv(s);
        uint8_t mask = 0;
        if (sv.find("{0}") != std::string_view::npos) mask |= 1u;
        if (sv.find("{1}") != std::string_view::npos) mask |= 2u;
        if (sv.find("{2}") != std::string_view::npos) mask |= 4u;
        return mask;
    };
    const size_t totalKeys = static_cast<size_t>(StrId::Count);
    EXPECT_TRUE(totalKeys >= 300);
    int catalogViolations = 0;
    for (size_t idx = 0; idx < totalKeys; ++idx) {
        const StrId id = static_cast<StrId>(idx);
        const char* en = trUtf8(UiLang::En, id);
        if (!en || en[0] == '\0') { ++catalogViolations; continue; }
        const uint8_t enMask = placeholderMask(en);
        for (size_t li = 0; li < kUiLangCount; ++li) {
            const UiLang lang = static_cast<UiLang>(li);
            const char* s = trUtf8(lang, id);
            if (!s || s[0] == '\0' || trW(lang, id).empty() || placeholderMask(s) != enMask) {
                std::cerr << "[FAIL] i18n catalog/placeholder violation at StrId(" << idx << ") lang=" << li << "\n";
                ++catalogViolations;
            }
        }
    }
    EXPECT_EQ(catalogViolations, 0);

    struct LangPair { const char* code; UiLang expected; };
    const LangPair kLangPairs[] = {
        { "en-US", UiLang::En },     { "zh-CN", UiLang::ZhHans }, { "zh-Hans", UiLang::ZhHans },
        { "zh-TW", UiLang::ZhHant }, { "tr-TR", UiLang::Tr },     { "ar-SA", UiLang::Ar },
        { "ja-JP", UiLang::Ja },     { "ko-KR", UiLang::Ko },     { "de-DE", UiLang::De },
        { "fr-FR", UiLang::Fr },     { "es-ES", UiLang::Es },     { "ru-RU", UiLang::Ru },
        { "pt-BR", UiLang::Pt },     { "it-IT", UiLang::It }
    };
    for (const auto& lp : kLangPairs) EXPECT_EQ(parseUiLanguageCode(lp.code), lp.expected);
    EXPECT_EQ(trFmtW(UiLang::En, StrId::MainHoverActiveFmt, L"Ctrl + Alt", L"200"),
              std::wstring(L"Hover: Ctrl + Alt \x00B7 200ms"));

    AppConfig fresh;
    applyFreshInstallLanguageDefaults(fresh);
    EXPECT_TRUE(fresh.uiLanguage == "auto" && !fresh.onboardingCompleted);
    EXPECT_TRUE(!fresh.sourceLanguages.empty() && !fresh.targetLanguage.empty());
    EXPECT_EQ(defaultTargetLanguageForUiLang(UiLang::ZhHans), std::string("Simplified Chinese"));
    EXPECT_EQ(defaultTargetLanguageForUiLang(UiLang::Tr), std::string("Turkish"));
    EXPECT_EQ(defaultTargetLanguageForUiLang(UiLang::En), std::string("English"));
    const auto trSources = defaultSourceLanguagesForUiLang(UiLang::Tr);
    EXPECT_TRUE(!trSources.empty() && trSources[0] == "en");

    EXPECT_EQ(localizedDictLanguageName(UiLang::En, "tr"), utf8ToWide("Turkish (T\xC3\xBCrk\xC3\xA7" "e)"));
    EXPECT_EQ(localizedDictLanguageName(UiLang::En, "fr"), utf8ToWide("French (Fran\xC3\xA7" "ais)"));
    EXPECT_EQ(localizedDictLanguageName(UiLang::En, "cs"), utf8ToWide("Czech (\xC4\x8C" "e\xC5\xA1tina)"));
    EXPECT_EQ(localizedDictLanguageName(UiLang::Tr, "tr"), utf8ToWide("T\xC3\xBCrk\xC3\xA7" "e"));
    EXPECT_EQ(localizedDictLanguageName(UiLang::Tr, "cs"), utf8ToWide("\xC3\x87" "ek\xC3\xA7" "e (Czech)"));
    EXPECT_EQ(localizedDictLanguageName(UiLang::Tr, "he"), utf8ToWide("\xC4\xB0" "branice (Hebrew)"));
    EXPECT_TRUE(localizedDictLanguageName(UiLang::ZhHans, "tr").find(L"\x571F\x8033\x5176") != std::wstring::npos);

    const char* kAllFreeDictCodes[] = {
        "afr", "ara", "ast", "bre", "bul", "cat", "ces", "ckb", "cym", "dan", "deu", "ell",
        "eng", "epo", "est", "fin", "fra", "gla", "gle", "hin", "hrv", "hun", "ind", "isl",
        "ita", "jpn", "kha", "kmr", "kur", "lat", "lit", "mkd", "mlg", "nld", "nno", "nob",
        "nor", "oci", "pol", "por", "rom", "rus", "san", "slk", "slv", "spa", "srp", "swe",
        "swh", "tur", "wol", "zho"
    };
    for (const char* c3 : kAllFreeDictCodes) {
        const std::string sc = iso639_3ToShortCode(c3);
        for (UiLang ul : { UiLang::En, UiLang::ZhHans, UiLang::Tr }) {
            const std::wstring lbl = localizedDictLanguageName(ul, sc);
            EXPECT_TRUE(lbl.size() > 1);
            for (wchar_t ch : lbl) {
                const uint32_t cp = static_cast<uint32_t>(ch);
                const bool garbled = (cp >= 0x0E00 && cp <= 0x0E7F) || (cp >= 0x0C00 && cp <= 0x0C7F) ||
                                     (cp >= 0x10A0 && cp <= 0x10FF) || (cp >= 0x1200 && cp <= 0x137F);
                EXPECT_FALSE(garbled);
            }
        }
    }
    EXPECT_NE(localizedModelTierBadge(UiLang::ZhHans, "qwen3.5-9b-q4_k_m", "Recommended"), std::wstring(L"Recommended"));
    EXPECT_NE(localizedModelSummary(UiLang::ZhHans, "hy-mt3-7b-q4_k_m", "fallback"), std::wstring(L"fallback"));
    EXPECT_NE(localizedModelTierBadge(UiLang::Tr, "qwen3.5-9b-q4_k_m", "Recommended"), std::wstring(L"Recommended"));
}

namespace {

void verifyCloudProfileIsolationAndMigration(const std::wstring& tmpDir) {
    // 1. Fresh default AppConfig round-trip preserves exact equality (in == out)
    const std::wstring freshPath = tmpDir + L"hoverdict_test_fresh_roundtrip_cfg.json";
    removeFileIfExistsW(freshPath);
    AppConfig freshIn, freshOut;
    EXPECT_TRUE(saveConfig(freshPath, freshIn) && loadConfig(freshPath, freshOut));
    EXPECT_EQ(freshIn, freshOut);
    removeFileIfExistsW(freshPath);

    // 2. Configure all 4 cloud profiles, switch across all 4 modes, and round-trip saveConfig -> loadConfig
    AppConfig cfg;
    cfg.ai.enabled = true;
    cfg.ai.provider = "cloud_api";
    cfg.ai.mode = "openai_api";

    activateCloudProfile(cfg, CloudApiMode::GeminiOfficial);
    cfg.ai.cloudApiKey = "AIzaSyTestGem";
    applyOfficialCloudTranslateOption(cfg, CloudApiMode::GeminiOfficial, 2); // gemini-4-live-translate
    EXPECT_TRUE(cfg.captionUseLiveTranslate);
    EXPECT_EQ(cfg.ai.geminiTranslateOption, std::string("gemini-4-live-translate"));

    switchCloudProfile(cfg, CloudApiMode::GeminiOfficial, CloudApiMode::BailianOfficial);
    EXPECT_TRUE(cfg.ai.cloudApiKey.empty() && !cfg.captionUseLiveTranslate);
    cfg.ai.cloudApiKey = "sk-ws-TestBailian";
    applyOfficialCloudTranslateOption(cfg, CloudApiMode::BailianOfficial, 1); // qwen4-35b-a3b (non-default slot)
    EXPECT_EQ(cfg.ai.bailianTranslateOption, std::string("qwen4-35b-a3b"));

    switchCloudProfile(cfg, CloudApiMode::BailianOfficial, CloudApiMode::OpenAiOfficial);
    EXPECT_TRUE(cfg.ai.cloudApiKey.empty() && !cfg.captionUseLiveTranslate);
    cfg.ai.cloudApiKey = "sk-proj-TestOai";

    switchCloudProfile(cfg, CloudApiMode::OpenAiOfficial, CloudApiMode::Custom);
    EXPECT_TRUE(cfg.ai.cloudApiKey.empty() && !cfg.captionUseLiveTranslate);
    cfg.ai.cloudEndpoint = "https://api.deepseek.com/v1/chat/completions";
    cfg.ai.cloudModel = "deepseek-chat";
    cfg.ai.cloudApiKey = "sk-custom-TestKey000";
    cfg.ai.cloudFastPipeline = true;
    cfg.ai.cloudTranslateModel = "deepseek-chat";
    cfg.ai.cloudDecisionModel = "deepseek-reasoner";

    auto expectAllFourSlotsIntact = [](const AppConfig& c) {
        EXPECT_EQ(c.ai.geminiApiKey, std::string("AIzaSyTestGem"));
        EXPECT_EQ(c.ai.geminiTranslateOption, std::string("gemini-4-live-translate"));
        EXPECT_EQ(c.ai.bailianApiKey, std::string("sk-ws-TestBailian"));
        EXPECT_EQ(c.ai.bailianTranslateOption, std::string("qwen4-35b-a3b"));
        EXPECT_EQ(c.ai.openaiApiKey, std::string("sk-proj-TestOai"));
        EXPECT_EQ(c.ai.customCloudEndpoint, std::string("https://api.deepseek.com/v1/chat/completions"));
        EXPECT_EQ(c.ai.customCloudModel, std::string("deepseek-chat"));
        EXPECT_EQ(c.ai.customCloudApiKey, std::string("sk-custom-TestKey000"));
        EXPECT_TRUE(c.ai.customCloudFastPipeline);
        EXPECT_EQ(c.ai.customCloudTranslateModel, std::string("deepseek-chat"));
        EXPECT_EQ(c.ai.customCloudDecisionModel, std::string("deepseek-reasoner"));
        EXPECT_EQ(cloudApiKeyForMode(c.ai, CloudApiMode::GeminiOfficial), std::string("AIzaSyTestGem"));
        EXPECT_EQ(cloudApiKeyForMode(c.ai, CloudApiMode::BailianOfficial), std::string("sk-ws-TestBailian"));
        EXPECT_EQ(cloudApiKeyForMode(c.ai, CloudApiMode::OpenAiOfficial), std::string("sk-proj-TestOai"));
        EXPECT_EQ(cloudApiKeyForMode(c.ai, CloudApiMode::Custom), std::string("sk-custom-TestKey000"));
    };

    const std::wstring isoPath = tmpDir + L"hoverdict_test_cloud_profiles_cfg.json";
    const CloudApiMode kOrder[] = {
        CloudApiMode::GeminiOfficial, CloudApiMode::Custom, CloudApiMode::BailianOfficial,
        CloudApiMode::OpenAiOfficial, CloudApiMode::BailianOfficial, CloudApiMode::GeminiOfficial
    };
    CloudApiMode cur = CloudApiMode::Custom;
    for (CloudApiMode next : kOrder) {
        switchCloudProfile(cfg, cur, next);
        cur = next;
        expectAllFourSlotsIntact(cfg);
        EXPECT_TRUE(saveConfig(isoPath, cfg));
        AppConfig loaded;
        EXPECT_TRUE(loadConfig(isoPath, loaded));
        EXPECT_EQ(loaded, cfg);
        expectAllFourSlotsIntact(loaded);
        if (next == CloudApiMode::GeminiOfficial) {
            EXPECT_TRUE(loaded.ai.cloudApiKey == "AIzaSyTestGem" && loaded.ai.cloudFastPipeline && loaded.captionUseLiveTranslate);
        } else if (next == CloudApiMode::BailianOfficial) {
            EXPECT_TRUE(loaded.ai.cloudApiKey == "sk-ws-TestBailian" && loaded.ai.cloudFastPipeline && !loaded.captionUseLiveTranslate);
        } else if (next == CloudApiMode::OpenAiOfficial) {
            EXPECT_TRUE(loaded.ai.cloudApiKey == "sk-proj-TestOai" && !loaded.ai.cloudFastPipeline && !loaded.captionUseLiveTranslate);
        } else {
            EXPECT_TRUE(loaded.ai.cloudApiKey == "sk-custom-TestKey000" && loaded.ai.cloudFastPipeline && !loaded.captionUseLiveTranslate);
        }
    }
    removeFileIfExistsW(isoPath);

    // 3. Legacy config.json auto-healing migration (syncCloudProfilesOnLoad)
    const std::wstring migPath = tmpDir + L"hoverdict_test_cloud_legacy_mig.json";
    {
        std::ofstream ofs(fsPathFromWide(migPath), std::ios::binary | std::ios::trunc);
        ofs << R"({"ai":{"enabled":true,"provider":"cloud_api","mode":"openai_api","cloud_api_mode":"gemini","cloud_api_key":"sk-ws-LegacyBailian"}})";
    }
    AppConfig migBailian;
    EXPECT_TRUE(loadConfig(migPath, migBailian));
    EXPECT_EQ(migBailian.ai.bailianApiKey, std::string("sk-ws-LegacyBailian"));
    EXPECT_TRUE(migBailian.ai.geminiApiKey.empty() && migBailian.ai.cloudApiKey.empty());
    switchCloudProfile(migBailian, CloudApiMode::GeminiOfficial, CloudApiMode::BailianOfficial);
    EXPECT_EQ(migBailian.ai.cloudApiKey, std::string("sk-ws-LegacyBailian"));

    {
        std::ofstream ofs(fsPathFromWide(migPath), std::ios::binary | std::ios::trunc);
        ofs << R"({"ai":{"enabled":true,"provider":"cloud_api","mode":"openai_api","cloud_api_mode":"gemini","cloud_api_key":"AIzaLegacyGem"}})";
    }
    AppConfig migGem;
    EXPECT_TRUE(loadConfig(migPath, migGem));
    EXPECT_EQ(migGem.ai.geminiApiKey, std::string("AIzaLegacyGem"));
    EXPECT_EQ(migGem.ai.cloudApiKey, std::string("AIzaLegacyGem"));
    EXPECT_TRUE(migGem.ai.bailianApiKey.empty() && migGem.ai.openaiApiKey.empty());

    {
        std::ofstream ofs(fsPathFromWide(migPath), std::ios::binary | std::ios::trunc);
        ofs << R"({"ai":{"enabled":true,"provider":"cloud_api","mode":"openai_api","cloud_api_mode":"bailian","cloud_api_key":"AIzaMisplacedGem"}})";
    }
    AppConfig migBailianWithGem;
    EXPECT_TRUE(loadConfig(migPath, migBailianWithGem));
    EXPECT_EQ(migBailianWithGem.ai.geminiApiKey, std::string("AIzaMisplacedGem"));
    EXPECT_TRUE(migBailianWithGem.ai.bailianApiKey.empty() && migBailianWithGem.ai.cloudApiKey.empty());
    removeFileIfExistsW(migPath);
}

} // namespace

void testConfigSerializationAndMigration() {
    EXPECT_EQ(keyNameToVk("cmd"), KeyCode::Super);
    EXPECT_EQ(keyNameToVk("command"), KeyCode::Super);
    EXPECT_EQ(keyNameToVk("option"), KeyCode::Alt);
    EXPECT_EQ(keyNameToVk("opt"), KeyCode::Alt);
    EXPECT_EQ(keyNameToVk("lbutton"), KeyCode::LButton);
    EXPECT_EQ(vkToKeyName(KeyCode::LButton), std::string("LButton"));

    AppConfig defCfg;
    EXPECT_EQ(formatShortcut(defCfg.shortcutVks), std::string("Ctrl+Shift+Alt"));
    EXPECT_EQ(formatShortcut(defCfg.paragraphShortcutVks), std::string("Ctrl+Shift+Q"));
    EXPECT_TRUE(defCfg.shouldPrefetchOnPress() && defCfg.paragraphTranslateEnabled);
    EXPECT_TRUE(defCfg.highlightPickedWord && defCfg.autoCheckUpdates);
    EXPECT_FALSE(defCfg.launchAtStartup || defCfg.startMinimized);

    AppConfig singleKeyCfg = defCfg;
    singleKeyCfg.shortcutVks = { KeyCode::Control };
    EXPECT_FALSE(singleKeyCfg.shouldPrefetchOnPress());
    singleKeyCfg.prefetchMode = "on";
    EXPECT_TRUE(singleKeyCfg.shouldPrefetchOnPress());

    {
        AppConfig aiCfg;
        aiCfg.ai.enabled = true; aiCfg.ai.provider = "builtin_local";
        aiCfg.ai.managedLlama.modelPath.clear(); aiCfg.ai.managedLlama.autoStart = false;
        aiCfg.ai.managedLlama.port = 59997;
        EXPECT_FALSE(isAiEffectivelyConfigured(aiCfg));
        aiCfg.ai.provider = "off"; aiCfg.ai.enabled = false;
        EXPECT_FALSE(isAiEffectivelyConfigured(aiCfg));
        aiCfg.ai.enabled = true; aiCfg.ai.provider = "cloud_api";
        aiCfg.ai.cloudEndpoint = "https://api.openai.com/v1/chat/completions";
        aiCfg.ai.cloudModel = "gpt-4o-mini";
        EXPECT_TRUE(isAiEffectivelyConfigured(aiCfg));
    }

    const std::wstring tmpDir = tempTestDirW();
    const std::wstring cfgPath = tmpDir + L"hoverdict_test_unified_cfg.json";
    removeFileIfExistsW(cfgPath);
    removeFileIfExistsW(cfgPath + L".tmp");

    AppConfig out;
    out.holdMs = 245; out.uiLanguage = "tr"; out.targetLanguage = "Turkish";
    out.sourceLanguages = { "en", "zh", "tr" };
    out.onboardingCompleted = true; out.historyEnabled = false;
    out.launchAtStartup = true; out.startMinimized = true; out.runAsAdmin = true;
    out.autoCheckUpdates = false; out.highlightPickedWord = false;
    out.trackpadLookupGesture = "three_finger_tap";
    out.paragraphTranslateEnabled = true;
    out.paragraphDragVks = { KeyCode::Alt, KeyCode::RButton };
    out.paragraphShortcutVks = { KeyCode::F8 };
    out.dictionaries.clear();
    EXPECT_TRUE(saveConfig(cfgPath, out) && !fileExistsW(cfgPath + L".tmp"));

    AppConfig in;
    EXPECT_TRUE(loadConfig(cfgPath, in));
    EXPECT_TRUE(in.holdMs == 245 && in.uiLanguage == "tr" && in.targetLanguage == "Turkish");
    EXPECT_EQ(in.sourceLanguages, (std::vector<std::string>{ "en", "zh", "tr" }));
    EXPECT_TRUE(in.onboardingCompleted && in.launchAtStartup && in.startMinimized && in.runAsAdmin && in.paragraphTranslateEnabled);
    EXPECT_FALSE(in.historyEnabled || in.autoCheckUpdates || in.highlightPickedWord);
    EXPECT_EQ(in.trackpadLookupGesture, std::string("quicklook"));
    EXPECT_EQ(in.paragraphDragVks, (std::vector<int>{ KeyCode::Alt, KeyCode::RButton }));
    EXPECT_EQ(in.paragraphShortcutVks, (std::vector<int>{ KeyCode::F8 }));
    EXPECT_TRUE(in.dictionaries.empty());

    out.holdMs = 315; out.targetLanguage = "Japanese";
    out.historyEnabled = true; out.highlightPickedWord = true;
    out.launchAtStartup = false; out.startMinimized = false; out.runAsAdmin = false;
    out.paragraphTranslateEnabled = false;
    out.paragraphDragVks.clear(); out.paragraphShortcutVks.clear();
    EXPECT_TRUE(saveConfig(cfgPath, out) && !fileExistsW(cfgPath + L".tmp"));

    AppConfig in2;
    EXPECT_TRUE(loadConfig(cfgPath, in2));
    EXPECT_TRUE(in2.holdMs == 315 && in2.targetLanguage == "Japanese");
    EXPECT_TRUE(in2.historyEnabled && in2.highlightPickedWord);
    EXPECT_FALSE(in2.launchAtStartup || in2.startMinimized || in2.runAsAdmin || in2.paragraphTranslateEnabled);
    EXPECT_TRUE(in2.paragraphDragVks.empty() && in2.paragraphShortcutVks.empty());
    removeFileIfExistsW(cfgPath);

    const std::wstring legacyPath = tmpDir + L"hoverdict_test_legacy_cfg.json";
    {
        std::ofstream ofs(fsPathFromWide(legacyPath), std::ios::binary | std::ios::trunc);
        ofs << R"({"enabled":true,"hold_ms":200,"target_language":"Simplified Chinese","dictionaries":["dicts/ecdict.hdict"]})";
    }
    AppConfig legacy;
    legacy.historyEnabled = false; legacy.onboardingCompleted = false;
    EXPECT_TRUE(loadConfig(legacyPath, legacy));
    EXPECT_TRUE(legacy.onboardingCompleted && legacy.historyEnabled && legacy.uiLanguage == "auto");
    EXPECT_FALSE(legacy.launchAtStartup || legacy.startMinimized);
    removeFileIfExistsW(legacyPath);

    // Coalesced AppServices::saveConfigAsync flushes latest config without evicting bgWorker() tasks
    const std::wstring asyncCfgPath = tmpDir + L"hoverdict_test_coalesced_cfg.json";
    removeFileIfExistsW(asyncCfgPath);
    {
        AppServices svc;
        svc.startWorkers();
        std::mutex latchMu;
        std::condition_variable gateCv, doneCv;
        bool firstEntered = false, gateOpen = false;
        int bgTasksRan = 0;

        for (int k = 0; k < 4; ++k) {
            svc.bgWorker().submit([&, k](const std::atomic<bool>&) {
                std::unique_lock<std::mutex> lk(latchMu);
                if (k == 0) {
                    firstEntered = true;
                    doneCv.notify_all();
                    gateCv.wait_for(lk, std::chrono::milliseconds(3000), [&]() { return gateOpen; });
                }
                ++bgTasksRan;
                doneCv.notify_all();
            });
        }
        {
            std::unique_lock<std::mutex> lk(latchMu);
            doneCv.wait_for(lk, std::chrono::milliseconds(3000), [&]() { return firstEntered; });
        }
        for (int i = 1; i <= 45; ++i) {
            AppConfig c;
            c.captionPosX = 100 + i * 5;
            c.captionFontSize = 14 + (i % 10);
            svc.saveConfigAsync(asyncCfgPath, c);
        }
        {
            std::unique_lock<std::mutex> lk(latchMu);
            gateOpen = true;
            gateCv.notify_all();
            doneCv.wait_for(lk, std::chrono::milliseconds(3000), [&]() { return bgTasksRan == 4; });
            EXPECT_EQ(bgTasksRan, 4);
        }
        svc.stopWorkers();
    }
    AppConfig persisted;
    EXPECT_TRUE(loadConfig(asyncCfgPath, persisted));
    EXPECT_EQ(persisted.captionPosX, 100 + 45 * 5);
    EXPECT_EQ(persisted.captionFontSize, 14 + (45 % 10));
    removeFileIfExistsW(asyncCfgPath);

    verifyCloudProfileIsolationAndMigration(tmpDir);
}

void testStartupRegistration() {
    EXPECT_EQ(buildStartupCommand(L"C:\\Program Files\\HoverDict\\HoverDict.exe"),
              std::wstring(L"\"C:\\Program Files\\HoverDict\\HoverDict.exe\""));
    EXPECT_EQ(buildStartupCommand(L"  \"C:\\Tools\\HoverDict.exe\"  "),
              std::wstring(L"\"C:\\Tools\\HoverDict.exe\""));
    EXPECT_EQ(buildStartupCommand(L"   "), std::wstring(L""));
    EXPECT_FALSE(getCurrentExePathW().empty());

    EXPECT_FALSE(resolveStartMinimized(false, false, false, false));
    EXPECT_TRUE(resolveStartMinimized(true, false, false, false));
    EXPECT_TRUE(resolveStartMinimized(false, true, false, false));
    EXPECT_FALSE(resolveStartMinimized(true, false, true, false));
    EXPECT_FALSE(resolveStartMinimized(true, false, false, true));
    EXPECT_FALSE(resolveStartMinimized(false, true, false, true));

#ifdef _WIN32
    const wchar_t* testRunKey = L"Software\\HoverDict_UnitTest_Startup\\Run";
    const wchar_t* testAppKey = L"Software\\HoverDict_UnitTest_Startup\\Approved";
    const wchar_t* testVal = L"HoverDictTest";
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\HoverDict_UnitTest_Startup");

    std::string err;
    std::wstring readCmd;
    EXPECT_FALSE(readStartupCommandFromReg(testRunKey, testVal, readCmd));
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
    EXPECT_FALSE(readStartupCommandFromReg(testRunKey, testVal, readCmd));
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\HoverDict_UnitTest_Startup");

    const std::wstring taskXml = buildElevatedStartupTaskXml(
        L"C:\\Games & Apps\\HoverDict\\HoverDict.exe", L"S-1-5-21-100-200-300-1001");
    EXPECT_TRUE(taskXml.find(L"<RunLevel>HighestAvailable</RunLevel>") != std::wstring::npos);
    EXPECT_TRUE(taskXml.find(L"<LogonType>InteractiveToken</LogonType>") != std::wstring::npos);
    EXPECT_TRUE(taskXml.find(L"<DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>") != std::wstring::npos);
    EXPECT_TRUE(taskXml.find(L"<StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>") != std::wstring::npos);
    EXPECT_TRUE(taskXml.find(L"<ExecutionTimeLimit>PT0S</ExecutionTimeLimit>") != std::wstring::npos);
    EXPECT_TRUE(taskXml.find(L"<Priority>4</Priority>") != std::wstring::npos);
    EXPECT_TRUE(taskXml.find(L"C:\\Games &amp; Apps\\HoverDict\\HoverDict.exe") != std::wstring::npos);
    EXPECT_TRUE(taskXml.find(L"<UserId>S-1-5-21-100-200-300-1001</UserId>") != std::wstring::npos);
#elif defined(__APPLE__)
    const std::string plist = buildMacLaunchAgentPlist("com.hoverdict.app", "/Applications/HoverDict.app/Contents/MacOS/HoverDict");
    EXPECT_TRUE(plist.find("<string>com.hoverdict.app</string>") != std::string::npos);
    EXPECT_TRUE(plist.find("/Applications/HoverDict.app/Contents/MacOS/HoverDict") != std::string::npos);
    EXPECT_TRUE(plist.find("<key>RunAtLoad</key>") != std::string::npos);
#endif
}

void testVersionUpdaterAndRuntimeStaging() {
    const SemVer v100 = SemVer::parse("1.0.0"), v101 = SemVer::parse("v1.0.1");
    const SemVer vPre1 = SemVer::parse("1.1.0-alpha.1"), vPre2 = SemVer::parse("1.1.0-beta.2");
    const SemVer v110 = SemVer::parse("1.1.0"), v200 = SemVer::parse("2.0.0+build42");
    EXPECT_TRUE(v100.valid && v101.valid && vPre1.valid && vPre2.valid && v110.valid && v200.valid);
    EXPECT_TRUE(v100 < v101 && v101 < vPre1 && vPre1 < vPre2 && vPre2 < v110 && v110 < v200);
    EXPECT_EQ(v200.toString(), std::string("2.0.0"));
    EXPECT_FALSE(SemVer::parse("not-a-ver").valid || SemVer::parse("1.0.0-").valid);

    EXPECT_EQ(sha256Hex(""), std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    EXPECT_EQ(sha256Hex("abc"), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    {
        const std::string tmpHashFile = wideToUtf8(tempTestDirW() + L"hoverdict_sha256_test.bin");
        { std::ofstream ofs(fsPathFromUtf8(tmpHashFile), std::ios::binary | std::ios::trunc); ofs << "abc"; }
        std::string fileDigest;
        EXPECT_TRUE(sha256FileUtf8(tmpHashFile, fileDigest));
        EXPECT_EQ(fileDigest, std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
        removeFileIfExistsUtf8(tmpHashFile);
    }

    const auto& vinfo = appVersionInfo();
    EXPECT_TRUE(SemVer::parse(vinfo.version).valid && !vinfo.platformId.empty());
    EXPECT_TRUE(vinfo.manifestUrl.find("/releases/latest/download/update-manifest.json") != std::string::npos);

    const auto embedded = parseReleasesJson(embeddedReleasesJson());
    EXPECT_TRUE(!embedded.empty() && embedded[0].version == vinfo.version);
    for (size_t i = 0; i < kUiLangCount; ++i) {
        EXPECT_FALSE(embedded[0].highlightsFor(static_cast<UiLang>(i)).empty());
    }

    const std::string sampleManifest = R"({
      "schema_version":1,"version":"1.2.0","tag":"v1.2.0","published_at":"2026-12-20",
      "release_url":"https://github.com/zhangcx93/HoverDict/releases/tag/v1.2.0",
      "platforms":{"win-x64":{
        "update":{"url":"https://example.com/upd-win.tar.gz","sha256":"deadbeef","size":1150000,"format":"tar.gz"},
        "full":{"url":"https://example.com/full-win.zip","sha256":"cafebabe","size":1200000,"format":"zip"}}},
      "releases":[
        {"version":"1.2.0","date":"2026-12-20","highlights":{"en":["Feature B"],"zh-Hans":["新功能 B"],"tr":["Özellik B"]}},
        {"version":"1.1.0","date":"2026-12-15","highlights":{"en":["Feature A"],"zh-Hans":["新功能 A"]}},
        {"version":"1.0.0","date":"2026-12-11","highlights":{"en":["Initial"]}}]
    })";
    UpdateManifest parsed;
    std::string parseErr;
    EXPECT_TRUE(parseUpdateManifestJson(sampleManifest, "win-x64", parsed, parseErr));
    EXPECT_TRUE(parsed.version == "1.2.0" && parsed.updatePkg.sha256 == "deadbeef");
    EXPECT_EQ(parsed.updatePkg.url, std::string("https://example.com/upd-win.tar.gz"));
    EXPECT_EQ(parsed.updatePkg.sizeBytes, static_cast<uint64_t>(1150000));
    EXPECT_EQ(parsed.fullPkg.format, std::string("zip"));

    const auto newer = selectChangelogsForDisplay(parsed.releases, "1.0.0", true);
    EXPECT_TRUE(newer.size() == 2 && newer[0].version == "1.2.0" && newer[1].version == "1.1.0");
    EXPECT_EQ(newer[0].highlightsFor(UiLang::ZhHans)[0], std::string("\xE6\x96\xB0\xE5\x8A\x9F\xE8\x83\xBD B"));
    EXPECT_EQ(newer[0].highlightsFor(UiLang::ZhHant)[0], std::string("\xE6\x96\xB0\xE5\x8A\x9F\xE8\x83\xBD B"));
    EXPECT_EQ(newer[0].highlightsFor(UiLang::Ja)[0], std::string("Feature B"));
    const std::string formatted = formatLocalizedChangelogUtf8(newer, UiLang::En);
    EXPECT_TRUE(formatted.find("v1.2.0") != std::string::npos && formatted.find("Feature A") != std::string::npos);

    EXPECT_TRUE(isDefaultManagedRuntimePath("") && isDefaultManagedRuntimePath("runtime/llama-server.exe"));
    EXPECT_TRUE(isDefaultManagedRuntimePath("runtime\\llama-server") && !isDefaultManagedRuntimePath("C:/custom/llama-server.exe"));
    EXPECT_TRUE(defaultLlamaRuntimeRelease("win-x64").archiveUrl.find("win-vulkan-x64.zip") != std::string::npos);
    EXPECT_TRUE(defaultLlamaRuntimeRelease("macos-arm64").archiveUrl.find("macos-arm64.tar.gz") != std::string::npos);
    EXPECT_TRUE(defaultLlamaRuntimeRelease("macos-x64").archiveUrl.find("macos-x64.tar.gz") != std::string::npos);

    namespace fs = std::filesystem;
    {
        std::error_code ec;
        const fs::path root = fsPathFromWide(tempTestDirW()) / "hoverdict_rt_stage_test";
        fs::remove_all(root, ec);
        const fs::path nested = root / "extract" / "llama-b13146", dst = root / "runtime";
        fs::create_directories(nested, ec);
        auto touch = [](const fs::path& p) { std::ofstream(p, std::ios::binary | std::ios::trunc) << "bin"; };
#ifdef _WIN32
        for (const char* f : { "llama-server.exe", "ggml.dll", "ggml-vulkan.dll", "llama-cli.exe", "llama-bench.exe" }) touch(nested / f);
#else
        for (const char* f : { "llama-server", "libllama.dylib", "libggml-metal.so", "llama-cli" }) touch(nested / f);
#endif
        std::string rtErr;
        EXPECT_TRUE(installLlamaRuntimeFromExtractedDir(pathToUtf8(root / "extract"), pathToUtf8(dst), "b13146", rtErr));
#ifdef _WIN32
        EXPECT_TRUE(fs::is_regular_file(dst / "llama-server.exe", ec) && fs::is_regular_file(dst / "ggml.dll", ec));
        EXPECT_TRUE(fs::is_regular_file(dst / "ggml-vulkan.dll", ec));
        EXPECT_FALSE(fs::exists(dst / "llama-cli.exe", ec) || fs::exists(dst / "llama-bench.exe", ec));
#else
        EXPECT_TRUE(fs::is_regular_file(dst / "llama-server", ec) && fs::is_regular_file(dst / "libllama.dylib", ec));
        EXPECT_TRUE(fs::is_regular_file(dst / "libggml-metal.so", ec) && !fs::exists(dst / "llama-cli", ec));
#endif
        EXPECT_TRUE(fs::is_regular_file(dst / "runtime_version.txt", ec));
        fs::remove_all(root, ec);
    }
    {
        std::error_code ec;
        const fs::path root = fsPathFromWide(tempTestDirW()) / "hoverdict selfupd [test]";
        fs::remove_all(root, ec);
        const fs::path staged = root / "v9.9.9" / "staged", target = root / "install";
        fs::create_directories(staged, ec);
        fs::create_directories(target, ec);
#ifdef _WIN32
        const char* binName = "HoverDict.exe";
#else
        const char* binName = "HoverDict";
#endif
        auto writeText = [](const fs::path& p, const char* s) { std::ofstream(p, std::ios::binary | std::ios::trunc) << s; };
        auto readText = [](const fs::path& p) {
            std::ifstream ifs(p, std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        };
        writeText(target / binName, "OLD_BINARY_V100");
        writeText(target / "config.json", "{\"keep\":true}");
        writeText(staged / binName, "NEW_BINARY_V101");

        std::string updErr;
        EXPECT_TRUE(platform::launchDetachedSelfUpdate(
            pathToUtf8(staged), pathToUtf8(target), pathToUtf8(target / "no_relaunch_test.bin"), updErr, 0));

        bool replaced = false;
        const uint64_t deadline = platform::monotonicMs() + 12000ULL;
        while (platform::monotonicMs() < deadline) {
            if (readText(target / binName) == "NEW_BINARY_V101" && !fs::exists(staged, ec)) { replaced = true; break; }
            platform::sleepMs(10);
        }
        EXPECT_TRUE(replaced);
        EXPECT_EQ(readText(target / "config.json"), std::string("{\"keep\":true}"));
        EXPECT_FALSE(fs::exists(target / (std::string(binName) + ".update_bak"), ec) || fs::exists(staged, ec));
        for (int i = 0; i < 150 && !platform::cleanupSelfUpdateArtifacts(); ++i) platform::sleepMs(10);
        EXPECT_TRUE(platform::cleanupSelfUpdateArtifacts());
        fs::remove_all(root, ec);
    }
    {
        std::atomic<bool> flag{ false };
        std::mutex mu;
        std::condition_variable cv;
        int fired = 0;
        {
            ScopedCancelWatch watch(&flag, [&]() { std::lock_guard<std::mutex> lk(mu); ++fired; cv.notify_all(); });
            std::thread t([&]() { signalCancel(flag); });
            std::unique_lock<std::mutex> lk(mu);
            EXPECT_TRUE(cv.wait_for(lk, std::chrono::milliseconds(500), [&]() { return fired == 1; }));
            t.join();
        }
        int preFired = 0;
        ScopedCancelWatch preWatch(&flag, [&]() { ++preFired; });
        EXPECT_EQ(preFired, 1);
        preWatch.reset();
        signalCancel(flag);
        EXPECT_EQ(preFired, 1);
    }
    // LatestCancelSlot switchMap + parent cascade, and reactive UI kit (MemoCell / DeadlineTable / ReactiveFrameController)
    {
        std::atomic<bool> ownerCancel{ false };
        LatestCancelSlot slot;
        int lease1Woke = 0;
        auto l1 = slot.restart(&ownerCancel);
        ScopedCancelWatch w1(l1.flag(), [&]() { ++lease1Woke; });
        EXPECT_TRUE(slot.isCurrent(l1.gen) && !l1.isCancelled());
        auto l2 = slot.restart(&ownerCancel);
        EXPECT_TRUE(l1.isCancelled() && lease1Woke == 1 && !slot.isCurrent(l1.gen));
        EXPECT_TRUE(slot.isCurrent(l2.gen) && slot.currentFlag() == l2.cancel && !l2.isCancelled());
        signalCancel(ownerCancel);
        EXPECT_TRUE(l2.isCancelled());

        ui::MemoCell<int, int> up;
        ui::MemoCell<uint64_t, int> down;
        int upBuilds = 0, downBuilds = 0;
        EXPECT_TRUE(up.reconcile(10, [&](int& v) { ++upBuilds; v = 20; }));
        EXPECT_FALSE(up.reconcile(10, [&](int& v) { ++upBuilds; v = 20; }));
        EXPECT_TRUE(down.reconcile(up.version(), [&](int& v) { ++downBuilds; v = up.value() + 1; }));
        EXPECT_FALSE(down.reconcile(up.version(), [&](int& v) { ++downBuilds; v = up.value() + 1; }));
        EXPECT_TRUE(up.reconcile(20, [&](int& v) { ++upBuilds; v = 40; }));
        EXPECT_TRUE(down.reconcile(up.version(), [&](int& v) { ++downBuilds; v = up.value() + 1; }));
        EXPECT_TRUE(upBuilds == 2 && downBuilds == 2 && down.value() == 41);

        ui::ReactiveFrameController<4> fc;
        using Act = ui::ReactiveFrameController<4>::VSyncAction;
        EXPECT_TRUE(fc.requestFrame() == Act::RequestSingleFrame && fc.requestFrame() == Act::None);
        EXPECT_TRUE(fc.beginTick() && fc.finishTick(false) == Act::None && !fc.beginTick());
        EXPECT_TRUE(fc.requestFrame() == Act::RequestSingleFrame && fc.beginTick() && fc.finishTick(true) == Act::StartContinuous);
        EXPECT_TRUE(fc.isAnimating() && fc.requestFrame() == Act::None && fc.beginTick() && fc.finishTick(true) == Act::None);
        EXPECT_TRUE(fc.beginTick() && fc.finishTick(false) == Act::StopContinuous && !fc.isAnimating());
        EXPECT_TRUE(fc.requestAnimation() == Act::StartContinuous && fc.cancelAnimation() == Act::StopContinuous && fc.cancelAnimation() == Act::None);
        fc.deadlines().arm(0, 500); fc.deadlines().arm(1, 200);
        EXPECT_EQ(fc.deadlines().nextDeadlineMs(), static_cast<uint64_t>(200));
        std::vector<size_t> firedSlots;
        EXPECT_TRUE(fc.deadlines().fireDue(250, [&](size_t s) { firedSlots.push_back(s); if (s == 1) fc.deadlines().arm(1, 600); }));
        EXPECT_EQ(firedSlots, (std::vector<size_t>{ 1u }));
        EXPECT_EQ(fc.deadlines().nextDeadlineMs(), static_cast<uint64_t>(500));
    }
}
