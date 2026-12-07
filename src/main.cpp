#define PSAPI_VERSION 2

#include "common/config.h"
#include "common/log.h"
#include "common/types.h"
#include "common/utf8.h"

#include "ai/ai_client.h"
#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "audio/tts_engine.h"
#include "capture/screen_capture.h"
#include "dict/dict_manager.h"
#include "input/hotkey_monitor.h"
#include "ocr/winrt_ocr.h"
#include "ui/main_window.h"
#include "ui/popup_window.h"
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
    bool aiPending = false;
};

struct AiPayload {
    uint64_t requestId = 0;
    AiExplainResult result;
    bool hasCorrectedDict = false;
    DictEntry correctedDict;
};

bool isUniformSolidImage(const CapturedImage& img) {
    if (!img.valid()) return true;
    const uint8_t b0 = img.bgra[0];
    const uint8_t g0 = img.bgra[1];
    const uint8_t r0 = img.bgra[2];
    for (size_t i = 4; i + 3 < img.bgra.size(); i += 4) {
        if (img.bgra[i] != b0 || img.bgra[i + 1] != g0 || img.bgra[i + 2] != r0) {
            return false;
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

class HoverDictApp {
public:
    bool init(HINSTANCE hInst, bool showMainOnLaunch) {
        auto tInit0 = std::chrono::steady_clock::now();
        hInst_ = hInst;
        configPath_ = getDefaultConfigPath();
        wmTaskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");

        Logger::instance().init(utf8ToWide(getExeDirUtf8()) + L"\\hoverdict.log");
        logInfo("HoverDict starting...");

        if (!loadConfig(configPath_, cfg_)) {
            saveConfig(configPath_, cfg_);
        }

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = wndProc;
        wc.hInstance = hInst_;
        wc.lpszClassName = kControllerClass;
        RegisterClassExW(&wc);

        // Top-level invisible controller window (receives WM_DISPLAYCHANGE, WM_SETTINGCHANGE,
        // WM_POWERBROADCAST, WM_WTSSESSION_CHANGE, TaskbarCreated)
        ctrlHwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW, kControllerClass, L"HoverDictCtrl", WS_POPUP,
                                    0, 0, 0, 0, nullptr, nullptr, hInst_, this);
        if (!ctrlHwnd_) return false;
        WTSRegisterSessionNotification(ctrlHwnd_, NOTIFY_FOR_THIS_SESSION);

        if (!popup_.create(hInst_)) {
            logErr("Failed to create PopupWindow");
            return false;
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

        if (showMainOnLaunch) {
            // Show MainWindow and enter the message loop BEFORE launching llama-server so the
            // window paints cleanly and DWM settles before Vulkan allocates VRAM!
            updatePendingAiStatusLabel();
            mainWnd_.showAndFocus();
            PostMessageW(ctrlHwnd_.load(std::memory_order_acquire), WM_APP_DEFERRED_BOOT, 0, 0);
        } else {
            startManagedAiOrProbe();
        }

        initElapsedMs_ = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - tInit0).count();
        logInfo("HoverDict ready in " + std::to_string(static_cast<int>(initElapsedMs_)) +
                "ms. Hold " + formatShortcut(cfg_.shortcutVks) +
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
            mainWnd_.hide();
            pumpMessages(60);
            recordPhase("hide");

            watchStop.store(true, std::memory_order_release);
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
            bool jpgOk = ScreenCapture::encodeRoiWithCursorMarkerJpeg(
                liveImg, roiJpeg, 1088, 85, liveOcr.paragraphRect.empty() ? nullptr : &liveOcr.paragraphRect);
            DictEntry liveDict = dictMgr_.lookup(liveOcr.word);

            qaImg = liveImg;
            qaImg.bgra.clear();
            qaOcr = liveOcr;
            qaDict = liveDict;

            if (healthy && jpgOk) {
                AiExplainResult liveAi = AiClient::explainAndTranslate(cfg_, liveOcr, roiJpeg, nullptr);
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

            // Verify speculative background prefetch + instant cancellation
            beginPrefetchAt(targetX, targetY);
            pumpMessages(180);
            bool hiddenDuringPrefetch = !popup_.isVisible();
            auto tPop0 = std::chrono::steady_clock::now();
            onHoldTriggeredAt(targetX, targetY);
            double popMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tPop0).count();
            check("Speculative background prefetch (hidden before 200ms, instant at 200ms)",
                  hiddenDuringPrefetch && popup_.isVisible() && popMs < 35.0,
                  "popupShow=" + std::to_string(static_cast<int>(popMs)) + "ms");
            cancelActiveLookup();
            popup_.hide();

            // Verify ScreenCapture never serves a stale cached frame when desktop content changes
            {
                const wchar_t* updatedSample =
                    L"In modern cloud computing, high-speed fiber networks have become\r\n"
                    L"resilient across major cities. Engineers rely on low-latency\r\n"
                    L"protocols to deliver responsive interactive experiences.";
                SetWindowLongPtrW(sampleWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(updatedSample));
                InvalidateRect(sampleWnd, nullptr, TRUE);
                UpdateWindow(sampleWnd);
                pumpMessages(120);

                CapturedImage freshImg;
                bool freshCapOk = capture_.captureAroundCursor(targetX, targetY, freshImg);
                OcrHit freshOcr = freshCapOk
                    ? ocr_.recognizeAtCursor(freshImg, [this](const std::string& w) { return dictMgr_.lookup(w).found; })
                    : OcrHit{};
                check("Live ScreenCapture freshness (no stale cached frame after redraw)",
                      freshCapOk && freshOcr.found && toLowerAscii(freshOcr.word) == "resilient",
                      "word='" + freshOcr.word + "'");
                SetWindowLongPtrW(sampleWnd, GWLP_USERDATA, 0);
            }

            DestroyWindow(sampleWnd);
            pumpMessages(50);
        }

        // 3) Settings window (Light & Dark + Library + Advanced modal captures)
        {
            AppConfig lightSetCfg = cfg_;
            lightSetCfg.theme = "light";
            settings_.show(hInst_, ctrlHwnd_, lightSetCfg, &modelMgr_, [](const AppConfig&) {});
            pumpMessages(180);
            check("Settings window (Light, AI & Models) capture",
                  settings_.isOpen() && saveHwndToPng(settings_.hwnd(), outDir + L"\\qa_8_settings_light.png"));
            settings_.selectProviderForQa(1);
            pumpMessages(120);
            check("Settings window (Light, Pending Unsaved Provider) capture",
                  settings_.isOpen() && saveHwndToPng(settings_.hwnd(), outDir + L"\\qa_22_settings_pending_light.png"));
            settings_.selectProviderForQa(0);
            pumpMessages(60);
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
                for (int i = 0; i < popupN; ++i) {
                    const AppConfig& c = (i % 2 == 0) ? darkCfg : lightCfg;
                    popup_.showOffline(200 + i, qaDict, qaOcr, qaImg, c, true);
                    popup_.applyAiResult(200 + i, qaAi);
                    popup_.finishAnimationsNow();
                    popup_.hide();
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
                        if (uiArmed_) popup_.finishAiPending(ev.requestId);
                        else bufferedAiDone_ = true;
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

        OcrHit hit = ocr_.recognizeAtCursor(img, [this](const std::string& w) {
            return dictMgr_.lookup(w).found;
        });
        if (cancelFlag->load(std::memory_order_acquire)) return;

        const bool aiEnabled = (cfgSnap.ai.effectiveProvider() != AiProvider::Off);

        if (!hit.found) {
            bool uniform = isUniformSolidImage(img);
            logInfo("WinRT OCR found no word under cursor; trying Vision fallback=" +
                    std::string((aiEnabled && !uniform) ? "yes" : "no") +
                    (uniform ? " (uniform image)" : ""));
            bool visionDelivered = false;
            bool useVision = cfgSnap.ai.effectiveVisionEnabled();
            if (aiEnabled && useVision && !uniform) {
                std::vector<uint8_t> jpeg;
                if (ScreenCapture::encodeRoiWithCursorMarkerJpeg(img, jpeg, 960, 85, nullptr)) {
                    AiExplainResult aiRes = AiClient::explainAndTranslate(cfgSnap, hit, jpeg, cancelFlag.get());
                    std::string cleanWord = sanitizeAiWord(aiRes.word);
                    if (!cancelFlag->load(std::memory_order_acquire) && aiRes.ok && !cleanWord.empty()) {
                        aiRes.word = cleanWord;
                        hit.found = true;
                        hit.word = cleanWord;
                        hit.wordRect = { job.cursorX - 18, job.cursorY - 12, job.cursorX + 18, job.cursorY + 12 };
                        DictEntry entry = dictMgr_.lookup(cleanWord);
                        if (!entry.found) {
                            entry.headword = cleanWord;
                            entry.queriedWord = cleanWord;
                        }
                        auto off = std::make_unique<OfflinePayload>();
                        off->requestId = reqId;
                        off->entry = std::move(entry);
                        off->ocrHit = hit;
                        off->capInfo = img;
                        off->capInfo.bgra.clear();
                        off->aiPending = false;
                        UiEvent evOff;
                        evOff.kind = UiEvent::Kind::OfflineReady;
                        evOff.offline = std::move(off);
                        postUiEvent(std::move(evOff));

                        auto aip = std::make_unique<AiPayload>();
                        aip->requestId = reqId;
                        aip->result = std::move(aiRes);
                        UiEvent evAi;
                        evAi.kind = UiEvent::Kind::AiResult;
                        evAi.ai = std::move(aip);
                        postUiEvent(std::move(evAi));
                        visionDelivered = true;
                    }
                }
            }
            if (!visionDelivered && !cancelFlag->load(std::memory_order_acquire)) {
                UiEvent ev;
                ev.kind = UiEvent::Kind::LookupMissed;
                ev.requestId = reqId;
                ev.flag = false;
                postUiEvent(std::move(ev));
            }
            return;
        }

        logInfo("OCR hit '" + hit.word + "' in " + std::to_string(static_cast<int>(hit.elapsedMs)) + "ms");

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
                ScreenCapture::encodeRoiWithCursorMarkerJpeg(
                    img, jpeg, 1088, 85, hit.paragraphRect.empty() ? nullptr : &hit.paragraphRect);
            }

            AiExplainResult aiRes = AiClient::explainAndTranslate(cfgSnap, hit, jpeg, cancelFlag.get());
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
                    } else if (toLowerAscii(aiRes.word) != toLowerAscii(hit.word)) {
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

    void openSettings() {
        HWND owner = mainWnd_.isVisible() ? mainWnd_.hwnd() : ctrlHwnd_.load(std::memory_order_acquire);
        std::string curPrim = toLowerAscii(cfg_.ai.managedLlama.modelPath);
        std::string curTrans = toLowerAscii(cfg_.ai.managedLlama.translateModelPath);
        std::string curVisId = cfg_.ai.activeVisionModelId;
        std::string curTransId = cfg_.ai.activeTranslateModelId;
        settings_.show(
            hInst_, owner, cfg_, &modelMgr_,
            [this](const AppConfig& c) { applyNewConfig(c); },
            [this, curPrim, curTrans, curVisId, curTransId](const InstalledModel& m) {
                // Runs on SettingsWindow's background delete thread: stop managed llama-server(s)
                // before deleting model files so Windows releases file locks without blocking UI.
                std::string mpLow = toLowerAscii(m.modelPath);
                if (mpLow == curPrim || mpLow == curTrans ||
                    m.id == curVisId || m.id == curTransId) {
                    localRuntime_.stopManagedLlama();
                }
            });
    }

    void shutdown() {
        if (shutdownDone_) return;
        shutdownDone_ = true;

        hotkeys_.stop();
        modelMgr_.cancelDownload();
        localRuntime_.requestStop();
        stopWorkers();
        localRuntime_.stopManagedLlama();
        tts_.stop();
        settings_.close();
        settings_.waitForBackgroundTasks();
        mainWnd_.destroy();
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
        ++currentReqId_;
        cancelActiveLookup();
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
                        ai->hasCorrectedDict = false;
                    }
                    presentOfflinePayload(*off);
                    if (ai) {
                        applyAiPayload(*ai);
                    } else if (bufferedAiDone_) {
                        popup_.finishAiPending(reqId);
                    }
                    bufferedAiDone_ = false;
                } else if (!prefetchMissed_) {
                    logInfo("Hold threshold reached -> awaiting in-flight prefetch result");
                }
                return;
            }
            logInfo("Hold threshold reached -> prefetch stale/missed after cursor move; restarting lookup at (" +
                    std::to_string(cursorX) + ", " + std::to_string(cursorY) + ")");
        }

        logInfo("Hover trigger at (" + std::to_string(cursorX) + ", " + std::to_string(cursorY) + ")");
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
        cfg_ = newCfg;

        // Instant non-blocking updates on UI thread
        hotkeys_.updateConfig(cfg_);
        tts_.updateConfig(cfg_.ttsAccent, cfg_.ttsVoiceHint);
        tray_.updateTooltip(cfg_);
        mainWnd_.updateConfig(cfg_, totalLoadedEntries());

        // Offload config JSON disk save & optional dictionary reload to background worker!
        AppConfig cfgToSave = cfg_;
        std::wstring cfgPath = configPath_;
        enqueueBgTask([cfgPath, cfgToSave](const std::atomic<bool>&) {
            saveConfig(cfgPath, cfgToSave);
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
                mainWnd_.handleDisplayOrThemeChange();
                return 0;

            case WM_SETTINGCHANGE:
                mainWnd_.handleDisplayOrThemeChange();
                return 0;

            case WM_POWERBROADCAST:
                if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
                    logInfo("System resume detected; resetting DXGI capture, popup, and hooks");
                    capture_.invalidate();
                    popup_.handleDisplayOrDpiChange();
                    hotkeys_.resetAndReinstall();
                }
                return TRUE;

            case WM_WTSSESSION_CHANGE:
                if (wParam == WTS_SESSION_UNLOCK || wParam == WTS_CONSOLE_CONNECT || wParam == WTS_REMOTE_CONNECT) {
                    logInfo("Session unlock/connect detected; resetting DXGI capture, popup, and hooks");
                    capture_.invalidate();
                    popup_.handleDisplayOrDpiChange();
                    hotkeys_.resetAndReinstall();
                } else if (wParam == WTS_SESSION_LOCK) {
                    cancelActiveLookup();
                    popup_.hide();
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

            case WM_APP_HOOK_DISMISS:
                popup_.hide();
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
    bool shutdownDone_ = false;

    ScreenCapture capture_;
    WinrtOcrEngine ocr_;
    DictManager dictMgr_;
    TtsEngine tts_;
    PopupWindow popup_;
    MainWindow mainWnd_;
    HotkeyMonitor hotkeys_;
    TrayIcon tray_;
    SettingsWindow settings_;
    LocalRuntimeManager localRuntime_;
    ModelManager modelMgr_;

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
    int prefetchCursorX_ = 0;
    int prefetchCursorY_ = 0;
    bool prefetchMissed_ = false;
    bool prefetchCaptureFailed_ = false;
    bool uiArmed_ = false;
    std::unique_ptr<OfflinePayload> bufferedOffline_;
    std::unique_ptr<AiPayload> bufferedAi_;
    bool bufferedAiDone_ = false;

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
    bool isQaMode = (cmdLine.find(L"--qa-test") != std::wstring::npos);
    bool startMinimized = (cmdLine.find(L"--minimized") != std::wstring::npos ||
                           cmdLine.find(L"--tray") != std::wstring::npos);

    HANDLE mutex = nullptr;
    if (!isQaMode) {
        mutex = CreateMutexW(nullptr, TRUE, L"Local\\HoverDict_SingleInstance_v1");
        if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            if (HWND existing = FindWindowW(hoverdict::kControllerClass, nullptr)) {
                PostMessageW(existing, hoverdict::WM_APP_SHOW_MAIN, 0, 0);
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
        if (app.init(hInst, !isQaMode && !startMinimized)) {
            if (isQaMode) {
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
