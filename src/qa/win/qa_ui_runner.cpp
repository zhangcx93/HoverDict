#include "qa/win/qa_helpers.h"
#include "ai/ai_client.h"
#include "audio/tts_lang.h"
#include "ui/word_highlight_core.h"
#include "ui/win/window_chrome.h"

#include <dwmapi.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <sstream>
#include <thread>

namespace hoverdict {

namespace {

void runAntiFreezeWatchdogQa(QaAppContext& ctx, qa::Reporter& rep) {
    std::atomic<bool> watchStop{ false }, uiWatchDone{ false };
    std::atomic<double> maxUiPingMs{ 0.0 }, maxDwmFrameMs{ 0.0 };
    HWND watchHwnd = ctx.ctrlHwnd;

    auto updateMax = [](std::atomic<double>& dst, double v) {
        double cur = dst.load(std::memory_order_relaxed);
        while (v > cur && !dst.compare_exchange_weak(cur, v)) {}
    };

    std::thread uiWatch([&]() {
        while (!watchStop.load(std::memory_order_acquire)) {
            auto p0 = std::chrono::steady_clock::now();
            DWORD_PTR res = 0;
            LRESULT ok = SendMessageTimeoutW(watchHwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 2000, &res);
            double dt = ok ? std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - p0).count() : 2000.0;
            updateMax(maxUiPingMs, dt);
            Sleep(8);
        }
        uiWatchDone.store(true, std::memory_order_release);
    });

    std::thread dwmWatch([&]() {
        if (FAILED(DwmFlush())) Sleep(16);
        auto prev = std::chrono::steady_clock::now();
        while (!watchStop.load(std::memory_order_acquire)) {
            if (FAILED(DwmFlush())) Sleep(16);
            auto now = std::chrono::steady_clock::now();
            updateMax(maxDwmFrameMs, std::chrono::duration<double, std::milli>(now - prev).count());
            prev = now;
        }
    });

    double overallUi = 0.0, overallDwm = 0.0;
    std::ostringstream phaseLog;
    auto recordPhase = [&](const char* label) {
        double u = maxUiPingMs.exchange(0.0, std::memory_order_relaxed);
        double d = maxDwmFrameMs.exchange(0.0, std::memory_order_relaxed);
        if (u > overallUi) overallUi = u;
        if (d > overallDwm) overallDwm = d;
        phaseLog << " " << label << "(ui=" << static_cast<int>(u) << "ms,dwm=" << static_cast<int>(d) << "ms)";
    };

    maxUiPingMs.store(0.0, std::memory_order_relaxed);
    maxDwmFrameMs.store(0.0, std::memory_order_relaxed);
    ctx.mainWnd.showAndFocus();             qa::pumpMessages(550); recordPhase("main");

    const bool stillLoading = !ctx.mainWnd.aiReady();
    ctx.settings.show(ctx.hInst, ctx.mainWnd.hwnd(), ctx.cfg, &ctx.modelMgr, [](const AppConfig&) {});
    qa::pumpMessages(180);                  recordPhase("settingsOpen");
    ctx.settings.selectTab(2);              qa::pumpMessages(120); recordPhase("tabAi");
    ctx.settings.close();                   qa::pumpMessages(60);  recordPhase("settingsClose");
    {
        CapturedImage cap;
        cap.dpi = 96;
        cap.monitorRect = { 0, 0, 1920, 1080 };
        cap.workRect = { 0, 0, 1920, 1040 };
        cap.cursorX = 400;
        cap.cursorY = 260;
        OcrHit hit;
        hit.found = true;
        hit.word = hit.rawToken = "ephemeral";
        hit.wordRect = { 360, 248, 440, 272 };
        DictEntry de = ctx.dictMgr.lookup("ephemeral");
        if (!de.found) { de.found = true; de.headword = "ephemeral"; }
        ctx.popup.showOffline(1, de, hit, cap, ctx.cfg, false);
    }
    qa::pumpMessages(150); recordPhase("popup");
    ctx.popup.hide();
    ctx.wordHighlight.hideImmediate();
    ctx.mainWnd.hide();                     qa::pumpMessages(60);  recordPhase("hide");

    watchStop.store(true, std::memory_order_release);
    for (int i = 0; i < 40 && !uiWatchDone.load(std::memory_order_acquire); ++i) qa::pumpMessages(5);
    uiWatch.join();
    dwmWatch.join();

