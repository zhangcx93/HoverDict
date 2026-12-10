#include "app/app_services.h"
#include "audio/tts_engine.h"
#include "capture/win/screen_capture_win.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/i18n.h"
#include "common/log.h"
#include "common/startup.h"
#include "common/types.h"
#include "common/utf8.h"
#include "input/hotkey_monitor.h"
#include "ocr/win/winrt_ocr.h"
#include "qa/win/qa_runner.h"
#include "ui/theme_tokens.h"
#include "ui/win/d2d_widgets.h"
#include "ui/win/main_window.h"
#include "ui/win/onboarding_window.h"
#include "ui/win/popup_window.h"
#include "ui/win/region_selection_overlay.h"
#include "ui/win/settings_window.h"
#include "ui/win/tray_icon.h"
#include "ui/win/word_highlight_overlay.h"

#include <windows.h>
#include <commctrl.h>
#include <objbase.h>
#include <shellapi.h>
#include <wtsapi32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace hoverdict {

namespace {

constexpr wchar_t kControllerClass[] = L"HoverDict_ControllerWnd";
constexpr UINT WM_APP_DRAIN_UI             = WM_APP + 100;
constexpr UINT WM_APP_SHOW_MAIN            = WM_APP + 106;
constexpr UINT WM_APP_DEFERRED_BOOT        = WM_APP + 107;
constexpr UINT WM_APP_HOOK_PREFETCH        = WM_APP + 120;
constexpr UINT WM_APP_HOOK_CANCEL_PREFETCH = WM_APP + 121;
constexpr UINT WM_APP_HOOK_TRIGGER         = WM_APP + 122;
constexpr UINT WM_APP_HOOK_DISMISS         = WM_APP + 123;
constexpr UINT WM_APP_HOOK_WHEEL           = WM_APP + 124;
constexpr UINT WM_APP_HOOK_REGION_UPDATE   = WM_APP + 125;
constexpr UINT WM_APP_HOOK_REGION_COMMIT   = WM_APP + 126;
constexpr UINT WM_APP_HOOK_REGION_CANCEL   = WM_APP + 127;
constexpr UINT WM_APP_HOOK_SNIP_START      = WM_APP + 128;

static_assert(sizeof(WPARAM) == 8 && sizeof(LPARAM) == 8, "64-bit Windows required for packed RectI messages");

inline WPARAM packRectLeftTop(const RectI& r) {
    return (static_cast<WPARAM>(static_cast<uint32_t>(r.left)) << 32) |
            static_cast<WPARAM>(static_cast<uint32_t>(r.top));
}

inline LPARAM packRectRightBottom(const RectI& r) {
    return static_cast<LPARAM>((static_cast<uint64_t>(static_cast<uint32_t>(r.right)) << 32) |
                                static_cast<uint64_t>(static_cast<uint32_t>(r.bottom)));
}

inline RectI unpackHookRect(WPARAM wp, LPARAM lp) {
    const uint64_t w = static_cast<uint64_t>(wp);
    const uint64_t l = static_cast<uint64_t>(lp);
    return {
        static_cast<int32_t>(static_cast<uint32_t>(w >> 32)),
        static_cast<int32_t>(static_cast<uint32_t>(w & 0xFFFFFFFFULL)),
        static_cast<int32_t>(static_cast<uint32_t>(l >> 32)),
        static_cast<int32_t>(static_cast<uint32_t>(l & 0xFFFFFFFFULL))
    };
}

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
            std::vector<std::string> existingDicts;
            for (const auto& d : cfg_.dictionaries) {
                if (fileExistsW(resolvePathW(d))) existingDicts.push_back(d);
            }
            cfg_.dictionaries = std::move(existingDicts);
            saveConfig(configPath_, cfg_);
        }
        if (!isQaMode_ && autoBindInstalledLocalModelIfNeeded(cfg_, services_.modelMgr())) {
            saveConfig(configPath_, cfg_);
        }

        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = wndProc;
        wc.hInstance = hInst_;
        wc.lpszClassName = kControllerClass;
        applyAppIconToWndClass(wc, hInst_);
        RegisterClassExW(&wc);

        ctrlHwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW, kControllerClass, L"HoverDictCtrl", WS_POPUP,
                                    0, 0, 0, 0, nullptr, nullptr, hInst_, this);
        if (!ctrlHwnd_) return false;
        if (wc.hIcon)   SendMessageW(ctrlHwnd_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(wc.hIcon));
        if (wc.hIconSm) SendMessageW(ctrlHwnd_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(wc.hIconSm));
        WTSRegisterSessionNotification(ctrlHwnd_, NOTIFY_FOR_THIS_SESSION);

        if (!popup_.create(hInst_)) { logErr("Failed to create PopupWindow"); return false; }
        if (!wordHighlight_.create(hInst_, &capture_)) {
            logWarn("Failed to create WordHighlightOverlay; continuing without word highlight");
        }
        if (!regionOverlay_.create(hInst_)) {
            logWarn("Failed to create RegionSelectionOverlay; continuing without region overlay");
        }
        regionOverlay_.setSnipCommitCallback([this](const RectI& r) { triggerParagraphRegion(r); });
        popup_.setSpeakCallback([this](const std::string& t) { return tts_.speakAsync(t); });
        popup_.setStopSpeakCallback([this]() { tts_.cancelPlayback(); });
        popup_.setLookupCallback([this](const std::string& w) { return services_.dictMgr().lookup(w); });
        popup_.setStateCallback([this](bool vis, const RectI& card, const RectI& word,
                                       bool isNewShow, bool pinned, bool requireEnterBeforeAutoLeave) {
            hotkeys_.updatePopupState(vis, card, word, isNewShow, pinned, requireEnterBeforeAutoLeave);
            historyUiGate_.setPopupVisible(vis);
            if (!vis) flushPendingHistoryUiIfReady();
        });
        wordHighlight_.setHiddenCallback([this]() {
            flushPendingHistoryUiIfReady();
        });

        services_.setHistoryEnabled(cfg_.historyEnabled);
        if (!isQaMode_) {
            services_.initHistoryPath(LookupHistoryStore::defaultFilePathUtf8(), cfg_.historyEnabled);
        }

        MainWindow::Callbacks mcbs;
        mcbs.onOfflineLookup = [this](const std::string& w) { return services_.dictMgr().lookup(w); };
        mcbs.onAiQuery = [this](uint64_t reqId, const std::string& q) { services_.enqueueMainAiQuery(reqId, q, cfg_); };
        mcbs.onSpeak = [this](const std::string& t) { return tts_.speakAsync(t); };
        mcbs.onStopSpeak = [this]() { tts_.cancelPlayback(); };
        mcbs.onOpenSettings = [this]() { openSettings(); };
        mcbs.onOpenOnboarding = [this]() { openOnboarding(); };
        mcbs.onToggleHoverEnabled = [this]() { cfg_.enabled = !cfg_.enabled; applyNewConfig(cfg_); };
        mcbs.onPreviewPopup = [this]() { triggerPreviewCard(); };
        mcbs.onStartSnip = [this]() { startRegionSnipMode(); };
        mcbs.onRecordManualSearch = [this](uint64_t reqId, const std::string& q, bool isSent, const DictEntry* dict) {
            return services_.recordManualSearch(reqId, q, isSent, dict, cfg_.targetLanguage);
        };
        mcbs.onBindManualAiToItem = [this](uint64_t reqId, uint64_t itemId) {
            services_.bindManualAiToItem(reqId, itemId);
        };
        mcbs.onDeleteHistory = [this](uint64_t id) { services_.deleteHistoryItem(id); };
        mcbs.onClearHistory = [this]() { services_.clearHistory(); };
        if (!mainWnd_.create(hInst_, cfg_, 0, &services_.history(), std::move(mcbs))) { logErr("Failed to create MainWindow"); return false; }

        shuttingDown_.store(false, std::memory_order_release);
        services_.attachOrchestrator(
            &capture_, &ocr_, &popup_, &wordHighlight_, &cfg_,
            [this](UiEvent ev) { postUiEvent(std::move(ev)); },
            [this](uint64_t id, bool scrollToStart) { notifyMainHistoryUpdated(id, scrollToStart); });
        services_.startWorkers();

        tts_.updateConfig(cfg_.ttsAccent, cfg_.ttsVoiceHint);
        tts_.start([this](uint64_t gen, bool speaking) {
            UiEvent ev;
            ev.kind = UiEvent::Kind::TtsState;
            ev.requestId = gen;
            ev.flag = speaking;
            postUiEvent(std::move(ev));
        });

        tray_.create(ctrlHwnd_);
        tray_.updateTooltip(cfg_);

        auto postHookEventToCtrl = [this](const HookEvent& ev) {
            HWND target = ctrlHwnd_.load(std::memory_order_acquire);
            if (!target) return;
            switch (ev.kind) {
                case HookEventKind::Prefetch:
                    PostMessageW(target, WM_APP_HOOK_PREFETCH,
                                 static_cast<WPARAM>(static_cast<intptr_t>(ev.point.x)),
                                 static_cast<LPARAM>(static_cast<intptr_t>(ev.point.y)));
                    break;
                case HookEventKind::CancelPrefetch:
                    PostMessageW(target, WM_APP_HOOK_CANCEL_PREFETCH, 0, 0);
                    break;
                case HookEventKind::Trigger:
                    PostMessageW(target, WM_APP_HOOK_TRIGGER,
                                 static_cast<WPARAM>(static_cast<intptr_t>(ev.point.x)),
                                 static_cast<LPARAM>(static_cast<intptr_t>(ev.point.y)));
                    break;
                case HookEventKind::Dismiss:
                    PostMessageW(target, WM_APP_HOOK_DISMISS, static_cast<WPARAM>(ev.dismissReason), 0);
                    break;
                case HookEventKind::Wheel:
                    PostMessageW(target, WM_APP_HOOK_WHEEL, static_cast<WPARAM>(static_cast<intptr_t>(ev.wheelDelta)), 0);
                    break;
                case HookEventKind::RegionUpdate:
                    PostMessageW(target, WM_APP_HOOK_REGION_UPDATE, packRectLeftTop(ev.rect), packRectRightBottom(ev.rect));
                    break;
                case HookEventKind::RegionCommit:
                    PostMessageW(target, WM_APP_HOOK_REGION_COMMIT, packRectLeftTop(ev.rect), packRectRightBottom(ev.rect));
                    break;
                case HookEventKind::RegionCancel:
                    PostMessageW(target, WM_APP_HOOK_REGION_CANCEL, 0, 0);
                    break;
                case HookEventKind::SnipStart:
                    PostMessageW(target, WM_APP_HOOK_SNIP_START, 0, 0);
                    break;
            }
        };
        if (!hotkeys_.start(std::move(postHookEventToCtrl), cfg_)) { logErr("Global hook installation failed"); return false; }

        services_.enqueueBgDictLoad(cfg_.dictionaries, false, cfg_.ttsAccent);
        if (!isQaMode_) {
            bool launchAtStartup = cfg_.launchAtStartup;
            services_.bgWorker().submit([launchAtStartup](const std::atomic<bool>&) {
                std::string err;
                if (!syncStartupRegistration(launchAtStartup, false, &err)) {
                    logWarn("Failed to sync Windows startup registration: " + err);
                }
            });
        }

        const bool startMinimized = resolveStartMinimized(
            cfg_.startMinimized, opts.cliMinimized, opts.cliShow, opts.forceOnboarding);
        const bool showMainOnLaunch = !isQaMode_ && !startMinimized;

        auto st = formatLocalizedAiStatus(cfg_);
        mainWnd_.setAiServerStatus(st.text, st.ready);
        if (showMainOnLaunch) {
            if (!cfg_.onboardingCompleted || opts.forceOnboarding) openOnboarding();
            else mainWnd_.showAndFocus();
            PostMessageW(ctrlHwnd_.load(std::memory_order_acquire), WM_APP_DEFERRED_BOOT, 0, 0);
        } else {
            startManagedAiOrProbe();
        }

        initElapsedMs_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tInit0).count();
        logInfo("HoverDict ready in " + std::to_string(static_cast<int>(initElapsedMs_)) + "ms" +
                ((!isQaMode_ && startMinimized) ? " (minimized to tray)" : "") +
                ". Hold " + formatShortcut(cfg_.shortcutVks) + " for " + std::to_string(cfg_.holdMs) + "ms over any word.");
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
        services_.triggerPreviewCard();
    }

    int runQa(const std::wstring& outDir) {
        QaAppContext ctx{
            hInst_, ctrlHwnd_.load(std::memory_order_acquire), cfg_, initElapsedMs_,
            capture_, ocr_, services_.cjkGlyphMatcher(), services_.dictMgr(), popup_, wordHighlight_, mainWnd_, hotkeys_,
            settings_, onboarding_, services_.localRuntime(), services_.modelMgr(), services_.dictDownloader(), services_.lookup(),
            [this]() { return services_.totalLoadedEntries(); },
            [this]() { triggerPreviewCard(); },
            [this]() { shutdown(); }
        };
        return runQaSuite(ctx, outDir);
    }

