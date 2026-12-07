#define PSAPI_VERSION 2

#include "common/config.h"
#include "common/i18n.h"
#include "common/log.h"
#include "common/startup.h"
#include "common/types.h"
#include "common/utf8.h"

#include "ai/ai_client.h"
#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "audio/tts_engine.h"
#include "capture/screen_capture.h"
#include "dict/dict_downloader.h"
#include "dict/dict_manager.h"
#include "input/hotkey_monitor.h"
#include "ocr/winrt_ocr.h"
#include "ui/main_window.h"
#include "ui/onboarding_window.h"
#include "ui/popup_window.h"
#include "ui/word_highlight_overlay.h"
#include "ui/settings_window.h"
#include "ui/tray_icon.h"

#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <objbase.h>
#include <psapi.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <wincodec.h>
#include <wtsapi32.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

namespace {

constexpr wchar_t kControllerClass[] = L"HoverDict_ControllerWnd";

constexpr UINT WM_APP_DRAIN_UI      = WM_APP + 100;
constexpr UINT WM_APP_SHOW_MAIN     = WM_APP + 106;
constexpr UINT WM_APP_DEFERRED_BOOT = WM_APP + 107;

uint32_t getMonitorDpiAtPoint(POINT pt) {
    HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, MONITOR_DPI_TYPE, UINT*, UINT*);
    static GetDpiForMonitorFn fn = []() -> GetDpiForMonitorFn {
        HMODULE mod = LoadLibraryW(L"Shcore.dll");
        return mod ? reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(mod, "GetDpiForMonitor")) : nullptr;
    }();
    if (fn) {
        UINT dx = 96, dy = 96;
        if (SUCCEEDED(fn(hMon, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx >= 96) return dx;
    }
    return 96;
}

bool saveHwndToPng(HWND hwnd, const std::wstring& path) {
    RECT rc{};
    if (!GetWindowRect(hwnd, &rc)) return false;
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return false;

    HDC sdc = GetDC(nullptr);
    HDC mdc = CreateCompatibleDC(sdc);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(mdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) {
        DeleteDC(mdc);
        ReleaseDC(nullptr, sdc);
        return false;
    }
    HGDIOBJ old = SelectObject(mdc, bmp);
    PrintWindow(hwnd, mdc, PW_RENDERFULLCONTENT);

    std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4);
    if (bits) {
        std::memcpy(bgra.data(), bits, bgra.size());
        for (size_t i = 3; i < bgra.size(); i += 4) bgra[i] = 255;
    }

    SelectObject(mdc, old);
    DeleteObject(bmp);
    DeleteDC(mdc);
    ReleaseDC(nullptr, sdc);

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return false;
    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) return false;
    ComPtr<IWICBitmapEncoder> enc;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc))) return false;
    if (FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(enc->CreateNewFrame(&frame, nullptr))) return false;
    if (FAILED(frame->Initialize(nullptr))) return false;
    if (FAILED(frame->SetSize(static_cast<UINT>(w), static_cast<UINT>(h)))) return false;
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&pf))) return false;
    if (FAILED(frame->WritePixels(static_cast<UINT>(h), static_cast<UINT>(w * 4),
                                  static_cast<UINT>(bgra.size()), bgra.data()))) return false;
    if (FAILED(frame->Commit())) return false;
    return SUCCEEDED(enc->Commit());
}

struct OfflinePayload {
    uint64_t requestId = 0;
    DictEntry entry;
    OcrHit ocrHit;
    CapturedImage capInfo;
    WordBackdropStyle wordBackdrop;
    WordContentSignature wordSignature;
    WordHighlightAnchor wordAnchor;
    bool aiPending = false;
    bool isVisionFallbackPending = false;
};

struct AiPayload {
    uint64_t requestId = 0;
    AiExplainResult result;
    bool hasCorrectedDict = false;
    DictEntry correctedDict;
};

bool isUniformNearCursor(const CapturedImage& img) {
    if (!img.valid()) return true;
    const float sc = std::max(1.0f, static_cast<float>(img.dpi) / 96.0f);
    const int cx = img.cursorX - img.screenX;
    const int cy = img.cursorY - img.screenY;
    const int halfW = static_cast<int>(std::round(48.0f * sc));
    const int halfH = static_cast<int>(std::round(28.0f * sc));
    const int x0 = std::max(0, cx - halfW);
    const int y0 = std::max(0, cy - halfH);
    const int x1 = std::min(img.width - 1, cx + halfW);
    const int y1 = std::min(img.height - 1, cy + halfH);
    if (x0 > x1 || y0 > y1) return true;

    const size_t idx0 = (static_cast<size_t>(y0) * img.width + x0) * 4;
    const int b0 = img.bgra[idx0];
    const int g0 = img.bgra[idx0 + 1];
    const int r0 = img.bgra[idx0 + 2];
    for (int y = y0; y <= y1; y += 2) {
        for (int x = x0; x <= x1; x += 2) {
            const size_t idx = (static_cast<size_t>(y) * img.width + x) * 4;
            if (std::abs(static_cast<int>(img.bgra[idx]) - b0) > 6 ||
                std::abs(static_cast<int>(img.bgra[idx + 1]) - g0) > 6 ||
                std::abs(static_cast<int>(img.bgra[idx + 2]) - r0) > 6) {
                return false;
            }
        }
    }
    return true;
}

struct UiEvent {
    enum class Kind {
        OfflineReady,
        LookupMissed,
        AiResult,
        AiDone,
        MainAiResult,
        AiStatus,
        DictsLoaded,
        TtsState
    } kind = Kind::AiDone;

    uint64_t requestId = 0;
    bool flag = false;
    size_t count = 0;
    std::string text;
    std::unique_ptr<OfflinePayload> offline;
    std::unique_ptr<AiPayload> ai;
};

struct ResourceSnapshot {
    size_t privateKB = 0;
    DWORD gdiObjects = 0;
    DWORD userObjects = 0;
    DWORD handles = 0;
};

ResourceSnapshot captureProcessResources() {
    ResourceSnapshot s{};
    HANDLE proc = GetCurrentProcess();
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(proc, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        s.privateKB = pmc.PrivateUsage / 1024;
    }
    s.gdiObjects = GetGuiResources(proc, GR_GDIOBJECTS);
    s.userObjects = GetGuiResources(proc, GR_USEROBJECTS);
    GetProcessHandleCount(proc, &s.handles);
    return s;
}

struct LaunchOptions {
    bool isQaMode = false;
    bool forceOnboarding = false;
    bool cliMinimized = false;
    bool cliShow = false;
};

class HoverDictApp {
public:
    bool init(HINSTANCE hInst, const LaunchOptions& opts) {
        auto tInit0 = std::chrono::steady_clock::now();
        hInst_ = hInst;
        isQaMode_ = opts.isQaMode;
        configPath_ = getDefaultConfigPath();
        wmTaskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");

        Logger::instance().init(utf8ToWide(getExeDirUtf8()) + L"\\hoverdict.log");
        logInfo("HoverDict starting...");

        if (!loadConfig(configPath_, cfg_)) {
            applyFreshInstallLanguageDefaults(cfg_);
            // Remove default ecdict placeholder if not bundled yet so new-user onboarding sees clean state
            std::error_code ec;
            std::vector<std::string> existingDicts;
            for (const auto& d : cfg_.dictionaries) {
                std::wstring absD = resolvePathW(d);
                if (std::filesystem::is_regular_file(absD, ec)) {
                    existingDicts.push_back(d);
                }
            }
            cfg_.dictionaries = std::move(existingDicts);
            saveConfig(configPath_, cfg_);
        }

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = wndProc;
        wc.hInstance = hInst_;
        wc.lpszClassName = kControllerClass;
        applyAppIconToWndClass(wc, hInst_);
        RegisterClassExW(&wc);

        // Top-level invisible controller window (receives WM_DISPLAYCHANGE, WM_SETTINGCHANGE,
        // WM_POWERBROADCAST, WM_WTSSESSION_CHANGE, TaskbarCreated)
        ctrlHwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW, kControllerClass, L"HoverDictCtrl", WS_POPUP,
                                    0, 0, 0, 0, nullptr, nullptr, hInst_, this);
        if (!ctrlHwnd_) return false;
        if (wc.hIcon)   SendMessageW(ctrlHwnd_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(wc.hIcon));
        if (wc.hIconSm) SendMessageW(ctrlHwnd_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(wc.hIconSm));
        WTSRegisterSessionNotification(ctrlHwnd_, NOTIFY_FOR_THIS_SESSION);

        if (!popup_.create(hInst_)) {
            logErr("Failed to create PopupWindow");
            return false;
        }
        if (!wordHighlight_.create(hInst_, &capture_)) {
            logWarn("Failed to create WordHighlightOverlay; continuing without word highlight");
        }
        popup_.setSpeakCallback([this](const std::string& text) {
            return tts_.speakAsync(text);
        });
        popup_.setStopSpeakCallback([this]() {
            tts_.cancelPlayback();
        });
        popup_.setLookupCallback([this](const std::string& w) {
            return dictMgr_.lookup(w);
        });
        popup_.setStateCallback([this](bool vis, const RectI& card, const RectI& word, bool isNewShow) {
            hotkeys_.updatePopupState(vis, card, word, isNewShow);
        });

        MainWindow::Callbacks mcbs;
        mcbs.onOfflineLookup = [this](const std::string& w) { return dictMgr_.lookup(w); };
        mcbs.onAiQuery = [this](uint64_t reqId, const std::string& q) { enqueueMainAiQuery(reqId, q); };
        mcbs.onSpeak = [this](const std::string& t) { return tts_.speakAsync(t); };
        mcbs.onStopSpeak = [this]() { tts_.cancelPlayback(); };
        mcbs.onOpenSettings = [this]() { openSettings(); };
        mcbs.onOpenOnboarding = [this]() { openOnboarding(); };
        mcbs.onToggleHoverEnabled = [this]() {
            cfg_.enabled = !cfg_.enabled;
            applyNewConfig(cfg_);
        };
        mcbs.onPreviewPopup = [this]() { triggerPreviewCard(); };

        if (!mainWnd_.create(hInst_, cfg_, 0, std::move(mcbs))) {
            logErr("Failed to create MainWindow");
            return false;
        }

        // Start persistent bounded worker threads (zero unbounded detached threads!)
        startWorkers();

        tts_.updateConfig(cfg_.ttsAccent, cfg_.ttsVoiceHint);
        tts_.start([this](uint64_t gen, bool speaking) {
            if (speaking) ttsSawStart_.store(true, std::memory_order_relaxed);
            else ttsSawEnd_.store(true, std::memory_order_relaxed);
            UiEvent ev;
            ev.kind = UiEvent::Kind::TtsState;
            ev.requestId = gen;
            ev.flag = speaking;
            postUiEvent(std::move(ev));
        });

        tray_.create(ctrlHwnd_);
        tray_.updateTooltip(cfg_);

        // Start global hooks on DEDICATED THREAD_PRIORITY_HIGHEST thread (0ms cursor jam!)
        if (!hotkeys_.start(ctrlHwnd_, cfg_)) {
            logErr("Global hook installation failed");
            return false;
        }

        // Non-blocking background dictionary load immediately (sub-millisecond open, zero GPU!)
        enqueueBgDictLoad(cfg_.dictionaries);

        // Sync Windows Run startup registration with config.json off the UI thread (skipped in QA mode)
        if (!isQaMode_) {
            bool launchAtStartup = cfg_.launchAtStartup;
            enqueueBgTask([launchAtStartup](const std::atomic<bool>&) {
                std::string err;
                if (!syncStartupRegistration(launchAtStartup, false, &err)) {
                    logWarn("Failed to sync Windows startup registration: " + err);
                }
            });
        }

        const bool startMinimized = resolveStartMinimized(
            cfg_.startMinimized, opts.cliMinimized, opts.cliShow, opts.forceOnboarding);
        const bool showMainOnLaunch = !isQaMode_ && !startMinimized;

        updatePendingAiStatusLabel();
        if (showMainOnLaunch) {
            // Show Onboarding wizard on fresh install (or --onboarding), otherwise show MainWindow!
            if (!cfg_.onboardingCompleted || opts.forceOnboarding) {
                openOnboarding();
            } else {
                mainWnd_.showAndFocus();
            }
            PostMessageW(ctrlHwnd_.load(std::memory_order_acquire), WM_APP_DEFERRED_BOOT, 0, 0);
        } else {
            startManagedAiOrProbe();
        }