    rep.check("Zero UI-thread freeze during concurrent model loading (< 120ms)", overallUi < 120.0,
              "maxUiPing=" + std::to_string(static_cast<int>(overallUi)) + "ms duringLoad=" +
              std::to_string(stillLoading ? 1 : 0) + " |" + phaseLog.str());
    rep.check("Zero DWM desktop freeze during concurrent model loading (< 120ms)", overallDwm < 120.0,
              "maxDwmFrame=" + std::to_string(static_cast<int>(overallDwm)) + "ms duringLoad=" +
              std::to_string(stillLoading ? 1 : 0) + " |" + phaseLog.str());
}

void runOnboardingAndSettingsQa(QaAppContext& ctx, qa::Reporter& rep, const std::wstring& outDir) {
    // 2c) Onboarding Wizard (Steps 1-4 EN + ZH + TR)
    {
        AppConfig onbEn = ctx.cfg; onbEn.uiLanguage = "en"; onbEn.theme = "dark";
        ctx.onboarding.show(ctx.hInst, onbEn, &ctx.dictDownloader, &ctx.modelMgr, [](const AppConfig&, bool) {});
        qa::pumpMessages(140);
        bool s1 = ctx.onboarding.saveSnapshotPng(outDir + L"\\qa_28_onb_step1_en.png");
        ctx.onboarding.setStep(1); qa::pumpMessages(100);
        bool s2 = ctx.onboarding.saveSnapshotPng(outDir + L"\\qa_29_onb_step2_dicts_en.png");
        ctx.onboarding.setStep(2); qa::pumpMessages(100);
        bool s3 = ctx.onboarding.saveSnapshotPng(outDir + L"\\qa_30_onb_step3_ai_en.png");
        ctx.onboarding.setStep(3); qa::pumpMessages(100);
        bool s4 = ctx.onboarding.saveSnapshotPng(outDir + L"\\qa_31_onb_step4_ready_en.png");
        ctx.onboarding.close(); qa::pumpMessages(60);

        auto capStep1 = [&](const char* lang, const char* theme, const wchar_t* file) {
            AppConfig c = ctx.cfg; c.uiLanguage = lang; c.theme = theme;
            ctx.onboarding.show(ctx.hInst, c, &ctx.dictDownloader, &ctx.modelMgr, [](const AppConfig&, bool) {});
            qa::pumpMessages(140);
            bool ok = ctx.onboarding.saveSnapshotPng(outDir + file);
            ctx.onboarding.close(); qa::pumpMessages(60);
            return ok;
        };
        bool sZh = capStep1("zh-Hans", "light", L"\\qa_32_onb_step1_zh.png");
        bool sTr = capStep1("tr", "dark", L"\\qa_33_onb_step1_tr.png");
        rep.check("Onboarding Wizard captures (Steps 1-4 EN + ZH + TR)", s1 && s2 && s3 && s4 && sZh && sTr);

        // Localized Settings TR + ZH (tabs: 0=General, 1=Languages, 2=AI Setup, 3=Dictionaries)
        AppConfig trSet = ctx.cfg; trSet.uiLanguage = "tr"; trSet.theme = "dark";
        ctx.settings.show(ctx.hInst, ctx.ctrlHwnd, trSet, &ctx.modelMgr, [](const AppConfig&) {}, nullptr, &ctx.dictDownloader, []() {});
        ctx.settings.selectTab(0); qa::pumpMessages(160);
        bool setGenTr = qa::saveHwndToPng(ctx.settings.hwnd(), outDir + L"\\qa_34_settings_gen_tr.png");
        ctx.settings.selectTab(3); qa::pumpMessages(160);
        bool setDictTr = qa::saveHwndToPng(ctx.settings.hwnd(), outDir + L"\\qa_35_settings_dict_tr.png");
        ctx.settings.close(); qa::pumpMessages(60);

        AppConfig zhSet = ctx.cfg; zhSet.uiLanguage = "zh-Hans"; zhSet.theme = "light";
        ctx.settings.show(ctx.hInst, ctx.mainWnd.hwnd(), zhSet, &ctx.modelMgr, [](const AppConfig&) {}, nullptr, &ctx.dictDownloader, []() {});
        bool independentWindow = (ctx.settings.hwnd() != nullptr && GetWindow(ctx.settings.hwnd(), GW_OWNER) == nullptr);
        ctx.settings.selectTab(0); qa::pumpMessages(160);
        bool setGenZh = qa::saveHwndToPng(ctx.settings.hwnd(), outDir + L"\\qa_36_settings_gen_zh.png");
        for (int s = 0; s < 6; ++s) SendMessageW(ctx.settings.hwnd(), WM_MOUSEWHEEL, MAKEWPARAM(0, -120), MAKELPARAM(450, 350));
        qa::pumpMessages(120);
        (void)qa::saveHwndToPng(ctx.settings.hwnd(), outDir + L"\\qa_36e_settings_gen_appear_zh.png");
        ctx.settings.selectTab(1); qa::pumpMessages(160);
        bool setLangZh = qa::saveHwndToPng(ctx.settings.hwnd(), outDir + L"\\qa_36c_settings_lang_zh.png");
        ctx.settings.openVoiceDropdownForQa(); qa::pumpMessages(90);
        (void)qa::saveHwndToPng(ctx.settings.hwnd(), outDir + L"\\qa_36f_settings_voice_drop_zh.png");
        ctx.settings.selectTab(4); qa::pumpMessages(160);
        bool setAboutZh = qa::saveHwndToPng(ctx.settings.hwnd(), outDir + L"\\qa_36d_settings_about_zh.png");

        ctx.settings.selectTab(2); qa::pumpMessages(120);
        ctx.settings.openModelLibraryModalForQa(true);
        ctx.settings.selectModelLibrarySubTabForQa(1); qa::pumpMessages(200);
        bool setLibZh = (ctx.settings.modelLibraryDialogHwnd() != nullptr &&
                         qa::saveHwndToPng(ctx.settings.modelLibraryDialogHwnd(), outDir + L"\\qa_37_settings_lib_zh.png"));
        ctx.settings.openModelLibraryModalForQa(false); qa::pumpMessages(80);

        ctx.settings.selectTab(3); qa::pumpMessages(100);
        ctx.settings.openDictCatalogModalForQa(true); qa::pumpMessages(900);
        bool setDictDlgZh = (ctx.settings.dictCatalogDialogHwnd() != nullptr &&
                             qa::saveHwndToPng(ctx.settings.dictCatalogDialogHwnd(), outDir + L"\\qa_39_dict_catalog_zh.png"));
        ctx.settings.openDictCatalogModalForQa(false);
        ctx.settings.close(); qa::pumpMessages(60);

        rep.check("Settings independent top-level window (not pinned above MainWindow)", independentWindow);
        rep.check("Localized Settings General, Languages, About, Model Library & Dict Catalog Popup captures (TR + ZH)",
                  setGenTr && setDictTr && setGenZh && setLangZh && setAboutZh && setLibZh && setDictDlgZh);
    }

    // 3) Settings Light & Dark + Save & Apply dirty-gating
    {
        AppConfig lightSetCfg = ctx.cfg; lightSetCfg.theme = "light";
        int applyCount = 0;
        AppConfig lastAppliedCfg;
        ctx.settings.show(ctx.hInst, ctx.ctrlHwnd, lightSetCfg, &ctx.modelMgr, [&](const AppConfig& c) {
            ++applyCount;
            lastAppliedCfg = c;
        });
        qa::pumpMessages(180);
        bool cleanInitially = !ctx.settings.hasPendingChanges();
        bool noOpSave = !ctx.settings.clickSaveForQa() && applyCount == 0 && ctx.settings.isOpen();
        ctx.settings.selectTab(2); qa::pumpMessages(140);
        rep.check("Settings window (Light, AI Setup) capture",
                  ctx.settings.isOpen() && qa::saveHwndToPng(ctx.settings.hwnd(), outDir + L"\\qa_8_settings_light.png"));
        const int origProv = static_cast<int>(lightSetCfg.ai.effectiveProvider());
        ctx.settings.selectProviderForQa(0); qa::pumpMessages(120);
        qa::saveHwndToPng(ctx.settings.hwnd(), outDir + L"\\qa_8b_settings_builtin_light.png");
        const int altProv = (origProv == 1) ? 0 : 1;
        ctx.settings.selectProviderForQa(altProv); qa::pumpMessages(120);
        bool dirtyAfterProv = ctx.settings.hasPendingChanges();
        rep.check("Settings window (Light, Pending Unsaved Provider) capture",
                  ctx.settings.isOpen() && qa::saveHwndToPng(ctx.settings.hwnd(), outDir + L"\\qa_22_settings_pending_light.png"));
        ctx.settings.selectProviderForQa(origProv); qa::pumpMessages(60);
        bool cleanAfterRevert = !ctx.settings.hasPendingChanges();
        ctx.settings.openModelLibraryModalForQa(true); qa::pumpMessages(160);
        HWND libHwnd = ctx.settings.modelLibraryDialogHwnd();
        rep.check("Settings window (Light, Model Library Native Popup) capture",
                  ctx.settings.isOpen() && libHwnd != nullptr && qa::saveHwndToPng(libHwnd, outDir + L"\\qa_19_settings_library_light.png"));
        ctx.settings.openModelLibraryModalForQa(false);

        ctx.settings.selectTab(2);
        ctx.settings.selectProviderForQa(3); qa::pumpMessages(60);
        bool savedProv = ctx.settings.clickSaveForQa() && applyCount == 1 &&
                         lastAppliedCfg.ai.effectiveProvider() == AiProvider::Off &&
                         ctx.settings.isOpen() && !ctx.settings.hasPendingChanges();
        bool secondSaveNoOp = !ctx.settings.clickSaveForQa() && applyCount == 1 && ctx.settings.isOpen();
        qa::pumpMessages(80);
        qa::saveHwndToPng(ctx.settings.hwnd(), outDir + L"\\qa_22b_settings_saved_light.png");

        bool origAutoRead = lightSetCfg.autoReadOnHover;
        ctx.settings.selectTab(1);
        ctx.settings.toggleAutoReadForQa();
        bool dirtyAfterLang = ctx.settings.hasPendingChanges();
        bool savedLang = ctx.settings.clickSaveForQa() && applyCount == 2 &&
                         lastAppliedCfg.autoReadOnHover == !origAutoRead &&
                         ctx.settings.isOpen() && !ctx.settings.hasPendingChanges();

        bool origLaunch = lastAppliedCfg.launchAtStartup, origMin = lastAppliedCfg.startMinimized;
        bool origHistory = lastAppliedCfg.historyEnabled;
        ctx.settings.selectTab(0);
        ctx.settings.toggleLaunchAtStartupForQa();
        ctx.settings.toggleStartMinimizedForQa();
        ctx.settings.toggleHistoryEnabledForQa();
        qa::pumpMessages(80);
        bool dirtyAfterGen = ctx.settings.hasPendingChanges();
        bool savedGen = ctx.settings.clickSaveForQa() && applyCount == 3 &&
                        lastAppliedCfg.launchAtStartup == !origLaunch &&
                        lastAppliedCfg.startMinimized == !origMin &&
                        lastAppliedCfg.historyEnabled == !origHistory &&
                        ctx.settings.isOpen() && !ctx.settings.hasPendingChanges();
        qa::pumpMessages(80);
        qa::saveHwndToPng(ctx.settings.hwnd(), outDir + L"\\qa_36b_settings_gen_en_light.png");

        rep.check("Save & Apply keeps Settings open and disables when unchanged",
                  cleanInitially && noOpSave && dirtyAfterProv && cleanAfterRevert &&
                  savedProv && secondSaveNoOp && dirtyAfterLang && savedLang && dirtyAfterGen && savedGen,
                  "clean0=" + std::to_string(cleanInitially) + " noOp=" + std::to_string(noOpSave) +
                  " dirtyP=" + std::to_string(dirtyAfterProv) + " rev=" + std::to_string(cleanAfterRevert) +
                  " saveP=" + std::to_string(savedProv) + " noOp2=" + std::to_string(secondSaveNoOp) +
                  " dirtyL=" + std::to_string(dirtyAfterLang) + " saveL=" + std::to_string(savedLang) +
                  " dirtyG=" + std::to_string(dirtyAfterGen) + " saveG=" + std::to_string(savedGen));

        ctx.settings.close(); qa::pumpMessages(50);

        AppConfig darkSetCfg = ctx.cfg; darkSetCfg.theme = "dark";
        darkSetCfg.ttsProvider = "cloud";
        darkSetCfg.ai.geminiApiKey = "AIzaSyTestGeminiKey123";
        darkSetCfg.ai.geminiTranslateOption = "gemini-4-live-translate";
        darkSetCfg.ai.geminiTtsVoice = "Puck";
        darkSetCfg.ai.geminiTtsSpeed = 1.15;
        darkSetCfg.ai.geminiTtsStyle = "warm";
        darkSetCfg.ai.bailianApiKey = "sk-ws-TestBailianKey456";
        darkSetCfg.ai.bailianTranslateOption = "qwen3.8-flash";
        darkSetCfg.ai.bailianTtsVoice = "xunanchuan_v3.1";
        darkSetCfg.ai.bailianTtsSpeed = 0.90;
        darkSetCfg.ai.bailianTtsPitch = 1.15;
        darkSetCfg.ai.openaiApiKey = "sk-proj-TestOpenAiKey789";
        darkSetCfg.ai.openaiTtsVoice = "marin";
        darkSetCfg.ai.openaiTtsStyle = "clear";
        darkSetCfg.ai.customCloudEndpoint = "https://api.deepseek.com/v1/chat/completions";
        darkSetCfg.ai.customCloudModel = "deepseek-chat";
        darkSetCfg.ai.customCloudApiKey = "sk-custom-TestKey000";
        darkSetCfg.ai.customCloudFastPipeline = true;
        darkSetCfg.ai.customCloudTranslateModel = "deepseek-chat";
        darkSetCfg.ai.customCloudDecisionModel = "deepseek-reasoner";
        darkSetCfg.ai.customCloudTtsVoice = "custom_v";
        ctx.settings.show(ctx.hInst, ctx.ctrlHwnd, darkSetCfg, &ctx.modelMgr, [](const AppConfig&) {});
        ctx.settings.selectTab(2); qa::pumpMessages(180);
        const bool darkBaseSnap = ctx.settings.isOpen() &&
                                  qa::saveHwndToPng(ctx.settings.hwnd(), outDir + L"\\qa_16_settings_dark.png");
        ctx.settings.selectProviderForQa(2); qa::pumpMessages(100);
        ctx.settings.selectCloudModeForQa(0); qa::pumpMessages(100);
        const AppConfig d0 = ctx.settings.draftConfigForQa();
        const bool m0Ok = ctx.settings.isCurrentTabLayoutCleanForQa() &&
                          d0.ai.cloudApiKey == "AIzaSyTestGeminiKey123" && d0.captionUseLiveTranslate &&
                          d0.ttsCloudVoice == "Puck" &&
                          qa::saveHwndToPng(ctx.settings.hwnd(), outDir + L"\\qa_16b_settings_cloud_gemini_dark.png");
        ctx.settings.openGeminiTransDropdownForQa(); qa::pumpMessages(80);
        const bool apiKeyVisibleWithTransDrop = ctx.settings.isCloudApiKeyVisibleForQa() &&
                                                qa::saveHwndToPng(ctx.settings.hwnd(), outDir + L"\\qa_16f_settings_trans_dropdown_dark.png");
        ctx.settings.openVoiceDropdownForQa(); qa::pumpMessages(80);
        const bool apiKeyStillVisible = ctx.settings.isCloudApiKeyVisibleForQa() && apiKeyVisibleWithTransDrop;
        const bool voiceDropSnap = apiKeyStillVisible &&
                                   qa::saveHwndToPng(ctx.settings.hwnd(), outDir + L"\\qa_16e_settings_voice_dropdown_dark.png");
        ctx.settings.selectCloudModeForQa(1); qa::pumpMessages(100);
        const AppConfig d1 = ctx.settings.draftConfigForQa();
        const bool m1Ok = ctx.settings.isCurrentTabLayoutCleanForQa() &&
                          d1.ai.cloudApiKey == "sk-ws-TestBailianKey456" &&
                          d1.ai.cloudTranslateModel == "qwen3.8-flash" && !d1.captionUseLiveTranslate &&
                          d1.ttsCloudVoice == "xunanchuan_v3.1" &&
                          qa::saveHwndToPng(ctx.settings.hwnd(), outDir + L"\\qa_16b2_settings_cloud_bailian_dark.png");
        ctx.settings.selectCloudModeForQa(2); qa::pumpMessages(100);
        const AppConfig d2 = ctx.settings.draftConfigForQa();
        const bool m2Ok = ctx.settings.isCurrentTabLayoutCleanForQa() &&
                          d2.ai.cloudApiKey == "sk-proj-TestOpenAiKey789" && !d2.captionUseLiveTranslate &&
                          d2.ttsCloudVoice == "marin" &&
                          qa::saveHwndToPng(ctx.settings.hwnd(), outDir + L"\\qa_16c_settings_cloud_openai_dark.png");
        ctx.settings.selectCloudModeForQa(3); qa::pumpMessages(100);
        const AppConfig d3 = ctx.settings.draftConfigForQa();
        const bool m3Ok = ctx.settings.isCurrentTabLayoutCleanForQa() &&
                          d3.ai.cloudApiKey == "sk-custom-TestKey000" &&
                          d3.ai.cloudEndpoint == "https://api.deepseek.com/v1/chat/completions" &&
                          d3.ai.cloudModel == "deepseek-chat" && d3.ai.cloudFastPipeline &&
                          d3.ttsCloudVoice == "custom_v" &&
                          d3.ai.geminiApiKey == "AIzaSyTestGeminiKey123" &&
                          d3.ai.bailianApiKey == "sk-ws-TestBailianKey456" &&
                          d3.ai.openaiApiKey == "sk-proj-TestOpenAiKey789" &&
                          qa::saveHwndToPng(ctx.settings.hwnd(), outDir + L"\\qa_16d_settings_cloud_custom_dark.png");
        ctx.settings.selectCloudModeForQa(0); qa::pumpMessages(60);
        const AppConfig d0Back = ctx.settings.draftConfigForQa();
        const bool m0BackOk = d0Back.ai.cloudApiKey == "AIzaSyTestGeminiKey123" && d0Back.captionUseLiveTranslate &&
                              d0Back.ttsCloudVoice == "Puck" &&
                              d0Back.ai.customCloudApiKey == "sk-custom-TestKey000" &&
                              d0Back.ai.bailianTtsVoice == "xunanchuan_v3.1" &&
                              d0Back.ai.openaiTtsVoice == "marin";
        rep.check("Settings window (Dark, AI Setup + 4-mode Cloud isolation & layout) capture",
                  darkBaseSnap && m0Ok && voiceDropSnap && m1Ok && m2Ok && m3Ok && m0BackOk);
        ctx.settings.selectProviderForQa(0); qa::pumpMessages(80);
        ctx.settings.openModelLibraryModalForQa(true); qa::pumpMessages(160);
        rep.check("Settings window (Dark, Model Library Popup) capture",
                  ctx.settings.isOpen() && ctx.settings.modelLibraryDialogHwnd() != nullptr &&
                  qa::saveHwndToPng(ctx.settings.modelLibraryDialogHwnd(), outDir + L"\\qa_21_settings_library_dark.png"));
        ctx.settings.openModelLibraryModalForQa(false);
        ctx.settings.close(); qa::pumpMessages(50);
    }
}

void runCrossMonitorDpiQa(QaAppContext& ctx, qa::Reporter& rep) {
    auto nearScale = [](float actual, float expected) {
        return std::fabs(actual - expected) < 0.01f;
    };
    auto rectWH = [](HWND hwnd, int& w, int& h) {
        RECT r{};
        if (!hwnd || !GetWindowRect(hwnd, &r)) { w = h = 0; return false; }
        w = r.right - r.left;
        h = r.bottom - r.top;
        return true;
    };
    auto hitClientDip = [](HWND hwnd, float xDip, float yDip, float scale) -> LRESULT {
        POINT pt{ static_cast<LONG>(std::lround(xDip * scale)),
                  static_cast<LONG>(std::lround(yDip * scale)) };
        ClientToScreen(hwnd, &pt);
        return SendMessageW(hwnd, WM_NCHITTEST, 0, MAKELPARAM(pt.x, pt.y));
    };
    auto sendDpiOuter = [](HWND hwnd, UINT dpi, int clientWDip, int clientHDip, int x, int y,
                           bool customChrome, DWORD style = 0, DWORD exStyle = 0) -> RECT {
        float sc = ui::dpiToScale(dpi);
        int cw = static_cast<int>(std::lround(clientWDip * sc));
        int ch = static_cast<int>(std::lround(clientHDip * sc));
        SIZE outer{};
        if (customChrome) {
            outer = ui::CustomWindowChrome::outerSizeForClient(cw, ch, dpi);
        } else {
            RECT wr{ 0, 0, cw, ch };
            AdjustWindowRectExForDpi(&wr, style, FALSE, exStyle, dpi);
            outer = { wr.right - wr.left, wr.bottom - wr.top };
        }
        RECT suggested{ x, y, x + outer.cx, y + outer.cy };
        SendMessageW(hwnd, WM_DPICHANGED, MAKEWPARAM(dpi, dpi), reinterpret_cast<LPARAM>(&suggested));
        return suggested;
    };

    // 1) MainWindow: 200% -> 100% must honor suggested rect (no stale WM_GETMINMAXINFO clamping) & hit-test chrome accurately
    //    Use 680x480 DIPs so 200% (~1386x973 px) stays within 1080p SM_CYMAXTRACK while still below stale 1200x880 minTrack at 100%.
    bool mainOk = false;
    std::string mainDiag;
    {
        ctx.mainWnd.showAndFocus();
        qa::pumpMessages(80);
        HWND h = ctx.mainWnd.hwnd();
        RECT origRc{};
        GetWindowRect(h, &origRc);
        UINT origDpi = ui::queryWindowDpi(h);

        RECT s200 = sendDpiOuter(h, 192, 680, 480, 60, 60, true);
        int w200 = 0, h200 = 0; rectWH(h, w200, h200);
        bool ok200 = nearScale(ctx.mainWnd.dpiScale(), 2.0f) &&
                     w200 == (s200.right - s200.left) && h200 == (s200.bottom - s200.top);
        LRESULT cap200 = hitClientDip(h, 120.0f, 20.0f, 2.0f);
        LRESULT cls200 = hitClientDip(h, 680.0f - 23.0f, 20.0f, 2.0f);

        RECT s100 = sendDpiOuter(h, 96, 680, 480, 80, 80, true);
        int w100 = 0, h100 = 0; rectWH(h, w100, h100);
        bool ok100 = nearScale(ctx.mainWnd.dpiScale(), 1.0f) &&
                     w100 == (s100.right - s100.left) && h100 == (s100.bottom - s100.top);
        LRESULT cap100 = hitClientDip(h, 120.0f, 20.0f, 1.0f);
        LRESULT cls100 = hitClientDip(h, 680.0f - 23.0f, 20.0f, 1.0f);
        LRESULT max100 = hitClientDip(h, 680.0f - 69.0f, 20.0f, 1.0f);
        LRESULT min100 = hitClientDip(h, 680.0f - 115.0f, 20.0f, 1.0f);

        mainOk = ok200 && ok100 && cap200 == HTCAPTION && cls200 == HTCLOSE &&
                 cap100 == HTCAPTION && cls100 == HTCLOSE && max100 == HTMAXBUTTON && min100 == HTMINBUTTON;
        mainDiag = "200=" + std::to_string(w200) + "x" + std::to_string(h200) +
                   " 100=" + std::to_string(w100) + "x" + std::to_string(h100) +
                   "(exp " + std::to_string(s100.right - s100.left) + "x" + std::to_string(s100.bottom - s100.top) + ")" +
                   " hit100=" + std::to_string(cap100) + "/" + std::to_string(cls100);

        SendMessageW(h, WM_DPICHANGED, MAKEWPARAM(origDpi, origDpi), reinterpret_cast<LPARAM>(&origRc));
        ctx.mainWnd.hide();
        qa::pumpMessages(40);
    }

    // 2) SettingsWindow + Modal Dialog: 150% -> 100% must not clamp 740x560 DIPs to stale 1020x810 minTrackSize
    bool setOk = false, modalOk = false;
    std::string setDiag, modalDiag;
    {
        ctx.settings.show(ctx.hInst, ctx.ctrlHwnd, ctx.cfg, &ctx.modelMgr, [](const AppConfig&) {});
        qa::pumpMessages(100);
        HWND hs = ctx.settings.hwnd();

        RECT s150 = sendDpiOuter(hs, 144, 740, 560, 60, 60, true);
        int w150 = 0, h150 = 0; rectWH(hs, w150, h150);
        bool ok150 = nearScale(ctx.settings.dpiScale(), 1.5f) &&
                     w150 == (s150.right - s150.left) && h150 == (s150.bottom - s150.top);

        RECT s100 = sendDpiOuter(hs, 96, 740, 560, 80, 80, true);
        int w100 = 0, h100 = 0; rectWH(hs, w100, h100);
        bool ok100 = nearScale(ctx.settings.dpiScale(), 1.0f) &&
                     w100 == (s100.right - s100.left) && h100 == (s100.bottom - s100.top);
        LRESULT cap100 = hitClientDip(hs, 120.0f, 20.0f, 1.0f);
        LRESULT cls100 = hitClientDip(hs, 740.0f - 23.0f, 20.0f, 1.0f);
        setOk = ok150 && ok100 && cap100 == HTCAPTION && cls100 == HTCLOSE;
        setDiag = "150=" + std::to_string(w150) + "x" + std::to_string(h150) +
                  " 100=" + std::to_string(w100) + "x" + std::to_string(h100) +
                  "(exp " + std::to_string(s100.right - s100.left) + "x" + std::to_string(s100.bottom - s100.top) + ")";

        // NativeModalDialogBase (ModelLibraryDialog)
        ctx.settings.selectTab(2);
        ctx.settings.openModelLibraryModalForQa(true);
        qa::pumpMessages(100);
        HWND hm = ctx.settings.modelLibraryDialogHwnd();
        if (hm) {
            DWORD st = static_cast<DWORD>(GetWindowLongPtrW(hm, GWL_STYLE));
            DWORD ex = static_cast<DWORD>(GetWindowLongPtrW(hm, GWL_EXSTYLE));
            RECT m150 = sendDpiOuter(hm, 144, 780, 620, 90, 90, false, st, ex);
            int mw150 = 0, mh150 = 0; rectWH(hm, mw150, mh150);
            bool mOk150 = nearScale(ctx.settings.modelLibraryDialogDpiScaleForQa(), 1.5f) &&
                          mw150 == (m150.right - m150.left) && mh150 == (m150.bottom - m150.top);
            RECT m100 = sendDpiOuter(hm, 96, 780, 620, 100, 100, false, st, ex);
            int mw100 = 0, mh100 = 0; rectWH(hm, mw100, mh100);
            bool mOk100 = nearScale(ctx.settings.modelLibraryDialogDpiScaleForQa(), 1.0f) &&
                          mw100 == (m100.right - m100.left) && mh100 == (m100.bottom - m100.top);
            modalOk = mOk150 && mOk100;
            modalDiag = "100=" + std::to_string(mw100) + "x" + std::to_string(mh100) +
                        " sc=" + std::to_string(ctx.settings.modelLibraryDialogDpiScaleForQa());
        }
        ctx.settings.openModelLibraryModalForQa(false);
        ctx.settings.close();
        qa::pumpMessages(50);
    }

    // 3) OnboardingWindow: must update dpiScale_ on WM_DPICHANGED & keep custom titlebar hit-testing aligned
    bool onbOk = false;
    std::string onbDiag;
    {
        ctx.onboarding.show(ctx.hInst, ctx.cfg, &ctx.dictDownloader, &ctx.modelMgr, [](const AppConfig&, bool) {});
        qa::pumpMessages(100);
        HWND ho = ctx.onboarding.hwnd();

        RECT s150 = sendDpiOuter(ho, 144, 700, 580, 60, 60, true);
        int w150 = 0, h150 = 0; rectWH(ho, w150, h150);
        bool ok150 = nearScale(ctx.onboarding.dpiScale(), 1.5f) &&
                     w150 == (s150.right - s150.left) && h150 == (s150.bottom - s150.top);
        LRESULT cls150 = hitClientDip(ho, 700.0f - 23.0f, 20.0f, 1.5f);

        RECT s100 = sendDpiOuter(ho, 96, 700, 580, 80, 80, true);
        int w100 = 0, h100 = 0; rectWH(ho, w100, h100);
        bool ok100 = nearScale(ctx.onboarding.dpiScale(), 1.0f) &&
                     w100 == (s100.right - s100.left) && h100 == (s100.bottom - s100.top);
        LRESULT cap100 = hitClientDip(ho, 140.0f, 20.0f, 1.0f);
        LRESULT topEdge100 = hitClientDip(ho, 200.0f, 2.0f, 1.0f);
        LRESULT cls100 = hitClientDip(ho, 700.0f - 23.0f, 20.0f, 1.0f);

        onbOk = ok150 && ok100 && cls150 == HTCLOSE &&
                cap100 == HTCAPTION && topEdge100 == HTCAPTION && cls100 == HTCLOSE;
        onbDiag = "100=" + std::to_string(w100) + "x" + std::to_string(h100) +
                  " sc=" + std::to_string(ctx.onboarding.dpiScale()) +
                  " hit=" + std::to_string(cap100) + "/" + std::to_string(topEdge100) + "/" + std::to_string(cls100);
        ctx.onboarding.close();
        qa::pumpMessages(50);
    }

    rep.check("Cross-monitor WM_DPICHANGED scaling, min-track & chrome hit-test (Main/Settings/Onboarding/Modal)",
              mainOk && setOk && onbOk && modalOk,
              "main[" + mainDiag + "] set[" + setDiag + "] onb[" + onbDiag + "] modal[" + modalDiag + "]");
}

void runLeakStressQa(QaAppContext& ctx, qa::Reporter& rep, qa::LiveSamples& samples) {
    AppConfig darkCfg = ctx.cfg; darkCfg.theme = "dark";
    AppConfig lightCfg = ctx.cfg; lightCfg.theme = "light";
    if (!samples.ai.ok) {
        samples.ai.ok = true;
        samples.ai.word = "ubiquitous";
        samples.ai.providerLabel = "Local VLM";
        samples.ai.contextMeaning = "\xE6\x97\xA0\xE5\xA4\x84\xE4\xB8\x8D\xE5\x9C\xA8\xE7\x9A\x84";
        samples.ai.sentence = highlightWordInSentence("Networks have become ubiquitous across cities.", "ubiquitous");
        samples.ai.translation = parseHighlightMarkers("\xE7\xBD\x91\xE7\xBB\x9C\xE5\x9C\xA8\xE5\x9F\x8E\xE5\xB8\x82\xE4\xB8\xAD\xE5\xB7\xB2[[\xE6\x97\xA0\xE5\xA4\x84\xE4\xB8\x8D\xE5\x9C\xA8]]\xE3\x80\x82");
    }

    std::string breakdown;
    auto runBatch = [&](int popupN, int mainN, int setN) {
        WordHighlightAnchor anc; anc.enableContentWatch = false;
        WordBackdropStyle bg;
        auto m0 = qa::captureProcessResources();
        for (int i = 0; i < popupN; ++i) {
            bg.isDarkBackdrop = (i % 2 == 0);
            ctx.wordHighlight.showWord(200 + i, samples.ocr.wordRect, samples.img.dpi, samples.img.monitorRect, bg, {}, anc, 120.0f, true);
            ctx.wordHighlight.finishAnimationsNow();
            ctx.popup.showOffline(200 + i, samples.dict, samples.ocr, samples.img, (i % 2 == 0) ? darkCfg : lightCfg, true);
            ctx.popup.applyAiResult(200 + i, samples.ai);
            ctx.popup.finishAnimationsNow();
            ctx.popup.hide();
            ctx.wordHighlight.hideImmediate();
        }
        auto m1 = qa::captureProcessResources();
        ctx.mainWnd.showAndFocus();
        static const char* kWords[] = { "ephemeral", "ubiquitous", "render", "resilient", "HWND" };
        for (int i = 0; i < mainN; ++i) {
            ctx.mainWnd.setQueryAndTrigger(kWords[i % 5], false);
            qa::pumpMessages(10);
        }
        ctx.mainWnd.setQueryAndTrigger("", false);
        ctx.mainWnd.hide();
        auto m2 = qa::captureProcessResources();
        std::string setSteps;
        size_t prevSetKb = m2.privateKB;
        for (int i = 0; i < setN; ++i) {
            ctx.settings.show(ctx.hInst, ctx.ctrlHwnd, (i % 2) ? darkCfg : lightCfg, &ctx.modelMgr, [](const AppConfig&) {});
            qa::pumpMessages(20);
            ctx.settings.close();
            auto mi = qa::captureProcessResources();
            int dk = static_cast<int>(mi.privateKB) - static_cast<int>(prevSetKb);
            if (std::abs(dk) >= 1024) setSteps += " #" + std::to_string(i) + "=" + std::to_string(dk);
            prevSetKb = mi.privateKB;
        }
        qa::pumpMessages(80);
        auto m3 = qa::captureProcessResources();
        int tailDk = static_cast<int>(m3.privateKB) - static_cast<int>(prevSetKb);
        if (std::abs(tailDk) >= 1024) setSteps += " tail=" + std::to_string(tailDk);
        breakdown += " [pop=" + std::to_string(static_cast<int>(m1.privateKB) - static_cast<int>(m0.privateKB)) +
                     " main=" + std::to_string(static_cast<int>(m2.privateKB) - static_cast<int>(m1.privateKB)) +
                     " set=" + std::to_string(static_cast<int>(m3.privateKB) - static_cast<int>(m2.privateKB)) +
                     setSteps + "]";
    };

    runBatch(30, 5, 4);   qa::pumpMessages(150); qa::ResourceSnapshot s0 = qa::captureProcessResources();
    runBatch(100, 15, 6); qa::pumpMessages(150); qa::ResourceSnapshot s1 = qa::captureProcessResources();
    runBatch(200, 30, 12); qa::pumpMessages(150); qa::ResourceSnapshot s2 = qa::captureProcessResources();

    int dGdi = static_cast<int>(s2.gdiObjects) - static_cast<int>(s0.gdiObjects);
    int dUser = static_cast<int>(s2.userObjects) - static_cast<int>(s0.userObjects);
    int dHnd = static_cast<int>(s2.handles) - static_cast<int>(s0.handles);
    int dMem1 = static_cast<int>(s1.privateKB) - static_cast<int>(s0.privateKB);
    int dMem2 = static_cast<int>(s2.privateKB) - static_cast<int>(s1.privateKB);
    int dMemTot = static_cast<int>(s2.privateKB) - static_cast<int>(s0.privateKB);

    bool stable = (dGdi <= 2 && dUser <= 2 && dHnd <= 8 && dMem2 < 6144 && dMemTot < 8192);
    rep.check("Long-running steady-state leak test (300 popups + 45 main + 18 settings)", stable,
              "dGDI=" + std::to_string(dGdi) + " dUSER=" + std::to_string(dUser) + " dHandles=" + std::to_string(dHnd) +
              " dMem100=" + std::to_string(dMem1) + "KB dMemNext200=" + std::to_string(dMem2) + "KB dMemTot=" + std::to_string(dMemTot) + "KB" +
              " (GDI=" + std::to_string(s2.gdiObjects) + " USER=" + std::to_string(s2.userObjects) +
              " H=" + std::to_string(s2.handles) + " MemMB=" + std::to_string(s2.privateKB / 1024) + ")" + breakdown);
}

} // namespace