private:
    void postUiEvent(UiEvent ev) {
        if (shuttingDown_.load(std::memory_order_acquire)) return;
        {
            std::lock_guard<std::mutex> lock(uiQueueMu_);
            uiQueue_.push_back(std::move(ev));
        }
        if (HWND h = ctrlHwnd_.load(std::memory_order_acquire)) PostMessageW(h, WM_APP_DRAIN_UI, 0, 0);
    }

    void drainUiEvents() {
        std::deque<UiEvent> batch;
        {
            std::lock_guard<std::mutex> lock(uiQueueMu_);
            batch.swap(uiQueue_);
        }
        AppServices::UiDispatchCallbacks cbs;
        cbs.onMainAiResult = [this](uint64_t reqId, const AiExplainResult& res) {
            mainWnd_.applyAiResult(reqId, res);
        };
        cbs.onAiStatus = [this](const std::string& text, bool ready) {
            mainWnd_.setAiServerStatus(text, ready);
        };
        cbs.onDictsLoaded = [this](size_t count, bool /*hasSysDict*/) {
            mainWnd_.updateConfig(cfg_, count);
        };
        cbs.onTtsState = [this](uint64_t gen, bool speaking) {
            popup_.setSpeaking(gen, speaking);
            mainWnd_.setSpeaking(gen, speaking);
        };
        for (auto& ev : batch) {
            services_.dispatchUiEvent(std::move(ev), cfg_, cbs);
        }
    }

    void handleHookEvent(const HookEvent& ev) {
        AppServices::HookDispatchCallbacks cbs;
        cbs.onWheel = [this](int delta) { popup_.handleWheelDelta(delta); };
        cbs.onRegionUpdate = [this](const RectI& rect, bool isDark) {
            if (regionOverlay_.isSnipActive()) regionOverlay_.hideImmediate();
            regionOverlay_.updateDragRect(rect, isDark);
        };
        cbs.onRegionCommit = [this](const RectI& rect) { triggerParagraphRegion(rect); };
        cbs.onRegionCancel = [this]() { regionOverlay_.hideImmediate(); };
        cbs.onSnipStart = [this]() { startRegionSnipMode(); };
        services_.dispatchHookEvent(ev, cfg_, cbs);
    }

    void startManagedAiOrProbe(bool isAutoRecovery = false) {
        services_.startManagedAiOrProbe(cfg_, isAutoRecovery,
            [this](const std::string& text, bool ready) {
                mainWnd_.setAiServerStatus(text, ready);
            });
    }

    void openOnboarding() {
        onboarding_.show(hInst_, cfg_, &services_.dictDownloader(), &services_.modelMgr(),
                         [this](const AppConfig& updatedCfg, bool openSettingsAfter) {
                             applyNewConfig(updatedCfg);
                             mainWnd_.showAndFocus();
                             if (openSettingsAfter) openSettings();
                         });
    }

    void openSettings() {
        HWND owner = mainWnd_.isVisible() ? mainWnd_.hwnd() : ctrlHwnd_.load(std::memory_order_acquire);
        auto activeModels = std::make_shared<ActiveModelsGuard>();
        activeModels->update(cfg_);
        settings_.show(
            hInst_, owner, cfg_, &services_.modelMgr(),
            [this, activeModels](const AppConfig& c) { applyNewConfig(c); activeModels->update(c); },
            [this, activeModels](const InstalledModel& m) {
                if (activeModels->matches(m)) services_.localRuntime().stopManagedLlama();
            },
            &services_.dictDownloader(),
            [this]() { openOnboarding(); });
    }

    void shutdown() {
        if (shutdownDone_) return;
        shutdownDone_ = true;
        shuttingDown_.store(true, std::memory_order_release);

        hotkeys_.stop();
        services_.shutdownCore(!isQaMode_);
        tts_.stop();
        onboarding_.close();
        settings_.close();
        settings_.waitForBackgroundTasks();
        mainWnd_.destroy();
        regionOverlay_.destroy();
        wordHighlight_.destroy();
        popup_.destroy();
        tray_.destroy();

        if (HWND h = ctrlHwnd_.exchange(nullptr, std::memory_order_acq_rel)) {
            WTSUnRegisterSessionNotification(h);
            DestroyWindow(h);
        }
        {
            std::lock_guard<std::mutex> lock(uiQueueMu_);
            uiQueue_.clear();
        }
        Logger::instance().shutdown();
    }

    void notifyMainHistoryUpdated(uint64_t id, bool scrollRailToStart) {
        if (shutdownDone_ || !cfg_.historyEnabled) return;
        if (historyUiGate_.requestUpdate(id, scrollRailToStart, mainWnd_.isVisible(),
                                         mainWnd_.isHistoryRailVisible(), wordHighlight_.isVisible())) {
            mainWnd_.onHistoryUpdated(id, scrollRailToStart);
        }
    }

    void flushPendingHistoryUiIfReady() {
        if (shutdownDone_ || !cfg_.historyEnabled) return;
        uint64_t id = 0;
        bool scrollStart = false;
        if (historyUiGate_.takePendingIfReady(mainWnd_.isVisible(), mainWnd_.isHistoryRailVisible(),
                                              wordHighlight_.isVisible(), id, scrollStart)) {
            mainWnd_.onHistoryUpdated(id, scrollStart);
        }
    }

    void applyNewConfig(const AppConfig& newCfg) {
        const bool dictsChanged = (newCfg.dictionaries != cfg_.dictionaries) ||
                                  (newCfg.ttsAccent != cfg_.ttsAccent);
        const bool aiChanged = (newCfg.ai != cfg_.ai);
        const bool langChanged = (newCfg.uiLanguage != cfg_.uiLanguage);
        const bool startupChanged = (newCfg.launchAtStartup != cfg_.launchAtStartup);
        const bool historyChanged = (newCfg.historyEnabled != cfg_.historyEnabled);
        cfg_ = newCfg;
        if (historyChanged) services_.setHistoryEnabled(cfg_.historyEnabled);

        hotkeys_.updateConfig(cfg_);
        if (!cfg_.highlightPickedWord) wordHighlight_.hideImmediate();
        tts_.updateConfig(cfg_.ttsAccent, cfg_.ttsVoiceHint);
        tray_.updateTooltip(cfg_);
        if (langChanged || aiChanged) {
            auto st = formatLocalizedAiStatus(cfg_);
            mainWnd_.setAiServerStatus(st.text, st.ready);
        }
        mainWnd_.updateConfig(cfg_, services_.totalLoadedEntries());

        AppConfig cfgToSave = cfg_;
        std::wstring cfgPath = configPath_;
        bool shouldSyncStartup = startupChanged && !isQaMode_;
        services_.bgWorker().submit([cfgPath, cfgToSave, shouldSyncStartup](const std::atomic<bool>&) {
            saveConfig(cfgPath, cfgToSave);
            if (shouldSyncStartup) {
                std::string err;
                if (!syncStartupRegistration(cfgToSave.launchAtStartup, true, &err)) {
                    logWarn("Failed to update Windows startup registration: " + err);
                }
            }
        });
        if (dictsChanged) services_.enqueueBgDictLoad(cfg_.dictionaries, false, cfg_.ttsAccent);
        if (aiChanged) startManagedAiOrProbe();
    }

    void resetDisplayAndHooks(const char* reason) {
        logInfo(reason);
        capture_.invalidate();
        popup_.handleDisplayOrDpiChange();
        wordHighlight_.handleDisplayOrDpiChange();
        regionOverlay_.handleDisplayOrDpiChange();
        hotkeys_.resetAndReinstall();
        services_.tryRecoverUnexpectedLlamaDeath(cfg_, [this](const std::string& text, bool ready) {
            mainWnd_.setAiServerStatus(text, ready);
        });
    }

    void triggerParagraphRegion(const RectI& regionRect) {
        regionOverlay_.hideImmediate();
        services_.lookup().startParagraphTranslate(regionRect);
    }

    void startRegionSnipMode() {
        services_.lookup().cancelActive();
        popup_.hide();
        wordHighlight_.hideImmediate();
        regionOverlay_.startSnipMode(resolveUiLanguage(cfg_.uiLanguage), ui::resolveDarkTheme(cfg_.theme));
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        HoverDictApp* self = nullptr;
        if (msg == WM_NCCREATE) {
            self = static_cast<HoverDictApp*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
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
                regionOverlay_.handleDisplayOrDpiChange();
                mainWnd_.handleDisplayOrThemeChange();
                return 0;

            case WM_SETTINGCHANGE:
                tray_.updateThemeIcon();
                mainWnd_.handleDisplayOrThemeChange();
                return 0;

            case WM_POWERBROADCAST:
                if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
                    resetDisplayAndHooks("System resume detected; resetting DXGI capture, popup, and hooks");
                }
                return TRUE;

            case WM_WTSSESSION_CHANGE:
                if (wParam == WTS_SESSION_UNLOCK || wParam == WTS_CONSOLE_CONNECT || wParam == WTS_REMOTE_CONNECT) {
                    resetDisplayAndHooks("Session unlock/connect detected; resetting DXGI capture, popup, and hooks");
                } else if (wParam == WTS_SESSION_LOCK) {
                    services_.lookup().cancelActive();
                    popup_.hide();
                    wordHighlight_.hideImmediate();
                    regionOverlay_.hideImmediate();
                    hotkeys_.resetKeyState();
                }
                return 0;

            case WM_APP_SHOW_MAIN:
                mainWnd_.showAndFocus();
                services_.tryRecoverUnexpectedLlamaDeath(cfg_, [this](const std::string& text, bool ready) {
                    mainWnd_.setAiServerStatus(text, ready);
                });
                return 0;
            case WM_APP_DEFERRED_BOOT: if (!shuttingDown_.load(std::memory_order_acquire)) startManagedAiOrProbe(); return 0;
            case WM_APP_DRAIN_UI:      drainUiEvents(); return 0;

            case WM_APP_HOOK_PREFETCH: {
                HookEvent ev{};
                ev.kind = HookEventKind::Prefetch;
                ev.point = { static_cast<int>(static_cast<intptr_t>(wParam)),
                             static_cast<int>(static_cast<intptr_t>(lParam)) };
                handleHookEvent(ev);
                return 0;
            }
            case WM_APP_HOOK_CANCEL_PREFETCH: {
                HookEvent ev{};
                ev.kind = HookEventKind::CancelPrefetch;
                handleHookEvent(ev);
                return 0;
            }
            case WM_APP_HOOK_TRIGGER: {
                HookEvent ev{};
                ev.kind = HookEventKind::Trigger;
                ev.point = { static_cast<int>(static_cast<intptr_t>(wParam)),
                             static_cast<int>(static_cast<intptr_t>(lParam)) };
                handleHookEvent(ev);
                return 0;
            }
            case WM_APP_HOOK_DISMISS: {
                HookEvent ev{};
                ev.kind = HookEventKind::Dismiss;
                ev.dismissReason = static_cast<DismissReason>(wParam);
                handleHookEvent(ev);
                return 0;
            }
            case WM_APP_HOOK_WHEEL: {
                HookEvent ev{};
                ev.kind = HookEventKind::Wheel;
                ev.wheelDelta = static_cast<int>(static_cast<intptr_t>(wParam));
                handleHookEvent(ev);
                return 0;
            }
            case WM_APP_HOOK_REGION_UPDATE: {
                HookEvent ev{};
                ev.kind = HookEventKind::RegionUpdate;
                ev.rect = unpackHookRect(wParam, lParam);
                handleHookEvent(ev);
                return 0;
            }
            case WM_APP_HOOK_REGION_CANCEL: {
                HookEvent ev{};
                ev.kind = HookEventKind::RegionCancel;
                handleHookEvent(ev);
                return 0;
            }
            case WM_APP_HOOK_REGION_COMMIT: {
                HookEvent ev{};
                ev.kind = HookEventKind::RegionCommit;
                ev.rect = unpackHookRect(wParam, lParam);
                handleHookEvent(ev);
                return 0;
            }
            case WM_APP_HOOK_SNIP_START: {
                HookEvent ev{};
                ev.kind = HookEventKind::SnipStart;
                handleHookEvent(ev);
                return 0;
            }

            case WM_APP_TRAY:
                if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) tray_.showContextMenu(cfg_);
                else if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) mainWnd_.showAndFocus();
                return 0;

            case WM_COMMAND:
                switch (LOWORD(wParam)) {
                    case IDM_TRAY_OPEN_MAIN:       mainWnd_.showAndFocus(); break;
                    case IDM_TRAY_TOGGLE_ENABLED:  cfg_.enabled = !cfg_.enabled; applyNewConfig(cfg_); break;
                    case IDM_TRAY_TOGGLE_AUTOREAD: cfg_.autoReadOnHover = !cfg_.autoReadOnHover; applyNewConfig(cfg_); break;
                    case IDM_TRAY_TRANSLATE_REGION: startRegionSnipMode(); break;
                    case IDM_TRAY_TEST_POPUP:      triggerPreviewCard(); break;
                    case IDM_TRAY_IMPORT_DICT: {
                        HWND owner = mainWnd_.isVisible() ? mainWnd_.hwnd() : ctrlHwnd_.load(std::memory_order_acquire);
                        std::string p = ui::browseForFile(
                            owner, L"Dictionaries (*.hdict;*.ifo;*.mdx)\0*.hdict;*.ifo;*.mdx\0All Files (*.*)\0*.*\0",
                            trW(resolveUiLanguage(cfg_.uiLanguage), StrId::BrowseTitleDict).c_str());
                        if (!p.empty()) {
                            std::string stored = toStoredPathUtf8(utf8ToWide(p));
                            std::replace(stored.begin(), stored.end(), '\\', '/');
                            std::string low = toLowerAscii(stored);
                            AppConfig next = cfg_;
                            next.dictionaries.erase(
                                std::remove_if(next.dictionaries.begin(), next.dictionaries.end(), [&](const std::string& d) {
                                    std::string dn = toLowerAscii(d);
                                    std::replace(dn.begin(), dn.end(), '\\', '/');
                                    return dn == low;
                                }),
                                next.dictionaries.end());
                            next.dictionaries.insert(next.dictionaries.begin(), std::move(stored));
                            applyNewConfig(next);
                        }
                        break;
                    }
                    case IDM_TRAY_SETUP_GUIDE: openOnboarding(); break;
                    case IDM_TRAY_SETTINGS:    openSettings(); break;
                    case IDM_TRAY_OPEN_CONFIG: ShellExecuteW(nullptr, L"open", configPath_.c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
                    case IDM_TRAY_QUIT:        PostQuitMessage(0); break;
                    default: break;
                }
                return 0;

            case WM_DESTROY: PostQuitMessage(0); return 0;
            default: break;
        }
        return DefWindowProcW(ctrlHwnd_.load(std::memory_order_acquire), msg, wParam, lParam);
    }

    HINSTANCE hInst_ = nullptr;
    std::atomic<HWND> ctrlHwnd_{ nullptr };
    UINT wmTaskbarCreated_ = 0;
    std::wstring configPath_;
    AppConfig cfg_;
    HistoryUiSyncGate historyUiGate_;
    double initElapsedMs_ = 0.0;
    bool isQaMode_ = false;
    bool shutdownDone_ = false;

    ScreenCapture capture_;
    WinrtOcrEngine ocr_;
    TtsEngine tts_;
    PopupWindow popup_;
    WordHighlightOverlay wordHighlight_;
    RegionSelectionOverlay regionOverlay_;
    MainWindow mainWnd_;
    HotkeyMonitor hotkeys_;
    TrayIcon tray_;
    SettingsWindow settings_;
    OnboardingWindow onboarding_;
    AppServices services_;

    std::mutex uiQueueMu_;
    std::deque<UiEvent> uiQueue_;
    std::atomic<bool> shuttingDown_{ false };
};

} // namespace

} // namespace hoverdict