        initElapsedMs_ = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - tInit0).count();
        logInfo("HoverDict ready in " + std::to_string(static_cast<int>(initElapsedMs_)) +
                "ms" + ((!isQaMode_ && startMinimized) ? " (minimized to tray)" : "") +
                ". Hold " + formatShortcut(cfg_.shortcutVks) +
                " for " + std::to_string(cfg_.holdMs) + "ms over any word.");
        return true;
    }

    int runMessageLoop() {
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        shutdown();
        return static_cast<int>(msg.wParam);
    }

    void triggerPreviewCard() {
        POINT pt{};
        GetCursorPos(&pt);
        HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(hMon, &mi);

        CapturedImage cap;
        cap.cursorX = pt.x;
        cap.cursorY = pt.y;
        cap.dpi = getMonitorDpiAtPoint(pt);
        cap.monitorRect = { mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom };
        cap.workRect = { mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom };

        OcrHit hit;
        hit.found = true;
        hit.word = "ephemeral";
        hit.rawToken = "ephemeral";
        hit.wordRect = { pt.x - 40, pt.y - 12, pt.x + 40, pt.y + 12 };
        hit.sentence = "The ephemeral beauty of the cherry blossoms fades within days.";

        DictEntry entry = dictMgr_.lookup("ephemeral");
        if (!entry.found) {
            entry.found = true;
            entry.headword = "ephemeral";
            entry.phonetic = "ɪˈfemərəl";
            entry.tags = "GRE · TOEFL";
            entry.source = "ECDICT";
            entry.senses.push_back({ "adj.", "短暂的；转瞬即逝的；朝生暮死的", "" });
        }

        uint64_t reqId = ++currentReqId_;
        cancelActiveLookup();
        prefetchReqId_ = 0;
        uiArmed_ = true;
        bufferedOffline_.reset();
        bufferedAi_.reset();
        bufferedAiDone_ = false;
        if (cfg_.highlightPickedWord) {
            WordBackdropStyle previewBg;
            previewBg.isDarkBackdrop = ui::resolveDarkTheme(cfg_.theme);
            previewBg.luminance = previewBg.isDarkBackdrop ? 0.14f : 0.94f;
            WordHighlightAnchor previewAnchor;
            previewAnchor.enableContentWatch = false;
            wordHighlight_.showWord(
                reqId, hit.wordRect, cap.dpi, cap.monitorRect,
                previewBg, WordContentSignature{}, previewAnchor,
                computeHighlightFadeInMs(cfg_.holdMs, 0.0f, false), true);
        }
        popup_.showOffline(reqId, entry, hit, cap, cfg_, true);
        if (cfg_.autoReadOnHover) popup_.speakWord();

        // Run delayed preview expansion on persistent bgWorker_ (never detached thread!)
        enqueueBgTask([this, reqId](const std::atomic<bool>& stop) {
            for (int i = 0; i < 9; ++i) {
                if (stop.load(std::memory_order_acquire) || currentReqId_.load() != reqId) return;
                Sleep(50);
            }
            if (stop.load(std::memory_order_acquire) || currentReqId_.load() != reqId) return;
            auto payload = std::make_unique<AiPayload>();
            payload->requestId = reqId;
            payload->result.ok = true;
            payload->result.word = "ephemeral";
            payload->result.providerLabel = "Local VLM · Qwen3-VL";
            payload->result.contextMeaning = "转瞬即逝的（此处形容樱花花期极短、稍纵即逝）";
            payload->result.sentence = highlightWordInSentence(
                "The ephemeral beauty of the cherry blossoms fades within days.", "ephemeral");
            payload->result.translation = parseHighlightMarkers(
                "樱花[[转瞬即逝]]的美在几天内便会消逝。");
            UiEvent ev;
            ev.kind = UiEvent::Kind::AiResult;
            ev.ai = std::move(payload);
            postUiEvent(std::move(ev));
        });
    }

    int runQaSuite(const std::wstring& outDir) {
        CreateDirectoryW(outDir.c_str(), nullptr);
        std::ostringstream rep;
        bool allPass = true;
        auto check = [&](const std::string& name, bool ok, const std::string& detail = "") {
            rep << (ok ? "[PASS] " : "[FAIL] ") << name;
            if (!detail.empty()) rep << " | " << detail;
            rep << "\n";
            if (!ok) allPass = false;
        };

        auto pumpMessages = [](DWORD ms) {
            uint64_t end = GetTickCount64() + ms;
            MSG m{};
            while (true) {
                while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&m);
                    DispatchMessageW(&m);
                }
                uint64_t now = GetTickCount64();
                if (now >= end) break;
                DWORD rem = static_cast<DWORD>(std::min<uint64_t>(20ULL, end - now));
                MsgWaitForMultipleObjects(0, nullptr, FALSE, rem, QS_ALLINPUT);
            }
        };

        // 0) Verify non-blocking startup, isolated hook thread & live async status display!
        check("Non-blocking startup (UI ready < 300ms)",
              initElapsedMs_ < 300.0,
              std::to_string(static_cast<int>(initElapsedMs_)) + "ms");
        check("Dedicated isolated hook thread (zero cursor jam)",
              hotkeys_.hookThreadId() != 0 && hotkeys_.hookThreadId() != GetCurrentThreadId(),
              "uiTid=" + std::to_string(GetCurrentThreadId()) +
              " hookTid=" + std::to_string(hotkeys_.hookThreadId()));
        check("Live async status displayed immediately on boot",
              !mainWnd_.aiStatusText().empty(),
              "status='" + mainWnd_.aiStatusText() + "'");

        // Wait briefly for async background dictionary load to complete
        for (int i = 0; i < 50 && totalLoadedEntries() == 0; ++i) pumpMessages(20);
        check("Async dictionary load completed", totalLoadedEntries() > 700000,
              std::to_string(totalLoadedEntries()) + " entries");

        // 0b) Live Concurrent-Loading Anti-Freeze Watchdog:
        // Exercise MainWindow + SettingsWindow + PopupWindow WHILE llama-server is actively
        // initializing Vulkan & loading VRAM, proving zero UI-thread or DWM compositor freezes!
        {
            std::atomic<bool> watchStop{ false };
            std::atomic<bool> uiWatchDone{ false };
            std::atomic<double> maxUiPingMs{ 0.0 };
            std::atomic<double> maxDwmFrameMs{ 0.0 };
            HWND watchHwnd = ctrlHwnd_.load(std::memory_order_acquire);

            std::thread uiWatch([&]() {
                while (!watchStop.load(std::memory_order_acquire)) {
                    auto p0 = std::chrono::steady_clock::now();
                    DWORD_PTR res = 0;
                    LRESULT ok = SendMessageTimeoutW(watchHwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 2000, &res);
                    double dt = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - p0).count();
                    if (!ok) dt = 2000.0;
                    double cur = maxUiPingMs.load(std::memory_order_relaxed);
                    while (dt > cur && !maxUiPingMs.compare_exchange_weak(cur, dt)) {}
                    Sleep(8);
                }
                uiWatchDone.store(true, std::memory_order_release);
            });

            std::thread dwmWatch([&]() {
                DwmFlush();
                auto prev = std::chrono::steady_clock::now();
                while (!watchStop.load(std::memory_order_acquire)) {
                    DwmFlush();
                    auto now = std::chrono::steady_clock::now();
                    double dt = std::chrono::duration<double, std::milli>(now - prev).count();
                    prev = now;
                    double cur = maxDwmFrameMs.load(std::memory_order_relaxed);
                    while (dt > cur && !maxDwmFrameMs.compare_exchange_weak(cur, dt)) {}
                }
            });

            auto resetPeaks = [&]() {
                maxUiPingMs.store(0.0, std::memory_order_relaxed);
                maxDwmFrameMs.store(0.0, std::memory_order_relaxed);
            };
            double overallUi = 0.0, overallDwm = 0.0;
            std::ostringstream phaseLog;
            auto recordPhase = [&](const char* label) {
                double u = maxUiPingMs.load(std::memory_order_relaxed);
                double d = maxDwmFrameMs.load(std::memory_order_relaxed);
                if (u > overallUi) overallUi = u;
                if (d > overallDwm) overallDwm = d;
                phaseLog << " " << label << "(ui=" << static_cast<int>(u) << "ms,dwm=" << static_cast<int>(d) << "ms)";
                resetPeaks();
            };

            resetPeaks();
            mainWnd_.showAndFocus();
            pumpMessages(550);
            recordPhase("main");

            const bool stillLoadingWhenSettingsOpened = !mainWnd_.aiReady();
            settings_.show(hInst_, mainWnd_.hwnd(), cfg_, &modelMgr_, [](const AppConfig&) {});
            pumpMessages(180);
            recordPhase("settingsOpen");

            settings_.selectTab(1);
            pumpMessages(120);
            recordPhase("tabLib");

            settings_.close();
            pumpMessages(60);
            recordPhase("settingsClose");

            triggerPreviewCard();
            pumpMessages(150);
            recordPhase("popup");

            popup_.hide();
            wordHighlight_.hideImmediate();
            mainWnd_.hide();
            pumpMessages(60);
            recordPhase("hide");

            watchStop.store(true, std::memory_order_release);
            // Keep pumping messages briefly so an in-flight SendMessageTimeoutW returns in <1ms
            for (int i = 0; i < 40 && !uiWatchDone.load(std::memory_order_acquire); ++i) {
                pumpMessages(5);
            }
            uiWatch.join();
            dwmWatch.join();

            check("Zero UI-thread freeze during concurrent model loading (< 120ms)",
                  overallUi < 120.0,
                  "maxUiPing=" + std::to_string(static_cast<int>(overallUi)) + "ms" +
                  " duringLoad=" + std::to_string(stillLoadingWhenSettingsOpened ? 1 : 0) +
                  " |" + phaseLog.str());
            check("Zero DWM desktop freeze during concurrent model loading (< 120ms)",
                  overallDwm < 120.0,
                  "maxDwmFrame=" + std::to_string(static_cast<int>(overallDwm)) + "ms" +
                  " duringLoad=" + std::to_string(stillLoadingWhenSettingsOpened ? 1 : 0) +
                  " |" + phaseLog.str());
        }

        // Wait non-blockingly for managed llama-server warmup while pumping UI status updates
        int port = cfg_.ai.managedLlama.port > 0 ? cfg_.ai.managedLlama.port : 18080;
        bool healthy = false;
        {
            uint64_t deadline = GetTickCount64() + 35000ULL;
            while (GetTickCount64() < deadline) {
                pumpMessages(80);
                if (mainWnd_.aiReady()) { healthy = true; break; }
            }
            if (!healthy) {
                healthy = LocalRuntimeManager::waitUntilHealthy(port, 5000);
                pumpMessages(100);
            }
        }
        check("Local llama-server health & async ready status",
              healthy && mainWnd_.aiReady(),
              "port " + std::to_string(port) + " | status='" + mainWnd_.aiStatusText() + "'");

        if (DWORD llamaPid = localRuntime_.primaryProcessId(); llamaPid != 0) {
            HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, llamaPid);
            DWORD prio = hProc ? GetPriorityClass(hProc) : 0;
            if (hProc) CloseHandle(hProc);
            check("Managed llama-server runs at BELOW_NORMAL priority",
                  prio == BELOW_NORMAL_PRIORITY_CLASS,
                  "pid=" + std::to_string(llamaPid) + " prio=" + std::to_string(prio));
        }

        if (healthy) {
            std::string msgStr;
            bool connOk = AiClient::testConnection(cfg_.ai.endpoint, cfg_.ai.model, cfg_.ai.apiKey, msgStr);
            check("Local VLM warmup ping", connOk, msgStr);
        }

        // 1) MainWindow Home + Typed Word + Typed Full Sentence + Display/DPI recovery
        if (!healthy) mainWnd_.setAiServerStatus("Offline", false);
        mainWnd_.showAndFocus();
        pumpMessages(200);
        bool mainHomeShot = saveHwndToPng(mainWnd_.hwnd(), outDir + L"\\qa_9_main_home.png");
        check("MainWindow Home UI capture", mainHomeShot);

        mainWnd_.setQueryAndTrigger("ephemeral", healthy);
        pumpMessages(healthy ? 2500 : 200);
        bool mainWordShot = saveHwndToPng(mainWnd_.hwnd(), outDir + L"\\qa_10_main_word.png");
        check("MainWindow word lookup + AI capture", mainWordShot);

        mainWnd_.setQueryAndTrigger("The ephemeral beauty of spring blossoms fades within days.", healthy);
        pumpMessages(healthy ? 2500 : 200);
        bool mainSentShot = saveHwndToPng(mainWnd_.hwnd(), outDir + L"\\qa_11_main_sentence.png");
        check("MainWindow sentence translation capture", mainSentShot);

        capture_.invalidate();
        popup_.handleDisplayOrDpiChange();
        wordHighlight_.handleDisplayOrDpiChange();
        mainWnd_.handleDisplayOrThemeChange();
        pumpMessages(120);
        check("Display/HDR/DPI change recovery", mainWnd_.isVisible());
        mainWnd_.hide();

        // 2) Live Capture -> WinRT OCR -> 770k ECDICT -> Live Qwen3-VL-4B Vision -> Popup Render
        CapturedImage qaImg;
        OcrHit qaOcr;
        DictEntry qaDict;
        AiExplainResult qaAi;
        {
            const wchar_t* testCls = L"HoverDict_QaSampleTextWnd";
            WNDCLASSEXW twc{};
            twc.cbSize = sizeof(twc);
            twc.lpfnWndProc = [](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
                if (m == WM_PAINT) {
                    PAINTSTRUCT ps{};
                    HDC dc = BeginPaint(h, &ps);
                    RECT rc{};
                    GetClientRect(h, &rc);
                    HBRUSH bg = CreateSolidBrush(RGB(24, 28, 38));
                    FillRect(dc, &rc, bg);
                    DeleteObject(bg);
                    SetBkMode(dc, TRANSPARENT);
                    SetTextColor(dc, RGB(236, 240, 248));
                    HFONT f = CreateFontW(-28, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                          DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
                    HGDIOBJ old = SelectObject(dc, f);
                    RECT tr{ 44, 48, rc.right - 44, rc.bottom - 40 };
                    const wchar_t* customText = reinterpret_cast<const wchar_t*>(GetWindowLongPtrW(h, GWLP_USERDATA));
                    const wchar_t* sample = customText ? customText :
                        L"In modern cloud computing, high-speed fiber networks have become\r\n"
                        L"ubiquitous across major cities. Engineers rely on low-latency\r\n"
                        L"protocols to deliver responsive interactive experiences.";
                    DrawTextW(dc, sample, -1, &tr, DT_LEFT | DT_TOP | DT_WORDBREAK);
                    SelectObject(dc, old);
                    DeleteObject(f);
                    EndPaint(h, &ps);
                    return 0;
                }
                return DefWindowProcW(h, m, w, l);
            };
            twc.hInstance = hInst_;
            twc.lpszClassName = testCls;
            RegisterClassExW(&twc);

            HWND sampleWnd = CreateWindowExW(WS_EX_TOPMOST, testCls, L"HoverDict Sample",
                                             WS_POPUP | WS_VISIBLE,
                                             180, 140, 960, 240, nullptr, nullptr, hInst_, nullptr);
            UpdateWindow(sampleWnd);
            pumpMessages(200);

            HDC dc = GetDC(sampleWnd);
            HFONT f = CreateFontW(-28, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            HGDIOBJ old = SelectObject(dc, f);
            TEXTMETRICW tm{};
            GetTextMetricsW(dc, &tm);
            SIZE uSz{};
            GetTextExtentPoint32W(dc, L"ubiquitous", 10, &uSz);
            SelectObject(dc, old);
            DeleteObject(f);
            ReleaseDC(sampleWnd, dc);

            int targetX = 180 + 44 + uSz.cx / 2;
            int targetY = 140 + 48 + tm.tmHeight + tm.tmHeight / 2;

            CapturedImage liveImg;
            bool capOk = capture_.captureAroundCursor(targetX, targetY, liveImg);
            check("Live ScreenCapture after invalidate()", capOk && liveImg.valid(),
                  std::to_string(liveImg.width) + "x" + std::to_string(liveImg.height));

            OcrHit liveOcr = ocr_.recognizeAtCursor(liveImg, [this](const std::string& w) {
                return dictMgr_.lookup(w).found;
            });
            check("Live WinRT OCR word & sentence",
                  liveOcr.found && toLowerAscii(liveOcr.word) == "ubiquitous",
                  "word='" + liveOcr.word + "' (" + std::to_string(static_cast<int>(liveOcr.elapsedMs)) + "ms)");

            std::vector<uint8_t> roiJpeg;
            const VlmCropMode liveCropMode = liveOcr.hasSentenceContext
                ? VlmCropMode::ProseParagraph
                : VlmCropMode::VisualScene;
            bool jpgOk = ScreenCapture::encodeRoiWithCursorMarkerJpeg(
                liveImg, roiJpeg, 1152, 85,
                (liveCropMode == VlmCropMode::ProseParagraph && !liveOcr.paragraphRect.empty()) ? &liveOcr.paragraphRect : nullptr,
                liveCropMode, 720);
            DictEntry liveDict = dictMgr_.lookup(liveOcr.word);

            qaImg = liveImg;
            qaImg.bgra.clear();
            qaOcr = liveOcr;
            qaDict = liveDict;

            if (healthy && jpgOk) {
                AiExplainResult liveAi = AiClient::explainAndTranslate(cfg_, liveOcr, roiJpeg, nullptr, &liveImg.context);
                qaAi = liveAi;
                check("Live Qwen3-VL-4B Vision + Highlighted Translation",
                      liveAi.ok && !liveAi.translation.text.empty() && !liveAi.translation.highlights.empty(),
                      std::to_string(static_cast<int>(liveAi.elapsedMs)) + "ms | hl=" +
                      std::to_string(liveAi.translation.highlights.size()) + " | " + liveAi.translation.text);

                AppConfig darkCfg = cfg_;
                darkCfg.theme = "dark";
                popup_.showOffline(10, liveDict, liveOcr, liveImg, darkCfg, false);
                popup_.applyAiResult(10, liveAi);
                popup_.finishAnimationsNow();
                popup_.saveCardSnapshotPng(outDir + L"\\qa_7_live_e2e_popup.png", 0x181C26);
                popup_.hide();
            }

            // Verify AI word replacement on misread OCR words (unknown->unknown, unknown->dict, dict->unknown)
            {
                OcrHit badHit = liveOcr;
                badHit.word = "ififiPr";
                DictEntry badEntry;
                badEntry.headword = "ififiPr";
                badEntry.queriedWord = "ififiPr";

                AiExplainResult protAi;
                protAi.ok = true;
                protAi.word = "Protenix";
                protAi.providerLabel = "Local VLM · qwen3-vl-4b";
                protAi.contextMeaning = "一个生物技术或科研模型平台";
                protAi.sentence = highlightWordInSentence("源的Protenix之上。", "Protenix");
                protAi.translation = parseHighlightMarkers("源的[[Protenix]]之上。");

                DictEntry protEntry = dictMgr_.lookup("Protenix");
                if (!protEntry.found) {
                    protEntry.headword = "Protenix";
                    protEntry.queriedWord = "Protenix";
                }

                popup_.showOffline(11, badEntry, badHit, liveImg, cfg_, true);
                popup_.applyAiResult(11, protAi, &protEntry);
                popup_.finishAnimationsNow();
                bool replUnknown = (popup_.displayedHeadword() == "Protenix" && !popup_.hasOfflineContent());
                popup_.hide();

                DictEntry facDict = dictMgr_.lookup("facilitate");
                AiExplainResult facAi = protAi;
                facAi.word = "facilitate";
                popup_.showOffline(12, badEntry, badHit, liveImg, cfg_, true);
                popup_.applyAiResult(12, facAi, &facDict);
                popup_.finishAnimationsNow();
                bool replToDict = (popup_.displayedHeadword() == "facilitate" && popup_.hasOfflineContent());
                popup_.hide();

                DictEntry readerDict = dictMgr_.lookup("reader");
                popup_.showOffline(13, readerDict, badHit, liveImg, cfg_, true);
                popup_.applyAiResult(13, protAi, &protEntry);
                popup_.finishAnimationsNow();
                bool replFromDict = (popup_.displayedHeadword() == "Protenix" && !popup_.hasOfflineContent());
                popup_.hide();

                // Verify AI word correction preserves full lemmatization UI + speaker sits inside sentence box
                OcrHit repreHit = liveOcr;
                repreHit.word = "repre";
                DictEntry repreMissing;
                repreMissing.headword = "repre";
                repreMissing.queriedWord = "repre";

                DictEntry reprDict = dictMgr_.lookup("representations");
                AiExplainResult reprAi;
                reprAi.ok = true;
                reprAi.word = "representations";
                reprAi.providerLabel = "Local VLM · qwen3-vl-4b";
                reprAi.contextMeaning = "神经表征；表示（此处指L5神经元内部对信息的表征）";
                reprAi.sentence = highlightWordInSentence(
                    "Changes in laminar dynamics throughout learning also differ between the frontal and sensory cortex (Pollak et al., 2025), suggesting that representations within L5 neurons could change in both a compartment-specific and area-specific manner.",
                    "representations");
                reprAi.translation = parseHighlightMarkers(
                    "整个学习过程中皮层各层动力学的变化在额叶与感觉皮层之间也存在差异 (Pollak 等, 2025)，表明 L5 神经元内部的[[表征]]可能以分隔特异性和区域特异性的方式发生变化。");

                AppConfig lightQaCfg = cfg_;
                lightQaCfg.theme = "light";
                popup_.showOffline(14, repreMissing, repreHit, liveImg, lightQaCfg, true);
                popup_.applyAiResult(14, reprAi, &reprDict);
                popup_.finishAnimationsNow();
                RectF spkR = popup_.sentenceSpeakerRectDip();
                bool spkInsideBox = !spkR.empty() &&
                                    spkR.top >= popup_.sentenceBoxTopDip() - 2.0f &&
                                    spkR.bottom <= popup_.sentenceBoxBottomDip() + 2.0f;
                bool replLemmaUi = (popup_.displayedHeadword() == "representations" &&
                                    popup_.displayedLemma() == "representation" &&
                                    popup_.hasVisibleLemmaChip() &&
                                    spkInsideBox);
                popup_.saveCardSnapshotPng(outDir + L"\\qa_17_corrected_lemma_light.png", 0xF1F3F7);
                popup_.hide();

                AppConfig darkQaCfg = cfg_;
                darkQaCfg.theme = "dark";
                popup_.showOffline(15, repreMissing, repreHit, liveImg, darkQaCfg, true);
                popup_.applyAiResult(15, reprAi, &reprDict);
                popup_.finishAnimationsNow();
                popup_.saveCardSnapshotPng(outDir + L"\\qa_18_corrected_lemma_dark.png", 0x181C26);
                popup_.hide();

                check("AI word replacement updates headword, lemma UI & sentence speaker cleanly",
                      replUnknown && replToDict && replFromDict && replLemmaUi,
                      "u2u=" + std::to_string(replUnknown) +
                      " u2d=" + std::to_string(replToDict) +
                      " d2u=" + std::to_string(replFromDict) +
                      " lemmaUi=" + std::to_string(replLemmaUi) +
                      " spkInBox=" + std::to_string(spkInsideBox));
            }

            // Verify speculative background prefetch + highlight fade-in during hold wait + early cancel + instant popup at holdMs
            {
                // (a) Early cancel during 200ms hold wait: highlight fades in before 200ms, then vanishes on cancel without popup!
                beginPrefetchAt(targetX, targetY);
                pumpMessages(135);
                bool popupHiddenOnCancelPath = !popup_.isVisible();
                bool hlActiveDuringWait = wordHighlight_.isVisible() && !wordHighlight_.isArmed() && wordHighlight_.currentAlpha() > 0.05f;
                cancelPrefetch();
                pumpMessages(180);
                bool hlClearedAfterCancel = !wordHighlight_.isVisible();

                // (b) Full 200ms hold wait -> highlight seamlessly promotes to armed & popup appears in <35ms!
                beginPrefetchAt(targetX, targetY);
                pumpMessages(180);
                bool hiddenDuringPrefetch = !popup_.isVisible();
                bool hlFadingInBeforeHold = wordHighlight_.isVisible() && !wordHighlight_.isArmed();
                auto tPop0 = std::chrono::steady_clock::now();
                onHoldTriggeredAt(targetX, targetY);
                double popMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tPop0).count();
                bool hlPromotedOnHold = wordHighlight_.isVisible() && wordHighlight_.isArmed();

                check("Speculative background prefetch (hidden before 200ms, instant at 200ms)",
                      hiddenDuringPrefetch && popup_.isVisible() && popMs < 35.0,
                      "popupShow=" + std::to_string(static_cast<int>(popMs)) + "ms");
                check("Word highlight fades in during hold wait, cancels cleanly, and promotes seamlessly",
                      popupHiddenOnCancelPath && hlActiveDuringWait && hlClearedAfterCancel &&
                      hlFadingInBeforeHold && hlPromotedOnHold,
                      "waitVis=" + std::to_string(hlActiveDuringWait) +
                      " cancelClr=" + std::to_string(hlClearedAfterCancel) +
                      " preHold=" + std::to_string(hlFadingInBeforeHold) +
                      " promoted=" + std::to_string(hlPromotedOnHold));

                cancelActiveLookup();
                popup_.hide();
                wordHighlight_.hideImmediate();
            }

            // Verify natural highlight visual snapshots (dark, light, blue-button adaptation) +
            // live WDA_EXCLUDEFROMCAPTURE + automatic content-loss removal (text change, window move, occlusion)!
            {
                // Visual snapshots for human inspection
                WordBackdropStyle darkBg = analyzeWordBackdrop(liveImg, liveOcr.wordRect);
                WordBackdropStyle lightBg;
                lightBg.luminance = 0.96f; lightBg.bgR = 248; lightBg.bgG = 250; lightBg.bgB = 253;
                lightBg.isDarkBackdrop = false; lightBg.isBlueTintedBackdrop = false;
                WordBackdropStyle blueBg;
                blueBg.luminance = 0.36f; blueBg.bgR = 26; blueBg.bgG = 95; blueBg.bgB = 226;
                blueBg.isDarkBackdrop = true; blueBg.isBlueTintedBackdrop = true;

                WordHighlightAnchor snapAnchor;
                snapAnchor.enableContentWatch = false;
                wordHighlight_.showWord(901, liveOcr.wordRect, liveImg.dpi, liveImg.monitorRect,
                                        darkBg, WordContentSignature{}, snapAnchor, 150.0f, true);
                wordHighlight_.finishAnimationsNow();
                bool snapDarkOk = wordHighlight_.saveSnapshotPng(outDir + L"\\qa_43_word_highlight_dark.png", 0x181C26);
                bool snapTextOk = wordHighlight_.saveCompositeOnImagePng(outDir + L"\\qa_43b_word_highlight_on_text.png", liveImg);

                wordHighlight_.showWord(902, liveOcr.wordRect, liveImg.dpi, liveImg.monitorRect,
                                        lightBg, WordContentSignature{}, snapAnchor, 150.0f, true);
                wordHighlight_.finishAnimationsNow();
                bool snapLightOk = wordHighlight_.saveSnapshotPng(outDir + L"\\qa_44_word_highlight_light.png", 0xF8FAFD);

                wordHighlight_.showWord(903, liveOcr.wordRect, liveImg.dpi, liveImg.monitorRect,
                                        blueBg, WordContentSignature{}, snapAnchor, 150.0f, true);
                wordHighlight_.finishAnimationsNow();
                bool snapBlueOk = wordHighlight_.saveSnapshotPng(outDir + L"\\qa_45_word_highlight_blue.png", 0x1A5FE2);
                wordHighlight_.hideImmediate();

                // Live watch test (1): highlight stays intact over static word AND does NOT contaminate ScreenCapture/OCR!
                WordContentSignature liveSig = extractWordContentSignature(liveImg, liveOcr.wordRect);
                WordHighlightAnchor liveAnchor = captureWordHighlightAnchor(liveImg, liveOcr.wordRect);
                wordHighlight_.showWord(910, liveOcr.wordRect, liveImg.dpi, liveImg.monitorRect,
                                        darkBg, liveSig, liveAnchor, 120.0f, true);
                wordHighlight_.finishAnimationsNow();
                pumpMessages(240);
                bool intactWhileStatic = wordHighlight_.isVisible() && !wordHighlight_.wasContentLost();

                CapturedImage throughHlImg;
                bool capThroughHlOk = capture_.captureAroundCursor(targetX, targetY, throughHlImg);
                OcrHit throughHlOcr = capThroughHlOk
                    ? ocr_.recognizeAtCursor(throughHlImg, [this](const std::string& w) { return dictMgr_.lookup(w).found; })
                    : OcrHit{};
                bool ocrCleanThroughHl = capThroughHlOk && throughHlOcr.found && toLowerAscii(throughHlOcr.word) == "ubiquitous";

                // Live watch test (2): underlying text changes ("ubiquitous" -> "resilient") -> highlight auto-removes!
                const wchar_t* updatedSample =
                    L"In modern cloud computing, high-speed fiber networks have become\r\n"
                    L"resilient across major cities. Engineers rely on low-latency\r\n"
                    L"protocols to deliver responsive interactive experiences.";
                SetWindowLongPtrW(sampleWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(updatedSample));
                InvalidateRect(sampleWnd, nullptr, TRUE);
                UpdateWindow(sampleWnd);
                for (int i = 0; i < 30 && wordHighlight_.isVisible(); ++i) pumpMessages(25);
                bool removedOnTextChange = wordHighlight_.wasContentLost() && !wordHighlight_.isVisible();
                const bool textChgLostFlag = wordHighlight_.wasContentLost();
                const bool textChgStillVis = wordHighlight_.isVisible();

                CapturedImage freshImg;
                bool freshCapOk = capture_.captureAroundCursor(targetX, targetY, freshImg);
                WordContentMatchResult diagMatch{};
                if (freshCapOk) {
                    WordContentSignature freshAtOldBox = extractWordContentSignature(freshImg, liveOcr.wordRect);
                    diagMatch = evaluateWordContentMatch(liveSig, freshAtOldBox);
                }
                OcrHit freshOcr = freshCapOk
                    ? ocr_.recognizeAtCursor(freshImg, [this](const std::string& w) { return dictMgr_.lookup(w).found; })
                    : OcrHit{};
                check("Live ScreenCapture freshness (no stale cached frame after redraw)",
                      freshCapOk && freshOcr.found && toLowerAscii(freshOcr.word) == "resilient",
                      "word='" + freshOcr.word + "'");

                // Live watch test (3): target window moves (movable content) -> Tier-1 auto-removes highlight!
                bool removedOnMove = false;
                if (freshCapOk && freshOcr.found) {
                    WordContentSignature mvSig = extractWordContentSignature(freshImg, freshOcr.wordRect);
                    WordHighlightAnchor mvAnchor = captureWordHighlightAnchor(freshImg, freshOcr.wordRect);
                    wordHighlight_.showWord(911, freshOcr.wordRect, freshImg.dpi, freshImg.monitorRect,
                                            darkBg, mvSig, mvAnchor, 90.0f, true);
                    wordHighlight_.finishAnimationsNow();
                    SetWindowPos(sampleWnd, nullptr, 240, 140, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                    for (int i = 0; i < 20 && wordHighlight_.isVisible(); ++i) pumpMessages(25);
                    removedOnMove = wordHighlight_.wasContentLost() && !wordHighlight_.isVisible();
                    SetWindowPos(sampleWnd, nullptr, 180, 140, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                    pumpMessages(60);
                }

                // Live watch test (4): opaque window occludes word -> Tier-1 auto-removes highlight!
                bool removedOnOcclusion = false;
                if (freshCapOk && freshOcr.found) {
                    WordContentSignature occSig = extractWordContentSignature(freshImg, freshOcr.wordRect);
                    WordHighlightAnchor occAnchor = captureWordHighlightAnchor(freshImg, freshOcr.wordRect);
                    wordHighlight_.showWord(912, freshOcr.wordRect, freshImg.dpi, freshImg.monitorRect,
                                            darkBg, occSig, occAnchor, 90.0f, true);
                    wordHighlight_.finishAnimationsNow();
                    HWND coverWnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, testCls, L"Cover",
                                                    WS_POPUP | WS_VISIBLE,
                                                    freshOcr.wordRect.left - 40, freshOcr.wordRect.top - 40,
                                                    260, 120, nullptr, nullptr, hInst_, nullptr);
                    for (int i = 0; i < 20 && wordHighlight_.isVisible(); ++i) pumpMessages(25);
                    removedOnOcclusion = wordHighlight_.wasContentLost() && !wordHighlight_.isVisible();
                    if (coverWnd) DestroyWindow(coverWnd);
                    pumpMessages(40);
                }

                wordHighlight_.hideImmediate();
                SetWindowLongPtrW(sampleWnd, GWLP_USERDATA, 0);

                check("Word highlight visual snapshots & capture-exclusion (WDA_EXCLUDEFROMCAPTURE)",
                      snapDarkOk && snapTextOk && snapLightOk && snapBlueOk && intactWhileStatic && ocrCleanThroughHl,
                      "excl=" + std::to_string(wordHighlight_.isExcludedFromCapture()) +
                      " staticOk=" + std::to_string(intactWhileStatic) +
                      " ocrClean=" + std::to_string(ocrCleanThroughHl));
                check("Word highlight auto-removes when content is lost (text change, window move, occlusion)",
                      removedOnTextChange && removedOnMove && removedOnOcclusion,
                      "textChg=" + std::to_string(removedOnTextChange) +
                      "(lost=" + std::to_string(textChgLostFlag) +
                      ",vis=" + std::to_string(textChgStillVis) +
                      ",zncc=" + std::to_string(static_cast<int>(diagMatch.zncc * 100)) +
                      ",inkF1=" + std::to_string(static_cast<int>(diagMatch.inkF1 * 100)) +
                      ",v=" + std::to_string(static_cast<int>(diagMatch.verdict)) +
                      ",hwnd=" + std::to_string(liveAnchor.targetRootHwnd != nullptr ? 1 : 0) + ")" +
                      " move=" + std::to_string(removedOnMove) +
                      " occlude=" + std::to_string(removedOnOcclusion));
            }

            DestroyWindow(sampleWnd);
            pumpMessages(50);
        }

        // 2b) Live Multilingual (EN/ZH/TR), Math, Code, Mixed-Language, & Unselected Arabic Vision Fallback + Loading Popup!
        {
            const wchar_t* mlCls = L"HoverDict_QaMultilingualWnd";
            WNDCLASSEXW mwc{};
            mwc.cbSize = sizeof(mwc);
            mwc.lpfnWndProc = [](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
                if (m == WM_PAINT) {
                    PAINTSTRUCT ps{};
                    HDC dc = BeginPaint(h, &ps);
                    RECT rc{};
                    GetClientRect(h, &rc);
                    HBRUSH bg = CreateSolidBrush(RGB(24, 28, 38));
                    FillRect(dc, &rc, bg);
                    DeleteObject(bg);
                    SetBkMode(dc, TRANSPARENT);
                    SetTextColor(dc, RGB(236, 240, 248));
                    HFONT f = CreateFontW(-28, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                          DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
                    HGDIOBJ old = SelectObject(dc, f);
                    RECT tr{ 40, 44, rc.right - 40, rc.bottom - 36 };
                    const wchar_t* txt = reinterpret_cast<const wchar_t*>(GetWindowLongPtrW(h, GWLP_USERDATA));
                    if (txt) DrawTextW(dc, txt, -1, &tr, DT_LEFT | DT_TOP | DT_WORDBREAK);
                    SelectObject(dc, old);
                    DeleteObject(f);
                    EndPaint(h, &ps);
                    return 0;
                }
                return DefWindowProcW(h, m, w, l);
            };
            mwc.hInstance = hInst_;
            mwc.lpszClassName = mlCls;
            RegisterClassExW(&mwc);

            HWND mlWnd = CreateWindowExW(WS_EX_TOPMOST, mlCls, L"HoverDict ML QA",
                                         WS_POPUP | WS_VISIBLE,
                                         160, 140, 1020, 200, nullptr, nullptr, hInst_, nullptr);

            auto measureOffsetX = [&](const std::wstring& prefix, const std::wstring& target) -> std::pair<int, int> {
                HDC dc = GetDC(mlWnd);
                HFONT f = CreateFontW(-28, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                      DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
                HGDIOBJ old = SelectObject(dc, f);
                TEXTMETRICW tm{};
                GetTextMetricsW(dc, &tm);
                SIZE pSz{}, tSz{};
                if (!prefix.empty()) GetTextExtentPoint32W(dc, prefix.c_str(), static_cast<int>(prefix.size()), &pSz);
                if (!target.empty()) GetTextExtentPoint32W(dc, target.c_str(), static_cast<int>(target.size()), &tSz);
                SelectObject(dc, old);
                DeleteObject(f);
                ReleaseDC(mlWnd, dc);
                return { 160 + 40 + pSz.cx + tSz.cx / 2, 140 + 44 + tm.tmHeight / 2 };
            };

            auto runMlScene = [&](const std::wstring& fullLine,
                                  const std::wstring& prefix,
                                  const std::wstring& target,
                                  const std::vector<std::string>& srcLangs,
                                  const std::string& targetLang,
                                  CapturedImage& outImg,
                                  OcrHit& outOcr,
                                  AiExplainResult& outAi) {
                SetWindowLongPtrW(mlWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(fullLine.c_str()));
                InvalidateRect(mlWnd, nullptr, TRUE);
                UpdateWindow(mlWnd);
                pumpMessages(120);
                auto [tx, ty] = measureOffsetX(prefix, target);
                outImg = CapturedImage{};
                outOcr = OcrHit{};
                outAi = AiExplainResult{};
                if (!capture_.captureAroundCursor(tx, ty, outImg)) return;
                OcrPickupOptions opts;
                opts.sourceLanguages = srcLangs;
                outOcr = ocr_.recognizeAtCursor(outImg, [this](const std::string& w) {
                    return dictMgr_.lookup(w).found;
                }, opts);
                if (healthy) {
                    std::vector<uint8_t> jpg;
                    const VlmCropMode cm = outOcr.hasSentenceContext
                        ? VlmCropMode::ProseParagraph
                        : VlmCropMode::VisualScene;
                    if (ScreenCapture::encodeRoiWithCursorMarkerJpeg(
                            outImg, jpg, 1152, 85,
                            (cm == VlmCropMode::ProseParagraph && !outOcr.paragraphRect.empty()) ? &outOcr.paragraphRect : nullptr,
                            cm, 720)) {
                        AppConfig c = cfg_;
                        c.sourceLanguages = srcLangs;
                        c.targetLanguage = targetLang;
                        outAi = AiClient::explainAndTranslate(c, outOcr, jpg, nullptr, &outImg.context);
                    }
                }
            };

            // (a) Chinese -> English live OCR + Vision
            {
                CapturedImage img; OcrHit hit; AiExplainResult ai;
                std::wstring zhLine = L"\x6DF1\x5EA6\x5B66\x4E60\x4E2D\x7684\x795E\x7ECF\x7F51\x7EDC\x5EFA\x6A21\x5927\x5E45\x63D0\x5347\x4E86\x7FFB\x8BD1\x8D28\x91CF\x3002";
                std::wstring zhPre  = L"\x6DF1\x5EA6\x5B66\x4E60\x4E2D\x7684";
                std::wstring zhTok  = L"\x795E\x7ECF\x7F51\x7EDC"; // 神经网络
                runMlScene(zhLine, zhPre, zhTok, { "zh", "en" }, "English", img, hit, ai);
                bool ok = hit.found && (!healthy || (ai.ok && !ai.translation.text.empty()));
                check("Live ZH->EN OCR + Vision", ok,
                      "ocr='" + hit.word + "' aiWord='" + ai.word + "' tr='" + ai.translation.text + "'");
                if (healthy && ai.ok) {
                    AppConfig c = cfg_; c.uiLanguage = "en"; c.targetLanguage = "English"; c.theme = "dark";
                    DictEntry de; de.headword = ai.word.empty() ? hit.word : ai.word; de.queriedWord = de.headword;
                    popup_.showOffline(31, de, hit, img, c, true);
                    popup_.applyAiResult(31, ai, &de);
                    popup_.finishAnimationsNow();
                    popup_.saveCardSnapshotPng(outDir + L"\\qa_23_ml_zh_to_en.png", 0x181C26);
                    popup_.hide();
                }
            }

            // (b) English -> Turkish live OCR + Vision
            {
                CapturedImage img; OcrHit hit; AiExplainResult ai;
                std::wstring enLine = L"High-speed networks have become ubiquitous across major cities.";
                runMlScene(enLine, L"High-speed networks have become ", L"ubiquitous", { "en", "tr" }, "Turkish", img, hit, ai);
                bool ok = hit.found && toLowerAscii(hit.word) == "ubiquitous" && (!healthy || (ai.ok && !ai.translation.text.empty()));
                check("Live EN->TR OCR + Vision", ok,
                      "ocr='" + hit.word + "' tr='" + ai.translation.text + "'");
                if (healthy && ai.ok) {
                    AppConfig c = cfg_; c.uiLanguage = "tr"; c.targetLanguage = "Turkish"; c.theme = "dark";
                    DictEntry de = dictMgr_.lookup("ubiquitous");
                    popup_.showOffline(32, de, hit, img, c, true);
                    popup_.applyAiResult(32, ai);
                    popup_.finishAnimationsNow();
                    popup_.saveCardSnapshotPng(outDir + L"\\qa_24_ml_en_to_tr.png", 0x181C26);
                    popup_.hide();
                }
            }

            // (c) Turkish -> English live OCR + Vision (even when Windows lacks tr-TR OCR pack!)
            {
                CapturedImage img; OcrHit hit; AiExplainResult ai;
                std::wstring trLine = L"Modern yapay zeka algoritmalar\x0131 karma\x015F\x0131k metinleri h\x0131zla \x00E7\x00F6z\x00FCmleyebilir.";
                runMlScene(trLine, L"Modern yapay zeka ", L"algoritmalar\x0131", { "tr", "en" }, "English", img, hit, ai);
                bool ok = (!healthy && hit.found) || (healthy && ai.ok && !ai.word.empty() && !ai.translation.text.empty());
                check("Live TR->EN OCR + Vision", ok,
                      "ocr='" + hit.word + "' aiWord='" + ai.word + "' tr='" + ai.translation.text + "'");
                if (healthy && ai.ok) {
                    AppConfig c = cfg_; c.uiLanguage = "tr"; c.targetLanguage = "English"; c.theme = "light";
                    DictEntry de; de.headword = ai.word; de.queriedWord = ai.word;
                    popup_.showOffline(33, de, hit, img, c, true);
                    popup_.applyAiResult(33, ai, &de);
                    popup_.finishAnimationsNow();
                    popup_.saveCardSnapshotPng(outDir + L"\\qa_25_ml_tr_to_en.png", 0xF1F3F7);
                    popup_.hide();
                }
            }

            // (d) Math equation + English word + Code snippet
            {
                CapturedImage img; OcrHit hit; AiExplainResult ai;
                std::wstring mathLine = L"L(\x03B8) = \x2211_i \x03B1_i log p(y_i|x_i) defines the regularized objective.";
                runMlScene(mathLine, L"L(\x03B8) = \x2211_i \x03B1_i log p(y_i|x_i) defines the ", L"regularized",
                           { "en" }, "Simplified Chinese", img, hit, ai);
                check("Live Math-surrounded word OCR + Vision",
                      hit.found && toLowerAscii(hit.word) == "regularized" && (!healthy || ai.ok),
                      "ocr='" + hit.word + "' tr='" + ai.translation.text + "'");

                std::wstring codeLine = L"result = dictMgr_.compute_gradient(loss_tensor);";
                runMlScene(codeLine, L"result = dictMgr_.compute_", L"gradient",
                           { "en" }, "Simplified Chinese", img, hit, ai);
                check("Live Code-surrounded word OCR + Vision",
                      hit.found && toLowerAscii(hit.word) == "gradient" && (!healthy || ai.ok),
                      "ocr='" + hit.word + "' tr='" + ai.translation.text + "'");
            }

            // (e) Unselected Language (Arabic) -> Immediate Vision Fallback Loading Popup -> Seamless Resolution!
            {
                CapturedImage img; OcrHit hit; AiExplainResult ai;
                std::wstring arLine = L"\x0627\x0644\x0630\x0643\x0627\x0621 \x0627\x0644\x0627\x0635\x0637\x0646\x0627\x0639\x064A \x064A\x063A\x064A\x0631 \x0627\x0644\x0639\x0627\x0644\x0645.";
                std::wstring arWord = L"\x0627\x0644\x0630\x0643\x0627\x0621";
                SetWindowLongPtrW(mlWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(arLine.c_str()));
                InvalidateRect(mlWnd, nullptr, TRUE);
                UpdateWindow(mlWnd);
                pumpMessages(120);
                // Arabic shapes right-to-left under GDI DrawTextW: word 1 ("الذكاء") sits at the right end of the line!
                HDC dc = GetDC(mlWnd);
                HFONT f = CreateFontW(-28, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                      DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
                HGDIOBJ old = SelectObject(dc, f);
                TEXTMETRICW tm{};
                GetTextMetricsW(dc, &tm);
                SIZE fullSz{}, tokSz{};
                GetTextExtentPoint32W(dc, arLine.c_str(), static_cast<int>(arLine.size()), &fullSz);
                GetTextExtentPoint32W(dc, arWord.c_str(), static_cast<int>(arWord.size()), &tokSz);
                SelectObject(dc, old);
                DeleteObject(f);
                ReleaseDC(mlWnd, dc);
                int arX = 160 + 40 + std::max(tokSz.cx / 2, fullSz.cx - tokSz.cx / 2);
                int arY = 140 + 44 + tm.tmHeight / 2;

                if (capture_.captureAroundCursor(arX, arY, img)) {
                    OcrPickupOptions opts;
                    opts.sourceLanguages = { "en", "zh", "tr" }; // Arabic deliberately NOT selected
                    hit = ocr_.recognizeAtCursor(img, [this](const std::string& w) {
                        return dictMgr_.lookup(w).found;
                    }, opts);
                    if (healthy) {
                        std::vector<uint8_t> jpg;
                        if (ScreenCapture::encodeRoiWithCursorMarkerJpeg(
                                img, jpg, 1152, 85, nullptr, VlmCropMode::VisionFallback, 720)) {
                            AppConfig c = cfg_;
                            c.sourceLanguages = opts.sourceLanguages;
                            c.targetLanguage = "English";
                            ai = AiClient::explainAndTranslate(c, hit, jpg, nullptr, &img.context);
                        }
                    }
                }
                bool ocrDeferred = !hit.found;
                AppConfig fbCfg = cfg_;
                fbCfg.uiLanguage = "en";
                fbCfg.targetLanguage = "English";
                fbCfg.theme = "dark";
                popup_.showVisionFallbackPending(34, img, fbCfg);
                popup_.finishAnimationsNow();
                bool loadingShown = popup_.isVisible() && popup_.isVisionFallbackPending();
                popup_.saveCardSnapshotPng(outDir + L"\\qa_26_fallback_loading.png", 0x181C26);
                if (healthy && ai.ok && !ai.word.empty()) {
                    DictEntry de; de.headword = ai.word; de.queriedWord = ai.word;
                    popup_.applyAiResult(34, ai, &de);
                    popup_.finishAnimationsNow();
                    popup_.saveCardSnapshotPng(outDir + L"\\qa_27_fallback_arabic_resolved.png", 0x181C26);
                }
                bool resolvedOk = !healthy || (ai.ok && !ai.word.empty() && !popup_.isVisionFallbackPending() && popup_.displayedHeadword() == ai.word);
                popup_.hide();
                check("Unselected Arabic Vision Fallback + Loading Popup UX",
                      ocrDeferred && loadingShown && resolvedOk,
                      "ocrDeferred=" + std::to_string(ocrDeferred) +
                      " ocrWord='" + hit.word + "'" +
                      " loadingShown=" + std::to_string(loadingShown) +
                      " aiWord='" + ai.word + "' tr='" + ai.translation.text + "'");
            }

            DestroyWindow(mlWnd);
            pumpMessages(50);
        }

        // 2d) Live Visual Context Disambiguation (Game Menu "Play" vs Music App "Play" vs GitHub UI "Fork")
        //     and No-Sentence Popup UX (zero sentence/translation components when not in a sentence!)
        {
            enum class MockSceneKind { GameMenu = 0, MusicApp = 1, WebGitHub = 2 };
            const wchar_t* ctxCls = L"HoverDict_QaVisualContextWnd";
            WNDCLASSEXW cwc{};
            cwc.cbSize = sizeof(cwc);
            cwc.lpfnWndProc = [](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
                if (m == WM_PAINT) {
                    PAINTSTRUCT ps{};
                    HDC dc = BeginPaint(h, &ps);
                    RECT rc{};
                    GetClientRect(h, &rc);
                    int kind = static_cast<int>(GetWindowLongPtrW(h, GWLP_USERDATA));
                    SetBkMode(dc, TRANSPARENT);

                    auto drawTxt = [&](const wchar_t* txt, int x, int y, int sz, int weight, COLORREF col) {
                        HFONT f = CreateFontW(-sz, 0, 0, 0, weight, FALSE, FALSE, FALSE,
                                              DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
                        HGDIOBJ old = SelectObject(dc, f);
                        SetTextColor(dc, col);
                        TextOutW(dc, x, y, txt, static_cast<int>(wcslen(txt)));
                        SelectObject(dc, old);
                        DeleteObject(f);
                    };
                    auto fillBox = [&](int l, int t, int r, int b, COLORREF col) {
                        HBRUSH br = CreateSolidBrush(col);
                        RECT rr{ l, t, r, b };
                        FillRect(dc, &rr, br);
                        DeleteObject(br);
                    };

                    if (kind == static_cast<int>(MockSceneKind::GameMenu)) {
                        // Dark RPG game main menu with title banner, stylized artwork block, and stacked buttons
                        fillBox(0, 0, rc.right, rc.bottom, RGB(14, 16, 24));
                        fillBox(420, 70, 880, 440, RGB(28, 34, 48));
                        fillBox(440, 90, 860, 420, RGB(38, 44, 62));
                        drawTxt(L"ELDEN RING", 90, 46, 42, FW_BOLD, RGB(224, 194, 118));
                        drawTxt(L"SHADOW OF THE ERDTREE", 92, 98, 16, FW_SEMIBOLD, RGB(178, 154, 102));

                        drawTxt(L"Continue", 110, 166, 24, FW_NORMAL, RGB(195, 200, 212));
                        fillBox(92, 212, 310, 258, RGB(52, 46, 30));
                        drawTxt(L"Play", 110, 222, 26, FW_BOLD, RGB(248, 232, 178));
                        drawTxt(L"Load Game", 110, 276, 24, FW_NORMAL, RGB(195, 200, 212));
                        drawTxt(L"Settings", 110, 328, 24, FW_NORMAL, RGB(195, 200, 212));
                        drawTxt(L"Quit", 110, 380, 24, FW_NORMAL, RGB(195, 200, 212));
                        drawTxt(L"NEW CAMPAIGN  |  CO-OP MULTIPLAYER", 468, 240, 20, FW_SEMIBOLD, RGB(210, 190, 138));
                        drawTxt(L"Press Enter to Start   |   Esc to Exit", 92, 462, 16, FW_NORMAL, RGB(130, 138, 156));
                    } else if (kind == static_cast<int>(MockSceneKind::MusicApp)) {
                        // Music player UI with sidebar, album cover, song list, progress bar & Play transport button
                        fillBox(0, 0, rc.right, rc.bottom, RGB(18, 18, 22));
                        fillBox(0, 0, 210, rc.bottom - 96, RGB(12, 12, 15));
                        fillBox(0, rc.bottom - 96, rc.right, rc.bottom, RGB(26, 28, 34));
                        drawTxt(L"Spotify", 24, 24, 24, FW_BOLD, RGB(30, 215, 96));
                        drawTxt(L"Home", 24, 76, 18, FW_NORMAL, RGB(210, 210, 215));
                        drawTxt(L"Search", 24, 112, 18, FW_NORMAL, RGB(165, 165, 172));
                        drawTxt(L"Your Library", 24, 148, 18, FW_NORMAL, RGB(165, 165, 172));
                        drawTxt(L"Liked Songs", 24, 198, 16, FW_NORMAL, RGB(130, 135, 145));
                        drawTxt(L"Discover Weekly", 24, 228, 16, FW_NORMAL, RGB(130, 135, 145));

                        // Album art & playlist header
                        fillBox(246, 36, 406, 196, RGB(46, 82, 140));
                        drawTxt(L"ALBUM", 290, 102, 22, FW_BOLD, RGB(220, 236, 255));
                        drawTxt(L"Midnight City", 432, 62, 34, FW_BOLD, RGB(246, 248, 252));
                        drawTxt(L"M83  -  Hurry Up, We're Dreaming  -  2011  -  4:03", 434, 114, 17, FW_NORMAL, RGB(176, 182, 194));

                        // Green pill Play button in playlist header
                        fillBox(246, 226, 354, 272, RGB(30, 215, 96));
                        drawTxt(L"Play", 276, 236, 24, FW_BOLD, RGB(12, 18, 14));
                        drawTxt(L"Shuffle", 380, 238, 20, FW_NORMAL, RGB(200, 206, 216));
                        drawTxt(L"Add to Queue", 482, 238, 20, FW_NORMAL, RGB(200, 206, 216));

                        // Bottom music transport bar
                        drawTxt(L"Midnight City - M83", 24, rc.bottom - 62, 17, FW_SEMIBOLD, RGB(235, 238, 244));
                        drawTxt(L"01:42", 340, rc.bottom - 38, 15, FW_NORMAL, RGB(165, 170, 180));
                        fillBox(392, rc.bottom - 31, 690, rc.bottom - 26, RGB(70, 74, 84));
                        fillBox(392, rc.bottom - 31, 520, rc.bottom - 26, RGB(30, 215, 96));
                        drawTxt(L"04:03", 704, rc.bottom - 38, 15, FW_NORMAL, RGB(165, 170, 180));
                        drawTxt(L"Prev    Pause    Next    Repeat", 420, rc.bottom - 74, 17, FW_NORMAL, RGB(205, 210, 220));
                    } else {
                        // GitHub Web UI header with repo name, Watch / Fork / Star buttons & tabs
                        fillBox(0, 0, rc.right, rc.bottom, RGB(13, 17, 23));
                        fillBox(0, 0, rc.right, 112, RGB(22, 27, 34));
                        drawTxt(L"GitHub", 28, 20, 20, FW_BOLD, RGB(240, 246, 252));
                        drawTxt(L"microsoft / vscode", 120, 20, 22, FW_SEMIBOLD, RGB(88, 166, 255));
                        drawTxt(L"Public", 344, 24, 15, FW_NORMAL, RGB(139, 148, 158));

                        fillBox(530, 18, 636, 52, RGB(33, 38, 45));
                        drawTxt(L"Watch", 554, 24, 18, FW_SEMIBOLD, RGB(230, 237, 243));
                        fillBox(652, 18, 756, 52, RGB(33, 38, 45));
                        drawTxt(L"Fork", 682, 24, 18, FW_SEMIBOLD, RGB(230, 237, 243));
                        fillBox(772, 18, 876, 52, RGB(33, 38, 45));
                        drawTxt(L"Star", 802, 24, 18, FW_SEMIBOLD, RGB(230, 237, 243));

                        drawTxt(L"Code", 36, 76, 18, FW_SEMIBOLD, RGB(240, 246, 252));
                        drawTxt(L"Issues", 118, 76, 18, FW_NORMAL, RGB(139, 148, 158));
                        drawTxt(L"Pull requests", 206, 76, 18, FW_NORMAL, RGB(139, 148, 158));
                        drawTxt(L"Actions", 348, 76, 18, FW_NORMAL, RGB(139, 148, 158));
                        drawTxt(L"README.md  -  Visual Studio Code Repository", 36, 154, 20, FW_NORMAL, RGB(201, 209, 217));
                    }

                    EndPaint(h, &ps);
                    return 0;
                }
                return DefWindowProcW(h, m, w, l);
            };
            cwc.hInstance = hInst_;
            cwc.lpszClassName = ctxCls;
            RegisterClassExW(&cwc);

            HWND ctxWnd = CreateWindowExW(WS_EX_TOPMOST, ctxCls, L"Elden Ring",
                                          WS_POPUP | WS_VISIBLE,
                                          140, 110, 920, 520, nullptr, nullptr, hInst_, nullptr);

            auto runCtxScene = [&](MockSceneKind kind,
                                   const wchar_t* winTitle,
                                   int relX, int relY,
                                   const std::string& expectWordLower,
                                   CapturedImage& outImg,
                                   OcrHit& outHit,
                                   AiExplainResult& outAi) {
                SetWindowTextW(ctxWnd, winTitle);
                SetWindowLongPtrW(ctxWnd, GWLP_USERDATA, static_cast<LONG_PTR>(kind));
                InvalidateRect(ctxWnd, nullptr, TRUE);
                UpdateWindow(ctxWnd);
                pumpMessages(140);

                outImg = CapturedImage{};
                outHit = OcrHit{};
                outAi = AiExplainResult{};
                if (!capture_.captureAroundCursor(140 + relX, 110 + relY, outImg)) return;
                OcrPickupOptions opts;
                opts.sourceLanguages = { "en", "zh" };
                outHit = ocr_.recognizeAtCursor(outImg, [this](const std::string& w) {
                    return dictMgr_.lookup(w).found;
                }, opts);
                if (healthy) {
                    std::vector<uint8_t> jpg;
                    const VlmCropMode cm = outHit.hasSentenceContext ? VlmCropMode::ProseParagraph : VlmCropMode::VisualScene;
                    if (ScreenCapture::encodeRoiWithCursorMarkerJpeg(
                            outImg, jpg, 1152, 85,
                            (cm == VlmCropMode::ProseParagraph && !outHit.paragraphRect.empty()) ? &outHit.paragraphRect : nullptr,
                            cm, 720)) {
                        AppConfig c = cfg_;
                        c.sourceLanguages = { "en", "zh" };
                        c.targetLanguage = "Simplified Chinese";
                        outAi = AiClient::explainAndTranslate(c, outHit, jpg, nullptr, &outImg.context);
                    }
                }
                (void)expectWordLower;
            };

            // (1) Game Menu "Play" -> should understand game start ("开始游戏") & have NO sentence box!
            {
                CapturedImage img; OcrHit hit; AiExplainResult ai;
                runCtxScene(MockSceneKind::GameMenu, L"Elden Ring", 136, 236, "play", img, hit, ai);
                bool ocrOk = hit.found && toLowerAscii(hit.word) == "play" && !hit.hasSentenceContext;
                bool aiNoSent = !healthy || (ai.ok && !ai.contextMeaning.empty() && !ai.hasSentence());
                bool aiGameCtx = !healthy || (
                    ai.contextMeaning.find("\xE6\xB8\xB8\xE6\x88\x8F") != std::string::npos || // 游戏
                    ai.contextMeaning.find("\xE5\xBC\x80\xE5\xA7\x8B") != std::string::npos || // 开始
                    ai.contextMeaning.find("\xE6\xB8\xB8\xE7\x8E\xA9") != std::string::npos);  // 游玩
                bool popupNoSentBox = true;
                if (healthy && ai.ok) {
                    AppConfig c = cfg_; c.uiLanguage = "zh-Hans"; c.targetLanguage = "Simplified Chinese"; c.theme = "dark";
                    DictEntry de = dictMgr_.lookup(hit.word);
                    popup_.showOffline(40, de, hit, img, c, true);
                    popup_.applyAiResult(40, ai);
                    popup_.finishAnimationsNow();
                    popupNoSentBox = !popup_.hasSentenceBox() && popup_.sentenceSpeakerRectDip().empty();
                    popup_.saveCardSnapshotPng(outDir + L"\\qa_40_ctx_game_play_dark.png", 0x10141C);
                    popup_.hide();
                }
                check("Visual Context: Game Menu 'Play' -> Start Game & NO sentence box",
                      ocrOk && aiNoSent && aiGameCtx && popupNoSentBox,
                      "win='" + img.context.windowTitle + "' ocr='" + hit.word +
                      "' hasSent=" + std::to_string(hit.hasSentenceContext) +
                      " aiHasSent=" + std::to_string(ai.hasSentence()) +
                      " noBox=" + std::to_string(popupNoSentBox) +
                      " meaning='" + ai.contextMeaning + "'");
            }

            // (2) Music App "Play" -> should understand media playback ("播放") & have NO sentence box!
            {
                CapturedImage img; OcrHit hit; AiExplainResult ai;
                runCtxScene(MockSceneKind::MusicApp, L"Spotify - Now Playing", 300, 249, "play", img, hit, ai);
                bool ocrOk = hit.found && toLowerAscii(hit.word) == "play" && !hit.hasSentenceContext;
                bool aiNoSent = !healthy || (ai.ok && !ai.contextMeaning.empty() && !ai.hasSentence());
                bool aiMusicCtx = !healthy || (ai.contextMeaning.find("\xE6\x92\xAD\xE6\x94\xBE") != std::string::npos); // 播放
                bool popupNoSentBox = true;
                if (healthy && ai.ok) {
                    AppConfig c = cfg_; c.uiLanguage = "zh-Hans"; c.targetLanguage = "Simplified Chinese"; c.theme = "light";
                    DictEntry de = dictMgr_.lookup(hit.word);
                    popup_.showOffline(41, de, hit, img, c, true);
                    popup_.applyAiResult(41, ai);
                    popup_.finishAnimationsNow();
                    popupNoSentBox = !popup_.hasSentenceBox() && popup_.sentenceSpeakerRectDip().empty();
                    popup_.saveCardSnapshotPng(outDir + L"\\qa_41_ctx_music_play_light.png", 0xF1F3F7);
                    popup_.hide();
                }
                check("Visual Context: Music App 'Play' -> Playback & NO sentence box",
                      ocrOk && aiNoSent && aiMusicCtx && popupNoSentBox,
                      "win='" + img.context.windowTitle + "' ocr='" + hit.word +
                      "' hasSent=" + std::to_string(hit.hasSentenceContext) +
                      " aiHasSent=" + std::to_string(ai.hasSentence()) +
                      " noBox=" + std::to_string(popupNoSentBox) +
                      " meaning='" + ai.contextMeaning + "'");
            }

            // (3) Web UI (GitHub) "Fork" -> should understand repo fork & have NO sentence box!
            {
                CapturedImage img; OcrHit hit; AiExplainResult ai;
                runCtxScene(MockSceneKind::WebGitHub, L"microsoft/vscode - GitHub - Google Chrome", 704, 34, "fork", img, hit, ai);
                bool ocrOk = hit.found && toLowerAscii(hit.word) == "fork" && !hit.hasSentenceContext;
                bool aiNoSent = !healthy || (ai.ok && !ai.contextMeaning.empty() && !ai.hasSentence());
                bool popupNoSentBox = true;
                if (healthy && ai.ok) {
                    AppConfig c = cfg_; c.uiLanguage = "en"; c.targetLanguage = "Simplified Chinese"; c.theme = "dark";
                    DictEntry de = dictMgr_.lookup(hit.word);
                    popup_.showOffline(42, de, hit, img, c, true);
                    popup_.applyAiResult(42, ai);
                    popup_.finishAnimationsNow();
                    popupNoSentBox = !popup_.hasSentenceBox() && popup_.sentenceSpeakerRectDip().empty();
                    popup_.saveCardSnapshotPng(outDir + L"\\qa_42_ctx_github_fork_dark.png", 0x0D1117);
                    popup_.hide();
                }
                check("Visual Context: GitHub Web UI 'Fork' -> Repo context & NO sentence box",
                      ocrOk && aiNoSent && popupNoSentBox,
                      "win='" + img.context.windowTitle + "' ocr='" + hit.word +
                      "' hasSent=" + std::to_string(hit.hasSentenceContext) +
                      " aiHasSent=" + std::to_string(ai.hasSentence()) +
                      " noBox=" + std::to_string(popupNoSentBox) +
                      " meaning='" + ai.contextMeaning + "'");
            }

            // (4) Real-world cross-lingual word-order inversion highlight alignment regression:
            //     "...functionally selective for task-outcome." -> highlight MUST cover 任务/结果, NEVER 选择性!
            if (healthy) {
                const wchar_t* paperCls = L"HoverDict_QaPaperHighlightWnd";
                WNDCLASSEXW pwc{};
                pwc.cbSize = sizeof(pwc);
                pwc.lpfnWndProc = [](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
                    if (m == WM_PAINT) {
                        PAINTSTRUCT ps{};
                        HDC dc = BeginPaint(h, &ps);
                        RECT rc{};
                        GetClientRect(h, &rc);
                        HBRUSH bg = CreateSolidBrush(RGB(252, 252, 252));
                        FillRect(dc, &rc, bg);
                        DeleteObject(bg);
                        SetBkMode(dc, TRANSPARENT);
                        SetTextColor(dc, RGB(18, 22, 28));
                        HFONT f = CreateFontW(-24, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                              DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Georgia");
                        HGDIOBJ old = SelectObject(dc, f);
                        RECT tr{ 36, 36, rc.right - 36, rc.bottom - 36 };
                        const wchar_t* txt =
                            L"Surprisingly, among synapses with the poorest population coupling, a second\r\n"
                            L"population of coactive synapses was discovered that was also associated with\r\n"
                            L"tuft spikes and functionally selective for task-outcome.";
                        DrawTextW(dc, txt, -1, &tr, DT_LEFT | DT_TOP | DT_WORDBREAK);
                        SelectObject(dc, old);
                        DeleteObject(f);
                        EndPaint(h, &ps);
                        return 0;
                    }
                    return DefWindowProcW(h, m, w, l);
                };
                pwc.hInstance = hInst_;
                pwc.lpszClassName = paperCls;
                RegisterClassExW(&pwc);

                HWND paperWnd = CreateWindowExW(WS_EX_TOPMOST, paperCls, L"Neuroscience Paper - PDF",
                                                WS_POPUP | WS_VISIBLE,
                                                160, 140, 920, 210, nullptr, nullptr, hInst_, nullptr);
                UpdateWindow(paperWnd);
                pumpMessages(140);

                HDC dc = GetDC(paperWnd);
                HFONT f = CreateFontW(-24, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                      DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Georgia");
                HGDIOBJ old = SelectObject(dc, f);
                TEXTMETRICW tm{};
                GetTextMetricsW(dc, &tm);
                SIZE preSz{}, tokSz{};
                const wchar_t* line3Pre = L"tuft spikes and functionally selective for ";
                const wchar_t* line3Tok = L"task-outcome";
                GetTextExtentPoint32W(dc, line3Pre, static_cast<int>(wcslen(line3Pre)), &preSz);
                GetTextExtentPoint32W(dc, line3Tok, static_cast<int>(wcslen(line3Tok)), &tokSz);
                SelectObject(dc, old);
                DeleteObject(f);
                ReleaseDC(paperWnd, dc);

                int tx = 160 + 36 + preSz.cx + tokSz.cx / 2;
                int ty = 140 + 36 + tm.tmHeight * 2 + tm.tmHeight / 2;

                CapturedImage pImg;
                OcrHit pHit;
                AiExplainResult pAi;
                if (capture_.captureAroundCursor(tx, ty, pImg)) {
                    OcrPickupOptions opts;
                    opts.sourceLanguages = { "en", "zh" };
                    pHit = ocr_.recognizeAtCursor(pImg, [this](const std::string& w) {
                        return dictMgr_.lookup(w).found;
                    }, opts);
                    std::vector<uint8_t> jpg;
                    const VlmCropMode cm = pHit.hasSentenceContext ? VlmCropMode::ProseParagraph : VlmCropMode::VisualScene;
                    if (ScreenCapture::encodeRoiWithCursorMarkerJpeg(
                            pImg, jpg, 1152, 85,
                            (cm == VlmCropMode::ProseParagraph && !pHit.paragraphRect.empty()) ? &pHit.paragraphRect : nullptr,
                            cm, 720)) {
                        AppConfig c = cfg_;
                        c.sourceLanguages = { "en", "zh" };
                        c.targetLanguage = "Simplified Chinese";
                        pAi = AiClient::explainAndTranslate(c, pHit, jpg, nullptr, &pImg.context);
                    }
                }

                std::string hlStr;
                if (!pAi.translation.highlights.empty()) {
                    const auto& sp = pAi.translation.highlights[0];
                    if (sp.start + sp.length <= pAi.translation.text.size()) {
                        hlStr = pAi.translation.text.substr(sp.start, sp.length);
                    }
                }
                bool ocrTaskOk = pHit.found && toLowerAscii(pHit.word) == "task-outcome" && pHit.hasSentenceContext;
                bool notWrongNeighbor = !hlStr.empty() &&
                    hlStr.find("\xE9\x80\x89\xE6\x8B\xA9") == std::string::npos; // Must NOT highlight 选择 / 选择性!
                bool matchesTaskOutcome =
                    hlStr.find("\xE4\xBB\xBB\xE5\x8A\xA1") != std::string::npos || // 任务
                    hlStr.find("\xE7\xBB\x93\xE6\x9E\x9C") != std::string::npos || // 结果
                    toLowerAscii(hlStr).find("task") != std::string::npos;

                if (pAi.ok) {
                    AppConfig c = cfg_; c.uiLanguage = "zh-Hans"; c.targetLanguage = "Simplified Chinese"; c.theme = "light";
                    DictEntry de = dictMgr_.lookup(pHit.word);
                    if (!de.found) { de.headword = pHit.word; de.queriedWord = pHit.word; }
                    popup_.showOffline(43, de, pHit, pImg, c, true);
                    popup_.applyAiResult(43, pAi);
                    popup_.finishAnimationsNow();
                    popup_.saveCardSnapshotPng(outDir + L"\\qa_43_highlight_task_outcome_light.png", 0xF1F3F7);
                    popup_.hide();
                }

                check("Highlight alignment on word-order inversion ('selective for task-outcome')",
                      ocrTaskOk && pAi.ok && notWrongNeighbor && matchesTaskOutcome,
                      "ocr='" + pHit.word + "' hl='" + hlStr + "' tr='" + pAi.translation.text +
                      "' meaning='" + pAi.contextMeaning + "'");

                DestroyWindow(paperWnd);
                pumpMessages(50);
            }

            // (5) Real-world scientific/biomedical identifier pickup & full sentence translation regression:
            //     Hovering "iGluSnFR3" and "included" inside dense neuroscience PDF prose MUST succeed via fast
            //     WinRT OCR with hasSentenceContext=true AND render the full sentence + translation box!
            {
                const wchar_t* sciCls = L"HoverDict_QaSciPaperWnd";
                WNDCLASSEXW swc{};
                swc.cbSize = sizeof(swc);
                swc.lpfnWndProc = [](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
                    if (m == WM_PAINT) {
                        PAINTSTRUCT ps{};
                        HDC dc = BeginPaint(h, &ps);
                        RECT rc{};
                        GetClientRect(h, &rc);
                        HBRUSH bg = CreateSolidBrush(RGB(252, 252, 252));
                        FillRect(dc, &rc, bg);
                        DeleteObject(bg);
                        SetBkMode(dc, TRANSPARENT);
                        SetTextColor(dc, RGB(18, 22, 28));
                        HFONT f = CreateFontW(-22, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                              DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Georgia");
                        HGDIOBJ old = SelectObject(dc, f);
                        RECT tr{ 36, 32, rc.right - 36, rc.bottom - 32 };
                        const wchar_t* txt =
                            L"Cre-dependent adeno-associated viral vectors (pAAV9-hSyn-FLEX-\r\n"
                            L"iGluSnFR3-v857-SGZ 175182, pAAV1-Syn-Flex-NES-jRGECO1a-\r\n"
                            L"WPRE-SV40 100853; Addgene) were injected into ALM. Two mice\r\n"
                            L"(n = 12 sessions) were only injected with iGluSnFR3 and were included\r\n"
                            L"in some analyses. Three 100 nl injections were delivered in a pattern.";
                        DrawTextW(dc, txt, -1, &tr, DT_LEFT | DT_TOP | DT_WORDBREAK);
                        SelectObject(dc, old);
                        DeleteObject(f);
                        EndPaint(h, &ps);
                        return 0;
                    }
                    return DefWindowProcW(h, m, w, l);
                };
                swc.hInstance = hInst_;
                swc.lpszClassName = sciCls;
                RegisterClassExW(&swc);

                HWND sciWnd = CreateWindowExW(WS_EX_TOPMOST, sciCls, L"Zotero - Neuroscience Paper.pdf",
                                              WS_POPUP | WS_VISIBLE,
                                              150, 140, 880, 230, nullptr, nullptr, hInst_, nullptr);
                UpdateWindow(sciWnd);
                pumpMessages(140);

                HDC dc = GetDC(sciWnd);
                HFONT f = CreateFontW(-22, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                      DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Georgia");
                HGDIOBJ old = SelectObject(dc, f);
                TEXTMETRICW tm{};
                GetTextMetricsW(dc, &tm);
                SIZE preGlu{}, tokGlu{}, preInc{}, tokInc{};
                const wchar_t* l4PreGlu = L"(n = 12 sessions) were only injected with ";
                const wchar_t* l4TokGlu = L"iGluSnFR3";
                const wchar_t* l4PreInc = L"(n = 12 sessions) were only injected with iGluSnFR3 and were ";
                const wchar_t* l4TokInc = L"included";
                GetTextExtentPoint32W(dc, l4PreGlu, static_cast<int>(wcslen(l4PreGlu)), &preGlu);
                GetTextExtentPoint32W(dc, l4TokGlu, static_cast<int>(wcslen(l4TokGlu)), &tokGlu);
                GetTextExtentPoint32W(dc, l4PreInc, static_cast<int>(wcslen(l4PreInc)), &preInc);
                GetTextExtentPoint32W(dc, l4TokInc, static_cast<int>(wcslen(l4TokInc)), &tokInc);
                SelectObject(dc, old);
                DeleteObject(f);
                ReleaseDC(sciWnd, dc);

                int gx = 150 + 36 + preGlu.cx + tokGlu.cx / 2;
                int gy = 140 + 32 + tm.tmHeight * 3 + tm.tmHeight / 2;
                int ix = 150 + 36 + preInc.cx + tokInc.cx / 2;
                int iy = gy;

                CapturedImage sImg, incImg;
                OcrHit sHit, incHit;
                AiExplainResult sAi;
                OcrPickupOptions opts;
                opts.sourceLanguages = { "en", "zh" };
                if (capture_.captureAroundCursor(gx, gy, sImg)) {
                    sHit = ocr_.recognizeAtCursor(sImg, [this](const std::string& w) {
                        return dictMgr_.lookup(w).found;
                    }, opts);
                    if (healthy) {
                        std::vector<uint8_t> jpg;
                        const VlmCropMode cm = sHit.found
                            ? (sHit.hasSentenceContext ? VlmCropMode::ProseParagraph : VlmCropMode::VisualScene)
                            : VlmCropMode::VisionFallback;
                        if (ScreenCapture::encodeRoiWithCursorMarkerJpeg(
                                sImg, jpg, 1152, 85,
                                (cm == VlmCropMode::ProseParagraph && !sHit.paragraphRect.empty()) ? &sHit.paragraphRect : nullptr,
                                cm, 720)) {
                            AppConfig c = cfg_;
                            c.sourceLanguages = { "en", "zh" };
                            c.targetLanguage = "Simplified Chinese";
                            sAi = AiClient::explainAndTranslate(c, sHit, jpg, nullptr, &sImg.context);
                        }
                    }
                }
                if (capture_.captureAroundCursor(ix, iy, incImg)) {
                    incHit = ocr_.recognizeAtCursor(incImg, [this](const std::string& w) {
                        return dictMgr_.lookup(w).found;
                    }, opts);
                }

                bool ocrGluOk = sHit.found && sHit.word == "iGluSnFR3" && sHit.hasSentenceContext &&
                                sHit.sentence.find("Two mice") != std::string::npos &&
                                sHit.sentence.find("analyses") != std::string::npos;
                bool ocrIncOk = incHit.found && toLowerAscii(incHit.word) == "included" && incHit.hasSentenceContext &&
                                incHit.sentence.find("iGluSnFR3") != std::string::npos;
                bool aiFullSentOk = !healthy || (sAi.ok && sAi.hasSentence() &&
                                                 !sAi.sentence.text.empty() && !sAi.translation.text.empty());
                bool popupHasBox = true;
                if (healthy && sAi.ok) {
                    AppConfig c = cfg_; c.uiLanguage = "zh-Hans"; c.targetLanguage = "Simplified Chinese"; c.theme = "light";
                    DictEntry de = dictMgr_.lookup(sHit.word);
                    if (!de.found) { de.headword = sHit.word; de.queriedWord = sHit.word; }
                    popup_.showOffline(44, de, sHit, sImg, c, true);
                    popup_.applyAiResult(44, sAi);
                    popup_.finishAnimationsNow();
                    popupHasBox = popup_.hasSentenceBox();
                    popup_.saveCardSnapshotPng(outDir + L"\\qa_44_scientific_iglusnfr3_light.png", 0xF1F3F7);
                    popup_.hide();
                }

                check("Scientific identifier OCR + full sentence translation ('iGluSnFR3' & 'included')",
                      ocrGluOk && ocrIncOk && aiFullSentOk && popupHasBox,
                      "ocrGlu='" + sHit.word + "' sentCtx=" + std::to_string(sHit.hasSentenceContext) +
                      " ocrInc='" + incHit.word + "' incSentCtx=" + std::to_string(incHit.hasSentenceContext) +
                      " aiWord='" + sAi.word + "' hasSent=" + std::to_string(sAi.hasSentence()) +
                      " box=" + std::to_string(popupHasBox) +
                      " tr='" + sAi.translation.text + "'");

                DestroyWindow(sciWnd);
                pumpMessages(50);
            }

            DestroyWindow(ctxWnd);
            pumpMessages(50);
        }

        // 2c) Onboarding Tutorial Wizard (Steps 1-4) & Localized Settings UI Captures (EN / ZH / TR)
        {
            AppConfig onbEn = cfg_; onbEn.uiLanguage = "en"; onbEn.theme = "dark";
            onboarding_.show(hInst_, onbEn, &dictDownloader_, &modelMgr_, [](const AppConfig&, bool) {});
            pumpMessages(140);
            bool s1 = onboarding_.saveSnapshotPng(outDir + L"\\qa_28_onb_step1_en.png");
            onboarding_.setStep(1); pumpMessages(100);
            bool s2 = onboarding_.saveSnapshotPng(outDir + L"\\qa_29_onb_step2_dicts_en.png");
            onboarding_.setStep(2); pumpMessages(100);
            bool s3 = onboarding_.saveSnapshotPng(outDir + L"\\qa_30_onb_step3_ai_en.png");
            onboarding_.setStep(3); pumpMessages(100);
            bool s4 = onboarding_.saveSnapshotPng(outDir + L"\\qa_31_onb_step4_ready_en.png");
            onboarding_.close();
            pumpMessages(60);

            AppConfig onbZh = cfg_; onbZh.uiLanguage = "zh-Hans"; onbZh.theme = "light";
            onboarding_.show(hInst_, onbZh, &dictDownloader_, &modelMgr_, [](const AppConfig&, bool) {});
            pumpMessages(140);
            bool sZh = onboarding_.saveSnapshotPng(outDir + L"\\qa_32_onb_step1_zh.png");
            onboarding_.close();
            pumpMessages(60);

            AppConfig onbTr = cfg_; onbTr.uiLanguage = "tr"; onbTr.theme = "dark";
            onboarding_.show(hInst_, onbTr, &dictDownloader_, &modelMgr_, [](const AppConfig&, bool) {});
            pumpMessages(140);
            bool sTr = onboarding_.saveSnapshotPng(outDir + L"\\qa_33_onb_step1_tr.png");
            onboarding_.close();
            pumpMessages(60);

            check("Onboarding Wizard captures (Steps 1-4 EN + ZH + TR)",
                  s1 && s2 && s3 && s4 && sZh && sTr);

            // Localized Settings General + Dictionaries tabs (TR + ZH)
            AppConfig trSet = cfg_; trSet.uiLanguage = "tr"; trSet.theme = "dark";
            settings_.show(hInst_, ctrlHwnd_, trSet, &modelMgr_, [](const AppConfig&) {}, nullptr, &dictDownloader_, []() {});
            settings_.selectTab(2);
            pumpMessages(160);
            bool setGenTr = saveHwndToPng(settings_.hwnd(), outDir + L"\\qa_34_settings_gen_tr.png");
            settings_.selectTab(3);
            pumpMessages(160);
            bool setDictTr = saveHwndToPng(settings_.hwnd(), outDir + L"\\qa_35_settings_dict_tr.png");
            settings_.close();
            pumpMessages(60);

            AppConfig zhSet = cfg_; zhSet.uiLanguage = "zh-Hans"; zhSet.theme = "light";
            settings_.show(hInst_, mainWnd_.hwnd(), zhSet, &modelMgr_, [](const AppConfig&) {}, nullptr, &dictDownloader_, []() {});
            bool independentWindow = (settings_.hwnd() != nullptr && GetWindow(settings_.hwnd(), GW_OWNER) == nullptr);
            settings_.selectTab(2);
            pumpMessages(160);
            bool setGenZh = saveHwndToPng(settings_.hwnd(), outDir + L"\\qa_36_settings_gen_zh.png");

            settings_.selectTab(1);
            settings_.selectLibrarySubTabForQa(1);
            pumpMessages(160);
            bool setLibZh = saveHwndToPng(settings_.hwnd(), outDir + L"\\qa_37_settings_lib_zh.png");

            settings_.selectTab(0);
            pumpMessages(100);
            settings_.openAdvancedModalForQa(true);
            pumpMessages(200);
            bool setAdvZh = (settings_.advancedDialogHwnd() != nullptr &&
                             saveHwndToPng(settings_.advancedDialogHwnd(), outDir + L"\\qa_38_settings_adv_zh.png"));
            settings_.openAdvancedModalForQa(false);
            pumpMessages(80);

            settings_.selectTab(3);
            pumpMessages(100);
            settings_.openDictCatalogModalForQa(true);
            pumpMessages(900); // Allow live FreeDict 320+ catalog fetch to complete for visual check
            bool setDictDlgZh = (settings_.dictCatalogDialogHwnd() != nullptr &&
                                 saveHwndToPng(settings_.dictCatalogDialogHwnd(), outDir + L"\\qa_39_dict_catalog_zh.png"));
            settings_.openDictCatalogModalForQa(false);
            settings_.close();
            pumpMessages(60);

            check("Settings independent top-level window (not pinned above MainWindow)", independentWindow);
            check("Localized Settings General, Library, Advanced & Dict Catalog Popup captures (TR + ZH)",
                  setGenTr && setDictTr && setGenZh && setLibZh && setAdvZh && setDictDlgZh);
        }

        // 3) Settings window (Light & Dark + Library + Advanced modal captures + Save & Apply stay-open/dirty-gating)
        {
            AppConfig lightSetCfg = cfg_;
            lightSetCfg.theme = "light";
            int applyCount = 0;
            AppConfig lastAppliedCfg;
            settings_.show(hInst_, ctrlHwnd_, lightSetCfg, &modelMgr_, [&](const AppConfig& c) {
                ++applyCount;
                lastAppliedCfg = c;
            });
            pumpMessages(180);
            bool cleanInitially = !settings_.hasPendingChanges();
            bool noOpSave = !settings_.clickSaveForQa() && applyCount == 0 && settings_.isOpen();
            check("Settings window (Light, AI & Models) capture",
                  settings_.isOpen() && saveHwndToPng(settings_.hwnd(), outDir + L"\\qa_8_settings_light.png"));
            settings_.selectProviderForQa(1);
            pumpMessages(120);
            bool dirtyAfterProv = settings_.hasPendingChanges();
            check("Settings window (Light, Pending Unsaved Provider) capture",
                  settings_.isOpen() && saveHwndToPng(settings_.hwnd(), outDir + L"\\qa_22_settings_pending_light.png"));
            settings_.selectProviderForQa(0);
            pumpMessages(60);
            bool cleanAfterRevert = !settings_.hasPendingChanges();
            settings_.selectTab(1);
            pumpMessages(140);
            check("Settings window (Light, Model Library) capture",
                  settings_.isOpen() && saveHwndToPng(settings_.hwnd(), outDir + L"\\qa_19_settings_library_light.png"));
            settings_.openAdvancedModalForQa(true);
            pumpMessages(160);
            HWND advHwnd = settings_.advancedDialogHwnd();
            check("Settings window (Light, Advanced Modal Native Popup) capture",
                  settings_.isOpen() && advHwnd != nullptr &&
                  saveHwndToPng(advHwnd, outDir + L"\\qa_20_settings_adv_light.png"));
            settings_.openAdvancedModalForQa(false);

            // Change provider and Save & Apply: must apply, keep window open, and disable Save & Apply again
            settings_.selectTab(0);
            settings_.selectProviderForQa(3); // Off
            pumpMessages(60);
            bool savedProv = settings_.clickSaveForQa() && applyCount == 1 &&
                             lastAppliedCfg.ai.effectiveProvider() == AiProvider::Off &&
                             settings_.isOpen() && !settings_.hasPendingChanges();
            bool secondSaveNoOp = !settings_.clickSaveForQa() && applyCount == 1 && settings_.isOpen();
            pumpMessages(80);
            saveHwndToPng(settings_.hwnd(), outDir + L"\\qa_22b_settings_saved_light.png");

            // General setting change -> Save & Apply stays open and disables again
            bool origAutoRead = lightSetCfg.autoReadOnHover;
            settings_.toggleAutoReadForQa();
            bool dirtyAfterGen = settings_.hasPendingChanges();
            bool savedGen = settings_.clickSaveForQa() && applyCount == 2 &&
                            lastAppliedCfg.autoReadOnHover == !origAutoRead &&
                            settings_.isOpen() && !settings_.hasPendingChanges();

            // Startup & Boot-to-Minimize toggles -> dirty gating + Save & Apply persistence
            bool origLaunch = lastAppliedCfg.launchAtStartup;
            bool origMin = lastAppliedCfg.startMinimized;
            settings_.selectTab(2);
            settings_.toggleLaunchAtStartupForQa();
            settings_.toggleStartMinimizedForQa();
            pumpMessages(80);
            bool dirtyAfterStartup = settings_.hasPendingChanges();
            bool savedStartup = settings_.clickSaveForQa() && applyCount == 3 &&
                                lastAppliedCfg.launchAtStartup == !origLaunch &&
                                lastAppliedCfg.startMinimized == !origMin &&
                                settings_.isOpen() && !settings_.hasPendingChanges();
            pumpMessages(80);
            saveHwndToPng(settings_.hwnd(), outDir + L"\\qa_36b_settings_gen_en_light.png");

            check("Save & Apply keeps Settings open and disables when unchanged",
                  cleanInitially && noOpSave && dirtyAfterProv && cleanAfterRevert &&
                  savedProv && secondSaveNoOp && dirtyAfterGen && savedGen &&
                  dirtyAfterStartup && savedStartup,
                  "clean0=" + std::to_string(cleanInitially) +
                  " noOp=" + std::to_string(noOpSave) +
                  " dirtyP=" + std::to_string(dirtyAfterProv) +
                  " rev=" + std::to_string(cleanAfterRevert) +
                  " saveP=" + std::to_string(savedProv) +
                  " noOp2=" + std::to_string(secondSaveNoOp) +
                  " dirtyG=" + std::to_string(dirtyAfterGen) +
                  " saveG=" + std::to_string(savedGen) +
                  " dirtyS=" + std::to_string(dirtyAfterStartup) +
                  " saveS=" + std::to_string(savedStartup));

            settings_.close();
            pumpMessages(50);

            AppConfig darkSetCfg = cfg_;
            darkSetCfg.theme = "dark";
            settings_.show(hInst_, ctrlHwnd_, darkSetCfg, &modelMgr_, [](const AppConfig&) {});
            pumpMessages(180);
            check("Settings window (Dark, AI & Models) capture",
                  settings_.isOpen() && saveHwndToPng(settings_.hwnd(), outDir + L"\\qa_16_settings_dark.png"));
            settings_.selectTab(1);
            pumpMessages(140);
            check("Settings window (Dark, Model Library) capture",
                  settings_.isOpen() && saveHwndToPng(settings_.hwnd(), outDir + L"\\qa_21_settings_library_dark.png"));
            settings_.close();
            pumpMessages(50);
        }

        // 4) Long-running Memory, GDI, USER & Kernel Handle Leak Stress Test!
        {
            AppConfig darkCfg = cfg_;
            darkCfg.theme = "dark";
            AppConfig lightCfg = cfg_;
            lightCfg.theme = "light";
            if (!qaAi.ok) {
                qaAi.ok = true;
                qaAi.word = "ubiquitous";
                qaAi.providerLabel = "Local VLM";
                qaAi.contextMeaning = "无处不在的";
                qaAi.sentence = highlightWordInSentence("Networks have become ubiquitous across cities.", "ubiquitous");
                qaAi.translation = parseHighlightMarkers("网络在城市中已[[无处不在]]。");
            }

            // Warmup all windows & caches before taking steady-state baseline
            auto runBatch = [&](int popupN, int mainN, int setN) {
                WordHighlightAnchor leakHlAnchor;
                leakHlAnchor.enableContentWatch = false;
                WordBackdropStyle leakHlBg;
                for (int i = 0; i < popupN; ++i) {
                    const AppConfig& c = (i % 2 == 0) ? darkCfg : lightCfg;
                    leakHlBg.isDarkBackdrop = (i % 2 == 0);
                    wordHighlight_.showWord(200 + i, qaOcr.wordRect, qaImg.dpi, qaImg.monitorRect,
                                            leakHlBg, WordContentSignature{}, leakHlAnchor, 120.0f, true);
                    wordHighlight_.finishAnimationsNow();
                    popup_.showOffline(200 + i, qaDict, qaOcr, qaImg, c, true);
                    popup_.applyAiResult(200 + i, qaAi);
                    popup_.finishAnimationsNow();
                    popup_.hide();
                    wordHighlight_.hideImmediate();
                }
                mainWnd_.showAndFocus();
                const char* words[] = { "ephemeral", "ubiquitous", "render", "resilient", "HWND" };
                for (int i = 0; i < mainN; ++i) {
                    mainWnd_.setQueryAndTrigger(words[i % 5], false);
                    pumpMessages(10);
                }
                mainWnd_.setQueryAndTrigger("", false);
                mainWnd_.hide();
                for (int i = 0; i < setN; ++i) {
                    settings_.show(hInst_, ctrlHwnd_, (i % 2) ? darkCfg : lightCfg, &modelMgr_, [](const AppConfig&) {});
                    pumpMessages(20);
                    settings_.close();
                }
                pumpMessages(80);
            };

            runBatch(30, 5, 4);
            pumpMessages(150);
            ResourceSnapshot s0 = captureProcessResources();

            runBatch(100, 15, 6);
            pumpMessages(150);
            ResourceSnapshot s1 = captureProcessResources();

            runBatch(200, 30, 12);
            pumpMessages(150);
            ResourceSnapshot s2 = captureProcessResources();

            int dGdi  = static_cast<int>(s2.gdiObjects) - static_cast<int>(s0.gdiObjects);
            int dUser = static_cast<int>(s2.userObjects) - static_cast<int>(s0.userObjects);
            int dHnd  = static_cast<int>(s2.handles) - static_cast<int>(s0.handles);
            int dMem1 = static_cast<int>(s1.privateKB) - static_cast<int>(s0.privateKB);
            int dMem2 = static_cast<int>(s2.privateKB) - static_cast<int>(s1.privateKB);
            int dMemTot = static_cast<int>(s2.privateKB) - static_cast<int>(s0.privateKB);

            bool stable = (dGdi <= 2 && dUser <= 2 && dHnd <= 8 && dMem2 < 6144 && dMemTot < 8192);
            check("Long-running steady-state leak test (300 popups + 45 main + 18 settings)",
                  stable,
                  "dGDI=" + std::to_string(dGdi) +
                  " dUSER=" + std::to_string(dUser) +
                  " dHandles=" + std::to_string(dHnd) +
                  " dMem100=" + std::to_string(dMem1) + "KB" +
                  " dMemNext200=" + std::to_string(dMem2) + "KB" +
                  " dMemTot=" + std::to_string(dMemTot) + "KB" +
                  " (GDI=" + std::to_string(s2.gdiObjects) +
                  " USER=" + std::to_string(s2.userObjects) +
                  " H=" + std::to_string(s2.handles) +
                  " MemMB=" + std::to_string(s2.privateKB / 1024) + ")");
        }

        std::ofstream rf(outDir + L"\\qa_report.txt", std::ios::binary);
        rf << rep.str();
        rf.close();
        shutdown();
        return allPass ? 0 : 2;
    }

private:
    struct LookupJob {
        uint64_t reqId = 0;
        int cursorX = 0;
        int cursorY = 0;
        AppConfig cfgSnap;
        std::shared_ptr<std::atomic<bool>> cancelFlag;
    };

    struct MainAiJob {
        uint64_t reqId = 0;
        std::string query;
        AppConfig cfgSnap;
        std::shared_ptr<std::atomic<bool>> cancelFlag;
    };

    void postUiEvent(UiEvent ev) {
        if (shuttingDown_.load(std::memory_order_acquire)) return;
        {
            std::lock_guard<std::mutex> lock(uiQueueMu_);
            uiQueue_.push_back(std::move(ev));
        }
        HWND h = ctrlHwnd_.load(std::memory_order_acquire);
        if (h) PostMessageW(h, WM_APP_DRAIN_UI, 0, 0);
    }

    void drainUiEvents() {
        std::deque<UiEvent> batch;
        {
            std::lock_guard<std::mutex> lock(uiQueueMu_);
            batch.swap(uiQueue_);
        }
        for (auto& ev : batch) {
            switch (ev.kind) {
                case UiEvent::Kind::OfflineReady:
                    if (ev.offline && ev.offline->requestId == currentReqId_.load()) {
                        if (uiArmed_) {
                            presentOfflinePayload(*ev.offline);
                        } else {
                            if (cfg_.highlightPickedWord &&
                                !ev.offline->isVisionFallbackPending &&
                                !ev.offline->ocrHit.wordRect.empty()) {
                                float elapsedMs = std::chrono::duration<float, std::milli>(
                                    std::chrono::steady_clock::now() - prefetchStartTime_).count();
                                float fadeInMs = computeHighlightFadeInMs(cfg_.holdMs, elapsedMs, true);
                                wordHighlight_.showWord(
                                    ev.offline->requestId,
                                    ev.offline->ocrHit.wordRect,
                                    ev.offline->capInfo.dpi,
                                    ev.offline->capInfo.monitorRect,
                                    ev.offline->wordBackdrop,
                                    ev.offline->wordSignature,
                                    ev.offline->wordAnchor,
                                    fadeInMs,
                                    false);
                            }
                            bufferedOffline_ = std::move(ev.offline);
                        }
                    }
                    break;

                case UiEvent::Kind::LookupMissed:
                    if (ev.requestId == currentReqId_.load() && !uiArmed_) {
                        prefetchMissed_ = true;
                        prefetchCaptureFailed_ = ev.flag;
                    }
                    break;

                case UiEvent::Kind::AiResult:
                    if (ev.ai && ev.ai->requestId == currentReqId_.load()) {
                        if (uiArmed_) {
                            applyAiPayload(*ev.ai);
                        } else {
                            bufferedAi_ = std::move(ev.ai);
                        }
                    }
                    break;

                case UiEvent::Kind::AiDone:
                    if (ev.requestId == currentReqId_.load()) {
                        if (uiArmed_) {
                            popup_.finishAiPending(ev.requestId, ev.flag);
                        } else {
                            bufferedAiDone_ = true;
                            bufferedAiDoneHideIfBlank_ = ev.flag;
                        }
                    }
                    break;

                case UiEvent::Kind::MainAiResult:
                    if (ev.ai) {
                        mainWnd_.applyAiResult(ev.ai->requestId, ev.ai->result);
                    }
                    break;

                case UiEvent::Kind::AiStatus:
                    mainWnd_.setAiServerStatus(ev.text, ev.flag);
                    break;

                case UiEvent::Kind::DictsLoaded:
                    mainWnd_.updateConfig(cfg_, ev.count);
                    break;

                case UiEvent::Kind::TtsState:
                    popup_.setSpeaking(ev.requestId, ev.flag);
                    mainWnd_.setSpeaking(ev.requestId, ev.flag);
                    break;
            }
        }
    }

    void startWorkers() {
        shuttingDown_.store(false, std::memory_order_release);
        bgStop_.store(false, std::memory_order_release);
        lookupWorker_  = std::thread([this]() { lookupWorkerLoop(); });
        mainAiWorker_  = std::thread([this]() { mainAiWorkerLoop(); });
        bgWorker_      = std::thread([this]() { bgWorkerLoop(); });
        runtimeWorker_ = std::thread([this]() { runtimeWorkerLoop(); });
    }

    void stopWorkers() {
        shuttingDown_.store(true, std::memory_order_release);
        cancelActiveLookup();
        cancelMainAi();
        bgStop_.store(true, std::memory_order_release);
        localRuntime_.requestStop();

        lookupCv_.notify_all();
        mainAiCv_.notify_all();
        bgCv_.notify_all();
        runtimeCv_.notify_all();

        if (lookupWorker_.joinable()) lookupWorker_.join();
        if (mainAiWorker_.joinable()) mainAiWorker_.join();
        if (bgWorker_.joinable()) bgWorker_.join();
        if (runtimeWorker_.joinable()) runtimeWorker_.join();
    }

    void lookupWorkerLoop() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        while (true) {
            LookupJob job;
            {
                std::unique_lock<std::mutex> lock(lookupMu_);
                lookupCv_.wait(lock, [this]() {
                    return shuttingDown_.load(std::memory_order_acquire) || hasPendingLookup_;
                });
                if (shuttingDown_.load(std::memory_order_acquire)) break;
                job = std::move(pendingLookup_);
                hasPendingLookup_ = false;
            }
            if (job.cancelFlag && job.cancelFlag->load(std::memory_order_acquire)) continue;
            executeLookupJob(job);
        }
        CoUninitialize();
    }

    void executeLookupJob(const LookupJob& job) {
        const auto& cancelFlag = job.cancelFlag;
        const auto& cfgSnap = job.cfgSnap;
        const uint64_t reqId = job.reqId;

        CapturedImage img;
        if (!capture_.captureAroundCursor(job.cursorX, job.cursorY, img)) {
            logWarn("ScreenCapture failed at (" + std::to_string(job.cursorX) + ", " + std::to_string(job.cursorY) + ")");
            if (!cancelFlag->load(std::memory_order_acquire)) {
                UiEvent ev;
                ev.kind = UiEvent::Kind::LookupMissed;
                ev.requestId = reqId;
                ev.flag = true; // captureFailed
                postUiEvent(std::move(ev));
            }
            return;
        }
        if (cancelFlag->load(std::memory_order_acquire)) return;

        OcrPickupOptions ocrOpts;
        ocrOpts.sourceLanguages = cfgSnap.sourceLanguages;
        OcrHit hit = ocr_.recognizeAtCursor(img, [this](const std::string& w) {
            return dictMgr_.lookup(w).found;
        }, ocrOpts);
        if (cancelFlag->load(std::memory_order_acquire)) return;

        const bool aiEnabled = (cfgSnap.ai.effectiveProvider() != AiProvider::Off);

        if (!hit.found) {
            bool uniform = isUniformNearCursor(img);
            bool useVision = cfgSnap.ai.effectiveVisionEnabled();
            logInfo("WinRT OCR found no word under cursor; trying Vision fallback=" +
                    std::string((aiEnabled && useVision && !uniform) ? "yes" : "no") +
                    (uniform ? " (uniform cursor patch)" : ""));
            if (aiEnabled && useVision && !uniform) {
                // Immediately present the exact same loading popup language (pulsing indicator + 2px bottom shimmer)
                // so fallback identification delay feels identical to AI translation loading!
                {
                    auto off = std::make_unique<OfflinePayload>();
                    off->requestId = reqId;
                    off->capInfo = img;
                    off->capInfo.bgra.clear();
                    off->aiPending = true;
                    off->isVisionFallbackPending = true;
                    UiEvent evOff;
                    evOff.kind = UiEvent::Kind::OfflineReady;
                    evOff.offline = std::move(off);
                    postUiEvent(std::move(evOff));
                }

                std::vector<uint8_t> jpeg;
                bool encoded = ScreenCapture::encodeRoiWithCursorMarkerJpeg(
                    img, jpeg, 1152, 85, nullptr, VlmCropMode::VisionFallback, 720);
                if (encoded && !cancelFlag->load(std::memory_order_acquire)) {
                    AiExplainResult aiRes = AiClient::explainAndTranslate(
                        cfgSnap, hit, jpeg, cancelFlag.get(), &img.context);
                    if (!cancelFlag->load(std::memory_order_acquire)) {
                        std::string cleanWord = sanitizeAiWord(aiRes.word);
                        if (aiRes.ok && !cleanWord.empty()) {
                            aiRes.word = cleanWord;
                            DictEntry entry = dictMgr_.lookup(cleanWord);
                            if (!entry.found) {
                                entry.headword = cleanWord;
                                entry.queriedWord = cleanWord;
                            }
                            auto aip = std::make_unique<AiPayload>();
                            aip->requestId = reqId;
                            aip->hasCorrectedDict = true;
                            aip->correctedDict = std::move(entry);
                            aip->result = std::move(aiRes);
                            UiEvent evAi;
                            evAi.kind = UiEvent::Kind::AiResult;
                            evAi.ai = std::move(aip);
                            postUiEvent(std::move(evAi));
                        } else {
                            // If Vision succeeded with empty word (blank area), hide loading card cleanly;
                            // if Vision errored/timed out, show localized fallback failure hint.
                            UiEvent evDone;
                            evDone.kind = UiEvent::Kind::AiDone;
                            evDone.requestId = reqId;
                            evDone.flag = aiRes.ok; // hideIfBlank
                            postUiEvent(std::move(evDone));
                        }
                    }
                } else if (!cancelFlag->load(std::memory_order_acquire)) {
                    UiEvent evDone;
                    evDone.kind = UiEvent::Kind::AiDone;
                    evDone.requestId = reqId;
                    evDone.flag = false;
                    postUiEvent(std::move(evDone));
                }
                return;
            }

            if (!cancelFlag->load(std::memory_order_acquire)) {
                UiEvent ev;
                ev.kind = UiEvent::Kind::LookupMissed;
                ev.requestId = reqId;
                ev.flag = false;
                postUiEvent(std::move(ev));
            }
            return;
        }

        logInfo("OCR hit '" + hit.word + "' in " + std::to_string(static_cast<int>(hit.elapsedMs)) + "ms" +
                (hit.hasSentenceContext ? " [sentence]" : " [ui/standalone]") +
                (!img.context.windowTitle.empty() ? (" | win=\"" + img.context.windowTitle + "\"") : "") +
                (!img.context.processName.empty() ? (" (" + img.context.processName + ")") : ""));

        DictEntry entry = dictMgr_.lookup(hit.word);
        if (!entry.found) {
            entry.headword = hit.word;
            entry.queriedWord = hit.word;
        }
        DictEntry initialDictMeta;
        initialDictMeta.found = entry.found;
        initialDictMeta.lemma = entry.lemma;

        {
            auto off = std::make_unique<OfflinePayload>();
            off->requestId = reqId;
            off->entry = std::move(entry);
            off->ocrHit = hit;
            if (!hit.wordRect.empty()) {
                off->wordBackdrop = analyzeWordBackdrop(img, hit.wordRect);
                off->wordSignature = extractWordContentSignature(img, hit.wordRect);
                off->wordAnchor = captureWordHighlightAnchor(img, hit.wordRect);
            }
            off->capInfo = img;
            off->capInfo.bgra.clear();
            off->aiPending = aiEnabled;
            UiEvent ev;
            ev.kind = UiEvent::Kind::OfflineReady;
            ev.offline = std::move(off);
            postUiEvent(std::move(ev));
        }

        if (aiEnabled && !cancelFlag->load(std::memory_order_acquire)) {
            bool useVision = cfgSnap.ai.effectiveVisionEnabled();

            std::vector<uint8_t> jpeg;
            if (useVision) {
                const VlmCropMode cropMode = hit.hasSentenceContext
                    ? VlmCropMode::ProseParagraph
                    : VlmCropMode::VisualScene;
                const RectI* focusRect = (cropMode == VlmCropMode::ProseParagraph && !hit.paragraphRect.empty())
                    ? &hit.paragraphRect
                    : nullptr;
                ScreenCapture::encodeRoiWithCursorMarkerJpeg(
                    img, jpeg, 1152, 85, focusRect, cropMode, 720);
            }

            AiExplainResult aiRes = AiClient::explainAndTranslate(
                cfgSnap, hit, jpeg, cancelFlag.get(), &img.context);
            if (!cancelFlag->load(std::memory_order_acquire)) {
                if (aiRes.ok) {
                    auto aip = std::make_unique<AiPayload>();
                    aip->requestId = reqId;
                    if (shouldReplaceOcrWordWithAiWord(hit.word, initialDictMeta, aiRes.word, aiRes.sentence.text)) {
                        std::string corrected = sanitizeAiWord(aiRes.word);
                        aiRes.word = corrected;
                        DictEntry correctedEntry = dictMgr_.lookup(corrected);
                        if (!correctedEntry.found) {
                            correctedEntry.headword = corrected;
                            correctedEntry.queriedWord = corrected;
                        }
                        logInfo("AI corrected word '" + hit.word + "' -> '" + corrected + "'" +
                                (correctedEntry.found ? " (dict hit" +
                                    (!correctedEntry.lemma.empty() ? (", lemma=" + correctedEntry.lemma) : "") + ")"
                                    : " (no dict entry)"));
                        aip->hasCorrectedDict = true;
                        aip->correctedDict = std::move(correctedEntry);
                    } else if (toLowerUtf8(aiRes.word) != toLowerUtf8(hit.word)) {
                        aiRes.word = hit.word;
                        if (!aiRes.sentence.text.empty()) {
                            auto reHl = highlightWordInSentence(aiRes.sentence.text, hit.word);
                            if (!reHl.highlights.empty()) {
                                aiRes.sentence = std::move(reHl);
                            }
                        }
                    }
                    aip->result = std::move(aiRes);
                    UiEvent ev;
                    ev.kind = UiEvent::Kind::AiResult;
                    ev.ai = std::move(aip);
                    postUiEvent(std::move(ev));
                } else {
                    UiEvent ev;
                    ev.kind = UiEvent::Kind::AiDone;
                    ev.requestId = reqId;
                    postUiEvent(std::move(ev));
                }
            }
        }
    }

    void mainAiWorkerLoop() {
        while (true) {
            MainAiJob job;
            {
                std::unique_lock<std::mutex> lock(mainAiMu_);
                mainAiCv_.wait(lock, [this]() {
                    return shuttingDown_.load(std::memory_order_acquire) || hasPendingMainAi_;
                });
                if (shuttingDown_.load(std::memory_order_acquire)) break;
                job = std::move(pendingMainAi_);
                hasPendingMainAi_ = false;
            }
            if (job.cancelFlag && job.cancelFlag->load(std::memory_order_acquire)) continue;

            AiExplainResult res = AiClient::explainOrTranslateText(job.cfgSnap, job.query, job.cancelFlag.get());
            if (!job.cancelFlag->load(std::memory_order_acquire) && !shuttingDown_.load(std::memory_order_acquire)) {
                auto payload = std::make_unique<AiPayload>();
                payload->requestId = job.reqId;
                payload->result = std::move(res);
                UiEvent ev;
                ev.kind = UiEvent::Kind::MainAiResult;
                ev.ai = std::move(payload);
                postUiEvent(std::move(ev));
            }
        }
    }

    void bgWorkerLoop() {
        while (true) {
            std::function<void(const std::atomic<bool>&)> task;
            {
                std::unique_lock<std::mutex> lock(bgMu_);
                bgCv_.wait(lock, [this]() {
                    return shuttingDown_.load(std::memory_order_acquire) || !bgTasks_.empty();
                });
                if (shuttingDown_.load(std::memory_order_acquire)) break;
                task = std::move(bgTasks_.front());
                bgTasks_.pop_front();
            }
            if (task) task(bgStop_);
        }
    }

    void runtimeWorkerLoop() {
        while (true) {
            std::function<void(const std::atomic<bool>&)> task;
            {
                std::unique_lock<std::mutex> lock(runtimeMu_);
                runtimeCv_.wait(lock, [this]() {
                    return shuttingDown_.load(std::memory_order_acquire) || hasPendingRuntimeTask_;
                });
                if (shuttingDown_.load(std::memory_order_acquire)) break;
                task = std::move(pendingRuntimeTask_);
                hasPendingRuntimeTask_ = false;
            }
            if (task) task(shuttingDown_);
        }
    }

    void enqueueBgTask(std::function<void(const std::atomic<bool>&)> fn) {
        {
            std::lock_guard<std::mutex> lock(bgMu_);
            if (bgTasks_.size() >= 32) bgTasks_.pop_front();
            bgTasks_.push_back(std::move(fn));
        }
        bgCv_.notify_one();
    }

    void enqueueRuntimeTask(std::function<void(const std::atomic<bool>&)> fn) {
        // Cancel any previous in-flight llama-server startup/probe immediately (non-blocking)
        localRuntime_.requestStop();
        {
            std::lock_guard<std::mutex> lock(runtimeMu_);
            pendingRuntimeTask_ = std::move(fn);
            hasPendingRuntimeTask_ = true;
        }
        runtimeCv_.notify_one();
    }

    void updatePendingAiStatusLabel() {
        const AiProvider prov = cfg_.ai.effectiveProvider();
        if (prov == AiProvider::Off) {
            mainWnd_.setAiServerStatus("Offline Only", false);
        } else if (prov == AiProvider::CloudApi) {
            std::string cm = cfg_.ai.cloudModel.empty() ? "Not configured" : cfg_.ai.cloudModel;
            mainWnd_.setAiServerStatus("Cloud API · " + cm, !cfg_.ai.cloudEndpoint.empty() && !cfg_.ai.cloudModel.empty());
        } else if (prov == AiProvider::ExternalLocal) {
            std::string srvLbl = inferExternalServerLabel(cfg_.ai.externalEndpoint);
            std::string mdLbl = cfg_.ai.externalModel.empty() ? "No model set" : cfg_.ai.externalModel;
            mainWnd_.setAiServerStatus("Probing " + srvLbl + " (" + mdLbl + ")...", false);
        } else if (cfg_.ai.managedLlama.autoStart || cfg_.ai.managedLlama.translateAutoStart) {
            std::string alias = cfg_.ai.managedLlama.modelAlias.empty() ? cfg_.ai.model : cfg_.ai.managedLlama.modelAlias;
            std::string tAlias = cfg_.ai.managedLlama.translateModelAlias.empty() ? cfg_.ai.translateModel : cfg_.ai.managedLlama.translateModelAlias;
            bool split = (cfg_.ai.mode == "local_split" && cfg_.ai.managedLlama.translateAutoStart && !tAlias.empty());
            mainWnd_.setAiServerStatus(split ? ("Loading " + alias + " + " + tAlias + "...") : ("Loading " + alias + "..."), false);
        } else {
            mainWnd_.setAiServerStatus("Built-in Local (No model selected)", false);
        }
    }

    void enqueueBgDictLoad(const std::vector<std::string>& paths) {
        enqueueBgTask([this, paths](const std::atomic<bool>& stop) {
            if (stop.load(std::memory_order_acquire)) return;
            dictMgr_.loadFromPaths(paths);
            if (stop.load(std::memory_order_acquire)) return;
            UiEvent ev;
            ev.kind = UiEvent::Kind::DictsLoaded;
            ev.count = totalLoadedEntries();
            postUiEvent(std::move(ev));
        });
    }

    void startManagedAiOrProbe() {
        AppConfig snap = cfg_;
        const AiProvider prov = snap.ai.effectiveProvider();
        if (prov == AiProvider::Off) {
            mainWnd_.setAiServerStatus("Offline Only", false);
            enqueueRuntimeTask([this](const std::atomic<bool>&) {
                localRuntime_.stopManagedLlama();
            });
            return;
        }
        if (prov == AiProvider::CloudApi) {
            std::string cm = snap.ai.cloudModel.empty() ? "Not configured" : snap.ai.cloudModel;
            mainWnd_.setAiServerStatus("Cloud API · " + cm, !snap.ai.cloudEndpoint.empty() && !snap.ai.cloudModel.empty());
            enqueueRuntimeTask([this](const std::atomic<bool>&) {
                localRuntime_.stopManagedLlama();
            });
            return;
        }
        if (prov == AiProvider::ExternalLocal) {
            std::string srvLbl = inferExternalServerLabel(snap.ai.externalEndpoint);
            std::string mdLbl = snap.ai.externalModel.empty() ? "No model set" : snap.ai.externalModel;
            mainWnd_.setAiServerStatus("Probing " + srvLbl + " (" + mdLbl + ")...", false);
            enqueueRuntimeTask([this, snap, srvLbl, mdLbl](const std::atomic<bool>& stop) {
                if (stop.load(std::memory_order_acquire)) return;
                localRuntime_.stopManagedLlama();
                if (stop.load(std::memory_order_acquire)) return;
                auto det = LocalRuntimeManager::probeEndpointModels(snap.ai.externalEndpoint, snap.ai.externalApiKey, &stop);
                if (stop.load(std::memory_order_acquire)) return;
                UiEvent ev;
                ev.kind = UiEvent::Kind::AiStatus;
                ev.flag = det.found;
                ev.text = det.found
                    ? (srvLbl + " · " + mdLbl + " (Ready)")
                    : (srvLbl + " Offline (Check Settings)");
                postUiEvent(std::move(ev));
            });
            return;
        }

        // AiProvider::BuiltinLocal — managed llama-server
        if (snap.ai.managedLlama.autoStart || snap.ai.managedLlama.translateAutoStart) {
            ManagedLlamaConfig mlCfg = snap.ai.managedLlama;
            if (mlCfg.modelAlias.empty()) mlCfg.modelAlias = snap.ai.model;
            if (mlCfg.translateModelAlias.empty()) mlCfg.translateModelAlias = snap.ai.translateModel;
            if (snap.ai.mode != "local_split") {
                mlCfg.translateAutoStart = false;
            }
            std::string loadingLbl = (mlCfg.translateAutoStart && !mlCfg.translateModelAlias.empty())
                ? ("Loading " + mlCfg.modelAlias + " + " + mlCfg.translateModelAlias + "...")
                : ("Loading " + mlCfg.modelAlias + "...");
            mainWnd_.setAiServerStatus(loadingLbl, false);

            enqueueRuntimeTask([this, mlCfg](const std::atomic<bool>& stop) {
                if (stop.load(std::memory_order_acquire)) return;
                localRuntime_.startManagedLlamaAsync(mlCfg, [this](bool ready, const std::string& detail) {
                    UiEvent ev;
                    ev.kind = UiEvent::Kind::AiStatus;
                    ev.flag = ready;
                    ev.text = detail;
                    postUiEvent(std::move(ev));
                });
            });
        } else {
            mainWnd_.setAiServerStatus("Built-in Local (No model selected)", false);
            enqueueRuntimeTask([this](const std::atomic<bool>&) {
                localRuntime_.stopManagedLlama();
            });
        }
    }

    size_t totalLoadedEntries() const {
        size_t total = 0;
        for (const auto& info : dictMgr_.loadedInfo()) total += info.entries;
        return total;
    }

    void openOnboarding() {
        onboarding_.show(
            hInst_, cfg_, &dictDownloader_, &modelMgr_,
            [this](const AppConfig& updatedCfg, bool openSettingsAfter) {
                applyNewConfig(updatedCfg);
                mainWnd_.showAndFocus();
                if (openSettingsAfter) {
                    openSettings();
                }
            });
    }

    void openSettings() {
        HWND owner = mainWnd_.isVisible() ? mainWnd_.hwnd() : ctrlHwnd_.load(std::memory_order_acquire);
        struct ActiveModelsState {
            std::mutex mu;
            std::string primPath;
            std::string transPath;
            std::string visId;
            std::string transId;
            void update(const AppConfig& c) {
                std::lock_guard<std::mutex> lock(mu);
                primPath = toLowerAscii(c.ai.managedLlama.modelPath);
                transPath = toLowerAscii(c.ai.managedLlama.translateModelPath);
                visId = c.ai.activeVisionModelId;
                transId = c.ai.activeTranslateModelId;
            }
            bool matches(const InstalledModel& m) {
                std::lock_guard<std::mutex> lock(mu);
                std::string mpLow = toLowerAscii(m.modelPath);
                return mpLow == primPath || mpLow == transPath ||
                       m.id == visId || m.id == transId;
            }
        };
        auto activeModels = std::make_shared<ActiveModelsState>();
        activeModels->update(cfg_);
        settings_.show(
            hInst_, owner, cfg_, &modelMgr_,
            [this, activeModels](const AppConfig& c) {
                applyNewConfig(c);
                activeModels->update(c);
            },
            [this, activeModels](const InstalledModel& m) {
                // Runs on SettingsWindow's background delete thread: stop managed llama-server(s)
                // before deleting model files so Windows releases file locks without blocking UI.
                if (activeModels->matches(m)) {
                    localRuntime_.stopManagedLlama();
                }
            },
            &dictDownloader_,
            [this]() { openOnboarding(); });
    }

    void shutdown() {
        if (shutdownDone_) return;
        shutdownDone_ = true;

        hotkeys_.stop();
        dictDownloader_.cancelDownload();
        modelMgr_.cancelDownload();
        localRuntime_.requestStop();
        stopWorkers();
        localRuntime_.stopManagedLlama();
        tts_.stop();
        onboarding_.close();
        settings_.close();
        settings_.waitForBackgroundTasks();
        mainWnd_.destroy();
        wordHighlight_.destroy();
        popup_.destroy();
        tray_.destroy();

        HWND h = ctrlHwnd_.exchange(nullptr, std::memory_order_acq_rel);
        if (h) {
            WTSUnRegisterSessionNotification(h);
            DestroyWindow(h);
        }
        {
            std::lock_guard<std::mutex> lock(uiQueueMu_);
            uiQueue_.clear();
        }
        Logger::instance().shutdown();
    }

    void cancelActiveLookup() {
        std::lock_guard<std::mutex> lock(cancelMu_);
        if (activeCancel_) activeCancel_->store(true, std::memory_order_release);
    }

    void cancelMainAi() {
        std::lock_guard<std::mutex> lock(cancelMu_);
        if (mainCancel_) mainCancel_->store(true, std::memory_order_release);
    }

    void enqueueMainAiQuery(uint64_t reqId, const std::string& query) {
        auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
        {
            std::lock_guard<std::mutex> lock(cancelMu_);
            if (mainCancel_) mainCancel_->store(true, std::memory_order_release);
            mainCancel_ = cancelFlag;
        }
        {
            std::lock_guard<std::mutex> lock(mainAiMu_);
            pendingMainAi_ = MainAiJob{ reqId, query, cfg_, std::move(cancelFlag) };
            hasPendingMainAi_ = true;
        }
        mainAiCv_.notify_one();
    }

    void beginPrefetchAt(int cursorX, int cursorY) {
        logInfo("Background prefetch started on key press at (" + std::to_string(cursorX) + ", " + std::to_string(cursorY) + ")");
        uiArmed_ = false;
        prefetchStartTime_ = std::chrono::steady_clock::now();
        prefetchCursorX_ = cursorX;
        prefetchCursorY_ = cursorY;
        prefetchMissed_ = false;
        prefetchCaptureFailed_ = false;
        bufferedOffline_.reset();
        bufferedAi_.reset();
        bufferedAiDone_ = false;
        prefetchReqId_ = startLookupAt(cursorX, cursorY);
    }

    void cancelPrefetch() {
        if (prefetchReqId_ == 0 && uiArmed_) return;
        logInfo("Prefetch cancelled before hold threshold");
        uint64_t cancelledReq = prefetchReqId_;
        ++currentReqId_;
        cancelActiveLookup();
        wordHighlight_.cancelUnarmed(cancelledReq);
        prefetchReqId_ = 0;
        prefetchMissed_ = false;
        prefetchCaptureFailed_ = false;
        uiArmed_ = false;
        bufferedOffline_.reset();
        bufferedAi_.reset();
        bufferedAiDone_ = false;
    }

    void onHoldTriggeredAt(int cursorX, int cursorY) {
        if (prefetchReqId_ != 0 && prefetchReqId_ == currentReqId_.load()) {
            const int dx = cursorX - prefetchCursorX_;
            const int dy = cursorY - prefetchCursorY_;
            const int distSq = dx * dx + dy * dy;

            bool prefetchStillValid = true;
            if (prefetchCaptureFailed_) {
                prefetchStillValid = false;
            } else if (prefetchMissed_ && distSq >= 9) {
                prefetchStillValid = false;
            } else if (bufferedOffline_) {
                if (distSq > 16 * 16 && !bufferedOffline_->ocrHit.wordRect.contains(cursorX, cursorY, 10, 10)) {
                    prefetchStillValid = false;
                }
            } else if (!prefetchMissed_ && distSq > 16 * 16) {
                prefetchStillValid = false;
            }

            if (prefetchStillValid) {
                uint64_t reqId = prefetchReqId_;
                prefetchReqId_ = 0;
                uiArmed_ = true;
                if (bufferedOffline_) {
                    logInfo("Hold threshold reached -> instant popup from prefetched result (0ms UI delay)");
                    auto off = std::move(bufferedOffline_);
                    auto ai = (bufferedAi_ && bufferedAi_->requestId == reqId) ? std::move(bufferedAi_) : nullptr;
                    if (ai && ai->hasCorrectedDict) {
                        off->entry = ai->correctedDict;
                        if (!ai->result.word.empty()) off->ocrHit.word = ai->result.word;
                        off->isVisionFallbackPending = false;
                        off->aiPending = false;
                        ai->hasCorrectedDict = false;
                    }
                    if (!(off->isVisionFallbackPending && !ai && bufferedAiDone_ && bufferedAiDoneHideIfBlank_)) {
                        presentOfflinePayload(*off);
                        if (ai) {
                            applyAiPayload(*ai);
                        } else if (bufferedAiDone_) {
                            popup_.finishAiPending(reqId, bufferedAiDoneHideIfBlank_);
                        }
                    }
                    bufferedAiDone_ = false;
                    bufferedAiDoneHideIfBlank_ = false;
                } else if (!prefetchMissed_) {
                    logInfo("Hold threshold reached -> awaiting in-flight prefetch result");
                }
                return;
            }
            logInfo("Hold threshold reached -> prefetch stale/missed after cursor move; restarting lookup at (" +
                    std::to_string(cursorX) + ", " + std::to_string(cursorY) + ")");
        }

        logInfo("Hover trigger at (" + std::to_string(cursorX) + ", " + std::to_string(cursorY) + ")");
        wordHighlight_.cancelUnarmed(0);
        prefetchReqId_ = 0;
        prefetchMissed_ = false;
        prefetchCaptureFailed_ = false;
        uiArmed_ = true;
        bufferedOffline_.reset();
        bufferedAi_.reset();
        bufferedAiDone_ = false;
        startLookupAt(cursorX, cursorY);
    }

    void presentOfflinePayload(const OfflinePayload& p) {
        if (p.isVisionFallbackPending) {
            wordHighlight_.hideImmediate();
            popup_.showVisionFallbackPending(p.requestId, p.capInfo, cfg_);
            return;
        }
        if (cfg_.highlightPickedWord && !p.ocrHit.wordRect.empty()) {
            if (!wordHighlight_.promoteOrAcknowledgeArmed(p.requestId)) {
                float fadeInMs = computeHighlightFadeInMs(cfg_.holdMs, 0.0f, false);
                wordHighlight_.showWord(
                    p.requestId,
                    p.ocrHit.wordRect,
                    p.capInfo.dpi,
                    p.capInfo.monitorRect,
                    p.wordBackdrop,
                    p.wordSignature,
                    p.wordAnchor,
                    fadeInMs,
                    true);
            }
        } else if (!cfg_.highlightPickedWord) {
            wordHighlight_.hideImmediate();
        }
        popup_.showOffline(p.requestId, p.entry, p.ocrHit, p.capInfo, cfg_, p.aiPending);
        if (cfg_.autoReadOnHover) {
            popup_.speakWord();
        }
    }

    void applyAiPayload(const AiPayload& p) {
        popup_.applyAiResult(p.requestId, p.result, p.hasCorrectedDict ? &p.correctedDict : nullptr);
        if (p.hasCorrectedDict && cfg_.autoReadOnHover) {
            popup_.speakWord();
        }
    }

    uint64_t startLookupAt(int cursorX, int cursorY) {
        uint64_t reqId = ++currentReqId_;
        auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
        {
            std::lock_guard<std::mutex> lock(cancelMu_);
            if (activeCancel_) activeCancel_->store(true, std::memory_order_release);
            activeCancel_ = cancelFlag;
        }
        {
            std::lock_guard<std::mutex> lock(lookupMu_);
            pendingLookup_ = LookupJob{ reqId, cursorX, cursorY, cfg_, std::move(cancelFlag) };
            hasPendingLookup_ = true;
        }
        lookupCv_.notify_one();
        return reqId;
    }

    void applyNewConfig(const AppConfig& newCfg) {
        bool dictsChanged = (newCfg.dictionaries != cfg_.dictionaries);
        bool aiChanged = (newCfg.ai != cfg_.ai);
        bool startupChanged = (newCfg.launchAtStartup != cfg_.launchAtStartup);
        cfg_ = newCfg;

        // Instant non-blocking updates on UI thread
        hotkeys_.updateConfig(cfg_);
        if (!cfg_.highlightPickedWord) {
            wordHighlight_.hideImmediate();
        }
        tts_.updateConfig(cfg_.ttsAccent, cfg_.ttsVoiceHint);
        tray_.updateTooltip(cfg_);
        mainWnd_.updateConfig(cfg_, totalLoadedEntries());

        // Offload config JSON disk save, startup registry sync & optional dictionary reload to background worker!
        AppConfig cfgToSave = cfg_;
        std::wstring cfgPath = configPath_;
        bool shouldSyncStartup = startupChanged && !isQaMode_;
        enqueueBgTask([cfgPath, cfgToSave, shouldSyncStartup](const std::atomic<bool>&) {
            saveConfig(cfgPath, cfgToSave);
            if (shouldSyncStartup) {
                std::string err;
                if (!syncStartupRegistration(cfgToSave.launchAtStartup, true, &err)) {
                    logWarn("Failed to update Windows startup registration: " + err);
                }
            }
        });
        if (dictsChanged) {
            enqueueBgDictLoad(cfg_.dictionaries);
        }
        if (aiChanged) {
            startManagedAiOrProbe();
        }
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        HoverDictApp* self = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = static_cast<HoverDictApp*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->ctrlHwnd_.store(hwnd, std::memory_order_release);
        } else {
            self = reinterpret_cast<HoverDictApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        return self ? self->handleMessage(msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
        if (wmTaskbarCreated_ != 0 && msg == wmTaskbarCreated_) {
            tray_.readdAfterExplorerRestart();
            tray_.updateTooltip(cfg_);
            return 0;
        }

        switch (msg) {
            case WM_DISPLAYCHANGE:
                logInfo("Display change detected (resolution/HDR/monitor); resetting capture & surfaces");
                capture_.invalidate();
                popup_.handleDisplayOrDpiChange();
                wordHighlight_.handleDisplayOrDpiChange();
                mainWnd_.handleDisplayOrThemeChange();
                return 0;

            case WM_SETTINGCHANGE:
                tray_.updateThemeIcon();
                mainWnd_.handleDisplayOrThemeChange();
                return 0;

            case WM_POWERBROADCAST:
                if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
                    logInfo("System resume detected; resetting DXGI capture, popup, and hooks");
                    capture_.invalidate();
                    popup_.handleDisplayOrDpiChange();
                    wordHighlight_.handleDisplayOrDpiChange();
                    hotkeys_.resetAndReinstall();
                }
                return TRUE;

            case WM_WTSSESSION_CHANGE:
                if (wParam == WTS_SESSION_UNLOCK || wParam == WTS_CONSOLE_CONNECT || wParam == WTS_REMOTE_CONNECT) {
                    logInfo("Session unlock/connect detected; resetting DXGI capture, popup, and hooks");
                    capture_.invalidate();
                    popup_.handleDisplayOrDpiChange();
                    wordHighlight_.handleDisplayOrDpiChange();
                    hotkeys_.resetAndReinstall();
                } else if (wParam == WTS_SESSION_LOCK) {
                    cancelActiveLookup();
                    popup_.hide();
                    wordHighlight_.hideImmediate();
                    hotkeys_.resetKeyState();
                }
                return 0;

            case WM_APP_SHOW_MAIN:
                mainWnd_.showAndFocus();
                return 0;

            case WM_APP_DEFERRED_BOOT:
                if (!shuttingDown_.load(std::memory_order_acquire)) {
                    startManagedAiOrProbe();
                }
                return 0;

            case WM_APP_DRAIN_UI:
                drainUiEvents();
                return 0;

            // Non-blocking messages posted from the dedicated high-priority HotkeyMonitor hook thread
            case WM_APP_HOOK_PREFETCH:
                beginPrefetchAt(static_cast<int>(static_cast<intptr_t>(wParam)),
                                static_cast<int>(static_cast<intptr_t>(lParam)));
                return 0;

            case WM_APP_HOOK_CANCEL_PREFETCH:
                cancelPrefetch();
                return 0;

            case WM_APP_HOOK_TRIGGER:
                onHoldTriggeredAt(static_cast<int>(static_cast<intptr_t>(wParam)),
                                  static_cast<int>(static_cast<intptr_t>(lParam)));
                return 0;

            case WM_APP_HOOK_DISMISS: {
                const auto reason = static_cast<DismissReason>(wParam);
                popup_.hide();
                wordHighlight_.onPopupDismissed(reason == DismissReason::Escape);
                // Only cancel an active lookup if it belongs to the dismissed/armed popup;
                // never kill a brand-new un-armed prefetch that just started elsewhere!
                if (uiArmed_ || prefetchReqId_ == 0) {
                    cancelActiveLookup();
                    prefetchReqId_ = 0;
                    prefetchMissed_ = false;
                    prefetchCaptureFailed_ = false;
                    bufferedOffline_.reset();
                    bufferedAi_.reset();
                    bufferedAiDone_ = false;
                }
                return 0;
            }

            case WM_APP_HOOK_WHEEL:
                popup_.handleWheelDelta(static_cast<int>(static_cast<intptr_t>(wParam)));
                return 0;

            case WM_APP_TRAY:
                if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
                    tray_.showContextMenu(cfg_);
                } else if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) {
                    mainWnd_.showAndFocus();
                }
                return 0;

            case WM_COMMAND: {
                switch (LOWORD(wParam)) {
                    case IDM_TRAY_OPEN_MAIN:
                        mainWnd_.showAndFocus();
                        break;
                    case IDM_TRAY_TOGGLE_ENABLED:
                        cfg_.enabled = !cfg_.enabled;
                        applyNewConfig(cfg_);
                        break;
                    case IDM_TRAY_TOGGLE_AUTOREAD:
                        cfg_.autoReadOnHover = !cfg_.autoReadOnHover;
                        applyNewConfig(cfg_);
                        break;
                    case IDM_TRAY_TEST_POPUP:
                        triggerPreviewCard();
                        break;
                    case IDM_TRAY_IMPORT_DICT: {
                        wchar_t buf[MAX_PATH * 2]{};
                        OPENFILENAMEW ofn{};
                        ofn.lStructSize = sizeof(ofn);
                        ofn.hwndOwner = mainWnd_.isVisible() ? mainWnd_.hwnd() : ctrlHwnd_.load(std::memory_order_acquire);
                        ofn.lpstrFilter = L"Dictionaries (*.hdict;*.ifo;*.mdx)\0*.hdict;*.ifo;*.mdx\0All Files (*.*)\0*.*\0";
                        ofn.lpstrFile = buf;
                        ofn.nMaxFile = static_cast<DWORD>(std::size(buf));
                        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
                        if (GetOpenFileNameW(&ofn)) {
                            AppConfig next = cfg_;
                            next.dictionaries.insert(next.dictionaries.begin(), wideToUtf8(buf));
                            applyNewConfig(next);
                        }
                        break;
                    }
                    case IDM_TRAY_SETUP_GUIDE:
                        openOnboarding();
                        break;
                    case IDM_TRAY_SETTINGS:
                        openSettings();
                        break;
                    case IDM_TRAY_OPEN_CONFIG:
                        ShellExecuteW(nullptr, L"open", configPath_.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                        break;
                    case IDM_TRAY_QUIT:
                        PostQuitMessage(0);
                        break;
                    default:
                        break;
                }
                return 0;
            }

            case WM_DESTROY:
                PostQuitMessage(0);
                return 0;

            default:
                break;
        }
        return DefWindowProcW(ctrlHwnd_.load(std::memory_order_acquire), msg, wParam, lParam);
    }

    HINSTANCE hInst_ = nullptr;
    std::atomic<HWND> ctrlHwnd_{ nullptr };
    UINT wmTaskbarCreated_ = 0;
    std::wstring configPath_;
    AppConfig cfg_;
    double initElapsedMs_ = 0.0;
    bool isQaMode_ = false;
    bool shutdownDone_ = false;

    ScreenCapture capture_;
    WinrtOcrEngine ocr_;
    DictManager dictMgr_;
    TtsEngine tts_;
    PopupWindow popup_;
    WordHighlightOverlay wordHighlight_;
    MainWindow mainWnd_;
    HotkeyMonitor hotkeys_;
    TrayIcon tray_;
    SettingsWindow settings_;
    OnboardingWindow onboarding_;
    LocalRuntimeManager localRuntime_;
    ModelManager modelMgr_;
    DictDownloader dictDownloader_;

    // Thread-safe RAII UI mailbox (zero raw `new` payload leaks!)
    std::mutex uiQueueMu_;
    std::deque<UiEvent> uiQueue_;

    // Persistent bounded worker threads (joined cleanly on shutdown)
    std::atomic<bool> shuttingDown_{ false };

    std::mutex lookupMu_;
    std::condition_variable lookupCv_;
    LookupJob pendingLookup_;
    bool hasPendingLookup_ = false;
    std::thread lookupWorker_;

    std::mutex mainAiMu_;
    std::condition_variable mainAiCv_;
    MainAiJob pendingMainAi_;
    bool hasPendingMainAi_ = false;
    std::thread mainAiWorker_;

    std::mutex bgMu_;
    std::condition_variable bgCv_;
    std::deque<std::function<void(const std::atomic<bool>&)>> bgTasks_;
    std::atomic<bool> bgStop_{ false };
    std::thread bgWorker_;

    std::mutex runtimeMu_;
    std::condition_variable runtimeCv_;
    std::function<void(const std::atomic<bool>&)> pendingRuntimeTask_;
    bool hasPendingRuntimeTask_ = false;
    std::thread runtimeWorker_;

    std::atomic<uint64_t> currentReqId_{ 0 };
    uint64_t prefetchReqId_ = 0;
    std::chrono::steady_clock::time_point prefetchStartTime_{};
    int prefetchCursorX_ = 0;
    int prefetchCursorY_ = 0;
    bool prefetchMissed_ = false;
    bool prefetchCaptureFailed_ = false;
    bool uiArmed_ = false;
    std::unique_ptr<OfflinePayload> bufferedOffline_;
    std::unique_ptr<AiPayload> bufferedAi_;
    bool bufferedAiDone_ = false;
    bool bufferedAiDoneHideIfBlank_ = false;

    std::atomic<bool> ttsSawStart_{ false };
    std::atomic<bool> ttsSawEnd_{ false };
    std::mutex cancelMu_;
    std::shared_ptr<std::atomic<bool>> activeCancel_;
    std::shared_ptr<std::atomic<bool>> mainCancel_;
};

} // namespace

} // namespace hoverdict

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR lpCmdLine, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    std::wstring cmdLine = lpCmdLine ? lpCmdLine : L"";
    hoverdict::LaunchOptions launchOpts;
    launchOpts.isQaMode = (cmdLine.find(L"--qa-test") != std::wstring::npos);
    launchOpts.forceOnboarding = (cmdLine.find(L"--onboarding") != std::wstring::npos);
    launchOpts.cliMinimized = (cmdLine.find(L"--minimized") != std::wstring::npos ||
                               cmdLine.find(L"--tray") != std::wstring::npos);
    launchOpts.cliShow = (cmdLine.find(L"--show") != std::wstring::npos);

    HANDLE mutex = nullptr;
    if (!launchOpts.isQaMode) {
        mutex = CreateMutexW(nullptr, TRUE, L"Local\\HoverDict_SingleInstance_v1");
        if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            if (!launchOpts.cliMinimized) {
                if (HWND existing = FindWindowW(hoverdict::kControllerClass, nullptr)) {
                    PostMessageW(existing, hoverdict::WM_APP_SHOW_MAIN, 0, 0);
                }
            }
            CloseHandle(mutex);
            return 0;
        }
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    int exitCode = 0;
    {
        hoverdict::HoverDictApp app;
        if (app.init(hInst, launchOpts)) {
            if (launchOpts.isQaMode) {
                std::wstring outDir = hoverdict::utf8ToWide(hoverdict::getExeDirUtf8()) + L"\\qa_out";
                size_t p = cmdLine.find(L"--qa-test");
                std::wstring rest = cmdLine.substr(p + 9);
                while (!rest.empty() && rest.front() == L' ') rest.erase(rest.begin());
                if (!rest.empty()) {
                    if (rest.front() == L'"') {
                        size_t q = rest.find(L'"', 1);
                        if (q != std::wstring::npos) outDir = rest.substr(1, q - 1);
                    } else {
                        outDir = rest;
                    }
                }
                exitCode = app.runQaSuite(outDir);
            } else {
                if (cmdLine.find(L"--preview") != std::wstring::npos) {
                    app.triggerPreviewCard();
                }
                exitCode = app.runMessageLoop();
            }
        } else {
            exitCode = 1;
        }
    }

    CoUninitialize();
    if (mutex) CloseHandle(mutex);
    return exitCode;
}