int runQaSuite(QaAppContext& ctx, const std::wstring& outDir) {
    CreateDirectoryW(outDir.c_str(), nullptr);
    qa::Reporter rep;

    // 0) Startup, hook thread & async dictionary load
    rep.check("Non-blocking startup (UI ready < 300ms)", ctx.initElapsedMs < 300.0,
              std::to_string(static_cast<int>(ctx.initElapsedMs)) + "ms");
    rep.check("Dedicated isolated hook thread (zero cursor jam)",
              ctx.hotkeys.hookThreadId() != 0 && ctx.hotkeys.hookThreadId() != GetCurrentThreadId(),
              "uiTid=" + std::to_string(GetCurrentThreadId()) + " hookTid=" + std::to_string(ctx.hotkeys.hookThreadId()));
    rep.check("Live async status displayed immediately on boot",
              !ctx.mainWnd.aiStatusText().empty(), "status='" + ctx.mainWnd.aiStatusText() + "'");

    for (int i = 0; i < 50 && ctx.totalLoadedEntries() == 0; ++i) qa::pumpMessages(20);
    rep.check("Async dictionary load completed", ctx.totalLoadedEntries() > 700000,
              std::to_string(ctx.totalLoadedEntries()) + " entries");

    // 0b) Live Concurrent-Loading Anti-Freeze Watchdog
    if (qa::qaSectionEnabled(ctx, "startup", true)) {
        runAntiFreezeWatchdogQa(ctx, rep);
    }

    // Wait non-blockingly for managed llama-server warmup (skipped in fast --qa-smoke or non-VLM filters)
    const bool wantLocalVlm = !ctx.isSmoke && qa::qaSectionEnabled(ctx, "vlm", true);
    bool healthy = false;
    if (wantLocalVlm) {
        int port = ctx.cfg.ai.managedLlama.port > 0 ? ctx.cfg.ai.managedLlama.port : 18080;
        uint64_t deadline = GetTickCount64() + 35000ULL;
        while (GetTickCount64() < deadline) {
            qa::pumpMessages(80);
            if (ctx.mainWnd.aiReady()) { healthy = true; break; }
        }
        if (!healthy) {
            healthy = LocalRuntimeManager::waitUntilHealthy(port, 5000);
            qa::pumpMessages(100);
        }
        rep.check("Local llama-server health & async ready status", healthy && ctx.mainWnd.aiReady(),
                  "port " + std::to_string(port) + " | status='" + ctx.mainWnd.aiStatusText() + "'");

        if (DWORD llamaPid = ctx.localRuntime.primaryProcessId(); llamaPid != 0) {
            HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, llamaPid);
            DWORD prio = hProc ? GetPriorityClass(hProc) : 0;
            if (hProc) CloseHandle(hProc);
            rep.check("Managed llama-server runs at BELOW_NORMAL priority", prio == BELOW_NORMAL_PRIORITY_CLASS,
                      "pid=" + std::to_string(llamaPid) + " prio=" + std::to_string(prio));
        }
        if (healthy) {
            std::string msgStr;
            bool connOk = AiClient::testConnection(ctx.cfg.ai.effectivePrimaryEndpoint(),
                                                   ctx.cfg.ai.effectivePrimaryModel(),
                                                   ctx.cfg.ai.effectivePrimaryApiKey(), msgStr);
            rep.check("Local VLM warmup ping", connOk, msgStr);
        }
    }

    // 1) MainWindow Home + Typed Word + Typed Full Sentence + Display/DPI recovery
    if (qa::qaSectionEnabled(ctx, "main", true)) {
        if (!healthy) ctx.mainWnd.setAiServerStatus("Offline", false);
        ctx.mainWnd.showAndFocus(); qa::pumpMessages(180);
        rep.check("MainWindow Home UI capture", qa::saveHwndToPng(ctx.mainWnd.hwnd(), outDir + L"\\qa_9_main_home.png"));

        ctx.mainWnd.setQueryAndTrigger("ephemeral", healthy); qa::pumpMessages(healthy ? 2500 : 180);
        rep.check("MainWindow word lookup + AI capture", qa::saveHwndToPng(ctx.mainWnd.hwnd(), outDir + L"\\qa_10_main_word.png"));

        if (healthy) {
            ctx.mainWnd.setQueryAndTrigger("homeostacis", true);
            for (int wait = 0; wait < 80; ++wait) {
                qa::pumpMessages(100);
                if (!ctx.mainWnd.displayedTypoOriginal().empty()) break;
            }
            qa::pumpMessages(120);
            const std::string mainHw = ctx.mainWnd.displayedHeadword();
            const std::string mainTypo = ctx.mainWnd.displayedTypoOriginal();
            bool mainTypoSnap = qa::saveHwndToPng(ctx.mainWnd.hwnd(), outDir + L"\\qa_10b_main_typo_homeostasis.png");
            rep.check("MainWindow formal spelling typo fix ('homeostacis' -> 'homeostasis')",
                      mainTypoSnap && toLowerAscii(mainHw) == "homeostasis" && mainTypo == "homeostacis",
                      "hw='" + mainHw + "' typoOrig='" + mainTypo + "'");
        }

        ctx.mainWnd.setQueryAndTrigger("The ephemeral beauty of spring blossoms fades within days.", healthy);
        if (healthy) {
            for (int wait = 0; wait < 80; ++wait) {
                qa::pumpMessages(100);
                if (!ctx.mainWnd.isAiLoadingForQa()) break;
            }
            qa::pumpMessages(120);
        } else {
            qa::pumpMessages(180);
        }
        const std::string mainSentTr = ctx.mainWnd.displayedTranslationForQa();
        const bool mainSentClean = !healthy || (!mainSentTr.empty() &&
                                                mainSentTr.find("translation:") == std::string::npos &&
                                                mainSentTr.find("alignments") == std::string::npos);
        rep.check("MainWindow sentence translation capture",
                  qa::saveHwndToPng(ctx.mainWnd.hwnd(), outDir + L"\\qa_11_main_sentence.png") && mainSentClean,
                  healthy ? ("tr='" + mainSentTr + "'") : "");

        ctx.capture.invalidate();
        ctx.popup.handleDisplayOrDpiChange();
        ctx.wordHighlight.handleDisplayOrDpiChange();
        ctx.mainWnd.handleDisplayOrThemeChange();
        qa::pumpMessages(100);
        rep.check("Display/HDR/DPI change recovery", ctx.mainWnd.isVisible());
        ctx.mainWnd.hide();
    }

    // 1b) Live end-to-end GUI interaction checks (HoverOrchestrator + DropdownOverlay HWND mouse click)
    qa::runLiveInteractionSmokeQa(ctx, rep, outDir);

    // 2, 2b, 2d) OCR, VLM, Multilingual, Highlight & Visual Context checks
    qa::LiveSamples samples;
    if (qa::qaSectionEnabled(ctx, "ocr", false)) {
        samples = qa::runOcrAndVisionQa(ctx, rep, outDir, healthy);
    }

    // 2c, 3) Onboarding & Settings UI checks
    if (qa::qaSectionEnabled(ctx, "settings", false)) {
        runOnboardingAndSettingsQa(ctx, rep, outDir);
    }

    // 3a) Cross-monitor WM_DPICHANGED scaling & custom chrome hit-test verification
    if (qa::qaSectionEnabled(ctx, "dpi", true)) {
        runCrossMonitorDpiQa(ctx, rep);
    }

    // 3b) Streaming Side-by-Side Paragraph Translation Popup (Dark streaming + Light completed)
    if (qa::qaSectionEnabled(ctx, "popup", true)) {
    {
        CapturedImage cap = samples.img;
        if (cap.monitorRect.empty()) {
            cap.dpi = 96;
            cap.monitorRect = { 0, 0, 1920, 1080 };
            cap.workRect = { 0, 0, 1920, 1040 };
        }
        RectI box{ cap.workRect.left + 120, cap.workRect.top + 160,
                   cap.workRect.left + 620, cap.workRect.top + 380 };

        AppConfig darkPara = ctx.cfg; darkPara.theme = "dark"; darkPara.uiLanguage = "zh-Hans";
        ctx.popup.showParagraphPending(9001, box, cap, darkPara, "Built-in \xC2\xB7 qwen3-vl-4b");
        ctx.popup.appendParagraphStreamChunk(9001, "\xE8\xBF\x99\xE6\x98\xAF\xE4\xB8\x80\xE6\xAE\xB5\xE5\xAE\x9E\xE6\x97\xB6\xE6\xB5\x81\xE5\xBC\x8F\xE8\xBE\x93\xE5\x87\xBA\xE7\x9A\x84\xE6\x95\xB4\xE6\xAE\xB5\xE7\xBF\xBB\xE8\xAF\x91\xE3\x80\x82");
        ctx.popup.appendParagraphStreamChunk(9001, "\xE6\x8C\x89\xE4\xBD\x8F\xE9\xBC\xA0\xE6\xA0\x87\xE4\xBE\xA7\xE9\x94\xAE 5 \xE6\xA1\x86\xE9\x80\x89\xE5\x90\x8E\xE7\xAB\x8B\xE5\x8D\xB3\xE5\x9C\xA8\xE6\x97\x81\xE5\xBC\xB9\xE5\x87\xBA\xEF\xBC\x8C\xE4\xB8\x8D\xE6\x98\xBE\xE7\xA4\xBA\xE5\x8E\x9F\xE6\x96\x87\xEF\xBC\x8C\xE4\xB8\x94\xE4\xB8\x8D\xE5\x8F\x97 200ms \xE5\xBB\xB6\xE8\xBF\x9F\xE5\xBD\xB1\xE5\x93\x8D\xE3\x80\x82");
        qa::pumpMessages(240);
        bool placedSide = ctx.popup.visibleCardScreenRect().left >= box.right;
        bool paraPinBtnValid = !ctx.popup.pinButtonRectDip().empty() && !ctx.popup.isPinned();
        bool midSnap = ctx.popup.saveCardSnapshotPng(outDir + L"\\qa_40_para_stream_dark.png");
        ctx.popup.finishParagraphStream(9001, true, "Built-in \xC2\xB7 qwen3-vl-4b");
        ctx.popup.finishAnimationsNow();
        bool doneDark = !ctx.popup.isStreamingParagraph() && !ctx.popup.displayedParagraphText().empty();
        ctx.popup.setPinned(true);
        ctx.lookup.onPopupDismissed(true);
        bool paraPinnedStayedOpen = ctx.popup.isVisible() && ctx.popup.isPinned();
        bool paraPinnedSnap = ctx.popup.saveCardSnapshotPng(outDir + L"\\qa_41b_para_pinned_dark.png");
        ctx.popup.togglePin();
        bool paraUnpinned = !ctx.popup.isPinned();
        ctx.lookup.onPopupDismissed(false);
        bool paraDismissedAfterUnpin = !ctx.popup.isVisible();
        ctx.popup.hide();

        AppConfig lightPara = ctx.cfg; lightPara.theme = "light"; lightPara.uiLanguage = "en";
        ctx.popup.showParagraphPending(9002, box, cap, lightPara, "Gemini \xC2\xB7 gemini-3.5-flash-lite");
        ctx.popup.appendParagraphStreamChunk(9002, "This side-by-side popup streams the translated paragraph directly beside your selected box without repeating the original text, expanding smoothly as lines arrive.");
        ctx.popup.finishParagraphStream(9002, true, "Gemini \xC2\xB7 gemini-3.5-flash-lite");
        ctx.popup.finishAnimationsNow();
        bool doneLightSnap = ctx.popup.saveCardSnapshotPng(outDir + L"\\qa_41_para_done_light.png", 0xECEFF4);
        ctx.popup.hide();

        rep.check("Side-by-side streaming paragraph popup (dark stream + light final)",
                  placedSide && midSnap && doneDark && doneLightSnap);
        rep.check("Paragraph popup pin button & dismiss lock",
                  paraPinBtnValid && paraPinnedStayedOpen && paraPinnedSnap && paraUnpinned && paraDismissedAfterUnpin);
    }

    // 3b-2) Collapsed Sense-Reel VSync Smooth Scroll (Zero Layout Jump) & Subtle Expanded Sense Highlight
    {
        CapturedImage cap = samples.img;
        if (cap.monitorRect.empty()) {
            cap.dpi = 96;
            cap.monitorRect = { 0, 0, 1920, 1080 };
            cap.workRect = { 0, 0, 1920, 1040 };
        }
        OcrHit recHit;
        recHit.found = true;
        recHit.word = recHit.rawToken = "record";
        recHit.wordRect = { cap.workRect.left + 260, cap.workRect.top + 180,
                            cap.workRect.left + 332, cap.workRect.top + 204 };
        recHit.sentence = "They plan to record a live album tonight.";

        DictEntry recDe;
        recDe.found = true;
        recDe.headword = "record";
        recDe.phonetic = "\xCB\x88rek\xC9\x99rd";
        recDe.tags = "A2 \xC2\xB7 CET4";
        recDe.source = "Open Learner Dict";
        DictSourceBlock blk;
        blk.source = recDe.source;
        blk.headword = "record";
        blk.phonetic = recDe.phonetic;
        blk.fullSections.push_back({ "n.", {
            "1. [C] \xE8\xAE\xB0\xE5\xBD\x95\xEF\xBC\x9B\xE8\xAE\xB0\xE8\xBD\xBD  \xC2\xB7  a written account kept for the future",
            "\xE2\x96\xB8 keep a record  \xE4\xBD\x9C\xE8\xAE\xB0\xE5\xBD\x95",
            "2. [C] \xE5\x94\xB1\xE7\x89\x87  \xC2\xB7  a thin round plastic disc carrying music",
            "3. [C] \xEF\xBC\x88\xE5\xB0\xA4\xE6\x8C\x87\xE4\xBD\x93\xE8\x82\xB2\xEF\xBC\x89\xE6\x9C\x80\xE9\xAB\x98\xE7\xBA\xAA\xE5\xBD\x95  \xC2\xB7  the best result ever reached"
        }, false });
        blk.fullSections.push_back({ "v.", {
            "1. [vt.] \xE8\xAE\xB0\xE5\xBD\x95\xEF\xBC\x9B\xE5\xBD\x95\xE4\xB8\x8B  \xC2\xB7  to keep a permanent account of facts",
            "2. [vt., vi.] \xE5\xBD\x95\xE5\x88\xB6\xEF\xBC\x9B\xE5\xBD\x95\xEF\xBC\x88\xE9\x9F\xB3\xEF\xBC\x89  \xC2\xB7  to store sounds or moving pictures",
            "\xE2\x96\xB8 record an album  \xE5\xBD\x95\xE5\x88\xB6\xE4\xB8\x93\xE8\xBE\x91"
        }, false });
        blk.fullSections.push_back({ "\xE5\xB8\xB8\xE7\x94\xA8\xE6\x90\xAD\xE9\x85\x8D", {
            "\xE2\x80\xA2 break a record [v + n] \xE2\x80\x94 \xE6\x89\x93\xE7\xA0\xB4\xE7\xBA\xAA\xE5\xBD\x95",
            "\xE2\x80\xA2 off the record \xE2\x80\x94 \xE7\xA7\x81\xE4\xB8\x8B\xE5\x9C\xB0\xEF\xBC\x9B\xE9\x9D\x9E\xE6\xAD\xA3\xE5\xBC\x8F\xE5\x9C\xB0"
        }, true });
        recDe.dictBlocks.push_back(blk);

        AppConfig reelCfg = ctx.cfg; reelCfg.theme = "dark"; reelCfg.uiLanguage = "zh-Hans";
        ctx.popup.showOffline(9008, recDe, recHit, cap, reelCfg, true);
        const float offlineHBefore = ctx.popup.offlineContentHeightForQa();

        AiExplainResult recAi;
        recAi.ok = true;
        recAi.word = "record";
        recAi.providerLabel = "Gemini \xC2\xB7 gemini-3.5-flash-lite";
        recAi.contextMeaning = "v. \xE5\xBD\x95\xE5\x88\xB6\xEF\xBC\x9B\xE5\xBD\x95\xE9\x9F\xB3";
        recAi.sentence = highlightWordInSentence(recHit.sentence, "record");
        recAi.translation = parseHighlightMarkers("\xE4\xBB\x96\xE4\xBB\xAC\xE8\xAE\xA1\xE5\x88\x92\xE4\xBB\x8A\xE6\x99\x9A[[\xE5\xBD\x95\xE5\x88\xB6]]\xE4\xB8\x80\xE5\xBC\xA0\xE7\x8E\xB0\xE5\x9C\xBA\xE4\xB8\x93\xE8\xBE\x91\xE3\x80\x82");

        ctx.popup.applyAiResult(9008, recAi);
        qa::pumpMessages(60); // Live VSync ticks mid-glide
        const float midReelY = ctx.popup.blockReelScrollYForQa(0);
        const float offlineHMid = ctx.popup.offlineContentHeightForQa();
        ctx.popup.finishAnimationsNow();
        const float finalReelY = ctx.popup.blockReelScrollYForQa(0);
        const float offlineHAfter = ctx.popup.offlineContentHeightForQa();
        const int matchedReel = ctx.popup.blockMatchedReelIdxForQa(0);
        bool snapCollapsedReel = ctx.popup.saveCardSnapshotPng(outDir + L"\\qa_44_sense_reel_collapsed_dark.png", 0x181C26);

        ctx.popup.toggleDictBlockExpandForQa(0);
        ctx.popup.finishAnimationsNow();
        const int matchedExpandedRow = ctx.popup.blockMatchedRowIdxForQa(0);
        bool snapExpandedHl = ctx.popup.saveCardSnapshotPng(outDir + L"\\qa_45_sense_highlight_expanded_dark.png", 0x181C26);
        ctx.popup.hide();

        const bool zeroOfflineJump = (std::fabs(offlineHMid - offlineHBefore) < 0.01f) &&
                                     (std::fabs(offlineHAfter - offlineHBefore) < 0.01f);
        rep.check("Collapsed sense-reel VSync scroll (zero offline layout jump) & subtle expanded sense highlight",
                  zeroOfflineJump && matchedReel == 4 && midReelY > 0.5f && finalReelY >= midReelY &&
                  matchedExpandedRow == 5 && snapCollapsedReel && snapExpandedHl,
                  "h0=" + std::to_string(offlineHBefore) + " hAfter=" + std::to_string(offlineHAfter) +
                  " reelIdx=" + std::to_string(matchedReel) + " midY=" + std::to_string(midReelY) +
                  " endY=" + std::to_string(finalReelY) + " expRow=" + std::to_string(matchedExpandedRow));
    }

    // 3c) Interactive Bilingual Word-Alignment Hover Highlighting & Click-to-Speak TTS (Dark + Light)
    {
        CapturedImage cap = samples.img;
        if (cap.monitorRect.empty()) {
            cap.dpi = 96;
            cap.monitorRect = { 0, 0, 1920, 1080 };
            cap.workRect = { 0, 0, 1920, 1040 };
        }
        OcrHit hit;
        hit.found = true;
        hit.word = hit.rawToken = "ephemeral";
        hit.wordRect = { cap.workRect.left + 260, cap.workRect.top + 180,
                         cap.workRect.left + 350, cap.workRect.top + 204 };
        hit.sentence = "The ephemeral beauty of the cherry blossoms fades within days.";
        DictEntry de = ctx.dictMgr.lookup("ephemeral");
        if (!de.found) { de.found = true; de.headword = "ephemeral"; de.phonetic = "\xC9\xAA\xCB\x88""fem\xC9\x99r\xC9\x99l"; }

        AiExplainResult alignAi;
        alignAi.ok = true;
        alignAi.word = "ephemeral";
        alignAi.providerLabel = "Built-in \xC2\xB7 qwen3-vl-4b";
        alignAi.contextMeaning = "\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D\xE7\x9A\x84\xEF\xBC\x88\xE5\xBD\xA2\xE5\xAE\xB9\xE6\xA8\xB1\xE8\x8A\xB1\xE8\x8A\xB1\xE6\x9C\x9F\xE6\x9E\x81\xE7\x9F\xAD\xEF\xBC\x89";
        alignAi.sentence = highlightWordInSentence(hit.sentence, "ephemeral");
        alignAi.translation = parseHighlightMarkers("\xE6\xA8\xB1\xE8\x8A\xB1[[\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D]]\xE7\x9A\x84\xE7\xBE\x8E\xE5\x9C\xA8\xE5\x87\xA0\xE5\xA4\xA9\xE5\x86\x85\xE4\xBE\xBF\xE4\xBC\x9A\xE6\xB6\x88\xE9\x80\x9D\xE3\x80\x82");
        alignAi.alignments = resolveWordAlignments(alignAi.sentence, alignAi.translation, {
            { "ephemeral", "\xE8\xBD\xAC\xE7\x9E\xAC\xE5\x8D\xB3\xE9\x80\x9D" },
            { "beauty", "\xE7\xBE\x8E" },
            { "cherry blossoms", "\xE6\xA8\xB1\xE8\x8A\xB1" },
            { "fades", "\xE6\xB6\x88\xE9\x80\x9D" },
            { "within days", "\xE5\x9C\xA8\xE5\x87\xA0\xE5\xA4\xA9\xE5\x86\x85" }
        });

        AppConfig darkAlignCfg = ctx.cfg; darkAlignCfg.theme = "dark"; darkAlignCfg.uiLanguage = "zh-Hans";
        ctx.popup.showOffline(9011, de, hit, cap, darkAlignCfg, true);
        ctx.popup.applyAiResult(9011, alignAi);
        ctx.popup.finishAnimationsNow();
        bool hasAllPairs = (ctx.popup.sentenceAlignmentCount() == 5);
        // Hover "cherry blossoms" (index 2) on Source side -> highlights both "cherry blossoms" & "樱花" in amber while "ephemeral" & "转瞬即逝" stay cyan
        bool hoverSrcOk = ctx.popup.setSentenceHoverAlignmentForQa(2, ui::SentenceSide::Source);
        bool snapHoverDark = ctx.popup.saveCardSnapshotPng(outDir + L"\\qa_42_align_hover_dark.png", 0x181C26);
        std::string clickedSrc = ctx.popup.clickSentenceWordForQa(2, ui::SentenceSide::Source);
        ctx.popup.clearSentenceHoverForQa();
        ctx.popup.hide();

        AppConfig lightAlignCfg = ctx.cfg; lightAlignCfg.theme = "light"; lightAlignCfg.uiLanguage = "en";
        ctx.popup.showOffline(9012, de, hit, cap, lightAlignCfg, true);
        ctx.popup.applyAiResult(9012, alignAi);
        ctx.popup.finishAnimationsNow();
        // Hover "消逝" (index 3) on Translation side -> highlights both "消逝" & "fades" in amber while "ephemeral" & "转瞬即逝" stay blue
        bool hoverTrOk = ctx.popup.setSentenceHoverAlignmentForQa(3, ui::SentenceSide::Translation);
        bool snapHoverLight = ctx.popup.saveCardSnapshotPng(outDir + L"\\qa_42b_align_hover_light.png", 0xECEFF4);
        std::string clickedTr = ctx.popup.clickSentenceWordForQa(3, ui::SentenceSide::Translation);
        ctx.popup.clearSentenceHoverForQa();
        bool wordPinBtnValid = !ctx.popup.pinButtonRectDip().empty() && !ctx.popup.isPinned();
        ctx.popup.setPinned(true);
        ctx.lookup.onPopupDismissed(false);
        bool wordPinnedStayedOpen = ctx.popup.isVisible() && ctx.popup.isPinned();
        bool wordPinnedSnap = ctx.popup.saveCardSnapshotPng(outDir + L"\\qa_41c_word_pinned_light.png", 0xECEFF4);
        ctx.popup.togglePin();
        ctx.lookup.onPopupDismissed(false);
        bool wordDismissedAfterUnpin = !ctx.popup.isVisible();
        ctx.popup.hide();

        rep.check("Interactive bilingual hover word-alignment map & click-to-speak TTS (dark + light)",
                  hasAllPairs && hoverSrcOk && snapHoverDark && clickedSrc == "cherry blossoms" &&
                  hoverTrOk && snapHoverLight && clickedTr == "\xE6\xB6\x88\xE9\x80\x9D",
                  "pairs=" + std::to_string(ctx.popup.sentenceAlignmentCount()) +
                  " srcClick='" + clickedSrc + "' trClick='" + clickedTr + "'");
        rep.check("Word popup pin button & dismiss lock",
                  wordPinBtnValid && wordPinnedStayedOpen && wordPinnedSnap && wordDismissedAfterUnpin);
    }
    } // end popup section

    // 3c-2) Live End-to-End Cross-Seam Twitter/X QA:
    //       (A) Korean 4-char noun stem inside 6-char eojeol ("기자회견" in "기자회견에서") -> exact 4-char VLM pickup,
    //           4-syllable pixel highlight without particle overflow, bilingual correspondence & "ko-KR" TTS routing.
    //       (B) Japanese pure-Kanji word ("警戒" in "こういう一見すると...警戒されるようで") -> pre-AI & post-AI
    //           contextual TTS language routing ("ja-JP", never Chinese!) + bilingual source("ja")/translation("zh-CN") click-to-speak.
    if (healthy) {
        {
            qa::TextWindow ko4Wnd;
            qa::TextWindowSpec ks{ 180, 160, 860, 190, 40, 46, 40, 40, RGB(248, 250, 252), RGB(22, 24, 28), 21, L"Malgun Gothic", L"X / Twitter - Chrome" };
            const std::wstring koLine =
                L"\xD2B8\xB7FC\xD504 \xB300\xD1B5\xB839\xC740 \xC624\xB298 \xAE30\xC790\xD68C\xACAC\xC5D0\xC11C \xC9C0\xAE08 \xC0C1\xD669\xC744 \xC124\xBA85\xD588\xB2E4.";
            ko4Wnd.create(ctx.hInst, ks, koLine);
            const std::wstring koPrefix = L"\xD2B8\xB7FC\xD504 \xB300\xD1B5\xB839\xC740 \xC624\xB298 ";
            auto cSyl0 = ko4Wnd.measureWordCenter(0, koPrefix, L"\xAE30");
            auto cSyl1 = ko4Wnd.measureWordCenter(0, koPrefix + L"\xAE30", L"\xC790");
            auto cSyl3 = ko4Wnd.measureWordCenter(0, koPrefix + L"\xAE30\xC790\xD68C", L"\xACAC");
            auto cPart = ko4Wnd.measureWordCenter(0, koPrefix + L"\xAE30\xC790\xD68C\xACAC", L"\xC5D0");

            CapturedImage koImg;
            HoverLookupOutcome koRes = qa::runHoverLookupForQa(
                ctx, cSyl1.first, cSyl1.second, { "en", "ja", "zh", "ko" },
                "Simplified Chinese", true, koImg);
            const AiExplainResult& koAi = koRes.ai;
            AppConfig koCfg = ctx.cfg;
            koCfg.sourceLanguages = { "en", "ja", "zh", "ko" };
            koCfg.targetLanguage = "Simplified Chinese";

            WordLocateHint locHint;
            locHint.allowSyntheticFallback = false;
            attachSentenceContextToLocateHint(koAi.sentence, koAi.word, locHint);
            const RectI hlRect = locateWordRectAtCursor(koImg, koAi.word, locHint);

            const bool exact4CharWord = (koAi.word == "\xEA\xB8\xB0\xEC\x9E\x90\xED\x9A\x8C\xEA\xB2\xAC"); // 기자회견
            const bool coversAll4Syls = !hlRect.empty() &&
                                        hlRect.left < cSyl0.first && hlRect.right > cSyl3.first &&
                                        hlRect.right < cPart.first;
            ctx.popup.showOffline(9021, koRes.hasCorrectedDict ? koRes.finalDict : koRes.initialDict,
                                  koRes.hit, koImg, koCfg, true);
            ctx.popup.applyAiResult(9021, koAi, koRes.hasCorrectedDict ? &koRes.finalDict : nullptr);
            ctx.popup.finishAnimationsNow();
            ctx.popup.speakWord();
            const std::string koSpokenLang = ctx.popup.lastSpokenLangForQa();
            const std::string koBcp47 = resolveTtsLanguage(ctx.popup.lastSpokenTextForQa(), koSpokenLang).bcp47;
            const size_t koAlignCnt = ctx.popup.sentenceAlignmentCount();
            ctx.popup.saveCardSnapshotPng(outDir + L"\\qa_49_korean_4char_seam.png", 0x181C26);
            ctx.popup.hide();

            rep.check("Live Korean 4-char VLM pickup, 4-syllable pixel highlight & correspondence ('\xEA\xB8\xB0\xEC\x9E\x90\xED\x9A\x8C\xEA\xB2\xAC')",
                      koAi.ok && exact4CharWord && coversAll4Syls && koBcp47 == "ko-KR" && koAlignCnt >= 3,
                      "word='" + koAi.word + "' lang='" + koAi.sourceLang + "' tts='" + koBcp47 +
                      "' hl=[" + std::to_string(hlRect.left) + ".." + std::to_string(hlRect.right) +
                      "] syl0=" + std::to_string(cSyl0.first) + " syl3=" + std::to_string(cSyl3.first) +
                      " part=" + std::to_string(cPart.first) + " aligns=" + std::to_string(koAlignCnt));
        }

        {
            qa::TextWindow jaWnd;
            qa::TextWindowSpec js{ 180, 160, 920, 190, 40, 46, 40, 40, RGB(252, 253, 255), RGB(18, 22, 28), 21, L"Yu Gothic UI", L"X / Twitter - Chrome" };
            const std::wstring jaPre =
                L"\x3053\x3046\x3044\x3046\x4E00\x898B\x3059\x308B\x3068\x3059\x3050\x306B\x7F8E\x4EBA\x3068\x308F\x304B\x308B\x306E\x306F\x660E\x3089\x304B\x306B\x7F60\x3060\x3068\x308F\x304B\x308B\x306E\x3067";
            const std::wstring jaWord = L"\x8B66\x6212"; // 警戒 (pure Kanji!)
            const std::wstring jaPost = L"\x3055\x308C\x308B\x3088\x3046\x3067";
            jaWnd.create(ctx.hInst, js, jaPre + jaWord + jaPost);
            auto [jx, jy] = jaWnd.measureWordCenter(0, jaPre, jaWord);

            CapturedImage jaImg;
            HoverLookupOutcome jaRes = qa::runHoverLookupForQa(
                ctx, jx, jy, { "en", "ja", "zh" }, "Simplified Chinese", true, jaImg);
            const AiExplainResult& jaAi = jaRes.ai;

            AppConfig jaCfg = ctx.cfg;
            jaCfg.sourceLanguages = { "en", "ja", "zh" };
            jaCfg.targetLanguage = "Simplified Chinese";

            // Pre-AI check: even before AI finishes, clicking word speaker on pure-Kanji "警戒" in a Japanese line MUST route "ja-JP"!
            OcrHit preHit = jaRes.hit;
            if (preHit.word.empty()) preHit.word = "\xE8\xAD\xA6\xE6\x88\x92";
            if (preHit.sentence.empty()) preHit.sentence = jaAi.sentence.text;
            DictEntry preDe = jaRes.initialDict;
            if (preDe.headword.empty()) { preDe.headword = preDe.queriedWord = "\xE8\xAD\xA6\xE6\x88\x92"; }
            ctx.popup.showOffline(9022, preDe, preHit, jaImg, jaCfg, true);
            ctx.popup.speakWord();
            const std::string preAiBcp47 = resolveTtsLanguage(ctx.popup.lastSpokenTextForQa(), ctx.popup.lastSpokenLangForQa()).bcp47;

            // Post-AI check: headword speaker + source-side inline word -> "ja-JP", translation-side inline word -> "zh-CN"!
            ctx.popup.applyAiResult(9022, jaAi, jaRes.hasCorrectedDict ? &jaRes.finalDict : nullptr);
            ctx.popup.finishAnimationsNow();
            ctx.popup.speakWord();
            const std::string postAiBcp47 = resolveTtsLanguage(ctx.popup.lastSpokenTextForQa(), ctx.popup.lastSpokenLangForQa()).bcp47;

            std::string inlineSrcBcp47, inlineTrBcp47;
            if (ctx.popup.sentenceAlignmentCount() > 0) {
                ctx.popup.clickSentenceWordForQa(0, ui::SentenceSide::Source);
                inlineSrcBcp47 = resolveTtsLanguage(ctx.popup.lastSpokenTextForQa(), ctx.popup.lastSpokenLangForQa()).bcp47;
                ctx.popup.clickSentenceWordForQa(0, ui::SentenceSide::Translation);
                inlineTrBcp47 = resolveTtsLanguage(ctx.popup.lastSpokenTextForQa(), ctx.popup.lastSpokenLangForQa()).bcp47;
            }
            ctx.popup.hide();
            qa::pumpMessages(60);

            rep.check("Live pure-Kanji Japanese ('\xE8\xAD\xA6\xE6\x88\x92') contextual TTS routing ('ja-JP', never Chinese)",
                      jaAi.ok && jaAi.sourceLang == "ja" &&
                      preAiBcp47 == "ja-JP" && postAiBcp47 == "ja-JP" &&
                      (inlineSrcBcp47.empty() || inlineSrcBcp47 == "ja-JP") &&
                      (inlineTrBcp47.empty() || inlineTrBcp47 == "zh-CN"),
                      "aiWord='" + jaAi.word + "' aiLang='" + jaAi.sourceLang +
                      "' preTts='" + preAiBcp47 + "' postTts='" + postAiBcp47 +
                      "' srcInline='" + inlineSrcBcp47 + "' trInline='" + inlineTrBcp47 + "'");
        }
    }

    // 3d) Live Caption Floating Overlay, Toolbar Controls, Transparent Glass & 60-Seg Drag/Resize QA
    if (qa::qaSectionEnabled(ctx, "caption", false)) {
        qa::runLiveCaptionQa(ctx, rep, outDir);
    }

    // 4) Steady-state leak stress test
    if (qa::qaSectionEnabled(ctx, "leak", false)) {
        ctx.caption.shutdownBlocking();
        qa::pumpMessages(600);
        runLeakStressQa(ctx, rep, samples);
    }

    std::ofstream rf(outDir + L"\\qa_report.txt", std::ios::binary);
    rf << rep.str();
    rf.close();
    ctx.shutdown();
    return rep.allPass() ? 0 : 2;
}

} // namespace hoverdict