namespace {

bool runQaOnHiddenDesktop(const std::wstring& origCmdLine, int& outExitCode) {
    wchar_t exePath[MAX_PATH * 2]{};
    DWORD n = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
    if (n == 0 || n >= std::size(exePath)) return false;

    std::wstring deskName = L"HoverDict_QA_" + std::to_wstring(GetCurrentProcessId());
    HDESK hDesk = CreateDesktopW(deskName.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!hDesk) return false;

    std::wstring fullDesk = L"winsta0\\" + deskName;
    std::wstring childCmd = L"\"" + std::wstring(exePath) + L"\" --qa-desktop-child " + origCmdLine;

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.lpDesktop = fullDesk.data();
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(exePath, childCmd.data(), nullptr, nullptr, FALSE,
                             0, nullptr, nullptr, &si, &pi);
    if (!ok) {
        CloseDesktop(hDesk);
        return false;
    }

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseDesktop(hDesk);
    outExitCode = static_cast<int>(code);
    return true;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR lpCmdLine, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    std::wstring cmdLine = lpCmdLine ? lpCmdLine : L"";
    hoverdict::LaunchOptions launchOpts;
    launchOpts.isQaMode = (cmdLine.find(L"--qa-test") != std::wstring::npos);
    const bool isQaDesktopChild = (cmdLine.find(L"--qa-desktop-child") != std::wstring::npos);
    const bool isQaVisible = (cmdLine.find(L"--qa-visible") != std::wstring::npos);
    if (launchOpts.isQaMode && !isQaDesktopChild && !isQaVisible) {
        int bgExit = 0;
        if (runQaOnHiddenDesktop(cmdLine, bgExit)) return bgExit;
    }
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
                        size_t sp = rest.find_first_of(L" \t");
                        std::wstring tok = (sp != std::wstring::npos) ? rest.substr(0, sp) : rest;
                        if (!tok.empty() && tok.rfind(L"--", 0) != 0) outDir = tok;
                    }
                }
                exitCode = app.runQa(outDir);
            } else {
                if (cmdLine.find(L"--preview") != std::wstring::npos) app.triggerPreviewCard();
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
