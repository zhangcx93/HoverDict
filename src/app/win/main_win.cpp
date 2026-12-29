#include "ai/http_client.h"
#include "app/app_services.h"
#include "audio/tts_engine.h"
#include "caption/caption_orchestrator.h"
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
#include "platform/platform.h"
#include "platform/process.h"
#include "qa/win/qa_runner.h"
#include "ui/theme_tokens.h"
#include "ui/win/caption_window.h"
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
constexpr UINT WM_APP_DRAIN_HOOKS          = WM_APP + 101;
constexpr UINT WM_APP_SHOW_MAIN            = WM_APP + 106;
constexpr UINT WM_APP_DEFERRED_BOOT        = WM_APP + 107;
constexpr UINT_PTR kTimerIdleUnload        = 1;

class HoverDictApp {
public:
    bool init(HINSTANCE hInst, const LaunchOptions& opts) {
        auto tInit0 = std::chrono::steady_clock::now();
        hInst_ = hInst;
        isQaMode_ = opts.isQaMode;
        configPath_ = getDefaultConfigPath();
        wmTaskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");

        Logger::instance().init(utf8ToWide(platform::getUserDataDirUtf8()) + L"\\hoverdict.log");
        logInfo("HoverDict starting...");

        if (!loadConfig(configPath_, cfg_)) {
            applyFreshInstallLanguageDefaults(cfg_);
            applyFreshInstallTouchpadDefaults(cfg_, platform::detectTouchpadCapabilities());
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
        {
            CaptionWindow::Callbacks ccbs;
            ccbs.onCloseRequested = [this]() { stopLiveCaption(); };
            ccbs.onTogglePause = [this](bool paused) { services_.caption().setPaused(paused, cfg_); };
            ccbs.onClearTranscript = [this]() { services_.caption().clearTranscript(); };
            ccbs.onRetryError = [this]() { services_.caption().retryAfterError(cfg_); };
            ccbs.onOpenAiSettings = [this]() { openSettings(2); };
            ccbs.onDismissError = [this]() { services_.caption().dismissError(); };
            ccbs.onChangeSource = [this](AudioCaptureSource src) {
                cfg_.captionSource = audioCaptureSourceToString(src);
                services_.caption().setSource(src, cfg_);
                persistConfigAsync();
            };
            ccbs.onChangeDisplayMode = [this](CaptionDisplayMode mode) {
                cfg_.captionDisplayMode = captionDisplayModeToString(mode);
                services_.caption().setDisplayMode(mode, cfg_);
                persistConfigAsync();
            };
            ccbs.onToggleTransparent = [this](bool transparent) {
                cfg_.captionTransparent = transparent;
                if (services_.caption().isActive()) services_.caption().updateConfig(cfg_);
                persistConfigAsync();
            };
            ccbs.onToggleAlwaysOnTop = [this](bool alwaysOnTop) {
                cfg_.captionAlwaysOnTop = alwaysOnTop;
                persistConfigAsync();
            };
            ccbs.onChangeFontSize = [this](int fontPt) {
                cfg_.captionFontSize = fontPt;
                persistConfigAsync();
            };
            ccbs.onGeometryChanged = [this](int xPx, int yPx, int wDip, int hDip) {
                cfg_.captionPosX = xPx;
                cfg_.captionPosY = yPx;
                cfg_.captionWidth = wDip;
                cfg_.captionHeight = hDip;
                if (services_.caption().isActive()) services_.caption().updateConfig(cfg_);
                persistConfigAsync();
            };
            ccbs.queryLiveMeter = [this]() { return services_.caption().currentMeterLevel(); };
            ccbs.onEnsureOverlaysAbove = [this](HWND) { ensureOverlaysAboveCaption(); };
            if (!captionWnd_.create(hInst_, std::move(ccbs))) {
                logWarn("Failed to create CaptionWindow; continuing without Live Caption overlay");
            }
        }
        regionOverlay_.setSnipCommitCallback([this](const RectI& r) { triggerParagraphRegion(r); });
        regionOverlay_.setSnipHiddenCallback([this]() { hotkeys_.setSnipActive(false); });
        popup_.setSpeakCallback([this](const std::string& t, const std::string& lang) { return tts_.speakAsync(t, lang); });
        popup_.setStopSpeakCallback([this]() { tts_.cancelPlayback(); });
        popup_.setLookupCallback([this](const std::string& w) { return services_.dictMgr().lookup(w); });
        popup_.setContainsCallback([this](const std::string& w) { return services_.dictMgr().containsWord(w); });
        popup_.setStateCallback([this](bool vis, const RectI& card, const RectI& word,
                                       bool isNewShow, bool pinned, bool requireEnterBeforeAutoLeave,
                                       bool ttsHoldAutoLeave) {
            hotkeys_.updatePopupState(vis, card, word, isNewShow, pinned,
                                      requireEnterBeforeAutoLeave, ttsHoldAutoLeave);
            historyUiGate_.setPopupVisible(vis);
            if (vis && isNewShow && captionWnd_.isVisible()) ensureOverlaysAboveCaption();
            if (!vis) {
                services_.lookup().notifyPopupHidden();
                flushPendingHistoryUiIfReady();
            }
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
        mcbs.onSpeak = [this](const std::string& t, const std::string& lang) { return tts_.speakAsync(t, lang); };
        mcbs.onStopSpeak = [this]() { tts_.cancelPlayback(); };
        mcbs.onOpenSettings = [this]() { openSettings(); };
        mcbs.onOpenOnboarding = [this]() { openOnboarding(); };
        mcbs.onEnableAdminMode = [this]() {
            AppConfig next = cfg_;
            next.runAsAdmin = true;
            applyNewConfig(next);
        };
        mcbs.onToggleHoverEnabled = [this]() { cfg_.enabled = !cfg_.enabled; applyNewConfig(cfg_); };
        mcbs.onStartSnip = [this]() { startRegionSnipMode(); };
        mcbs.onToggleLiveCaption = [this]() { toggleLiveCaption(); };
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
            [this](uint64_t id, bool scrollToStart) { notifyMainHistoryUpdated(id, scrollToStart); },
            [this](int cx, int cy, OcrHit& outHit) {
                return captionWnd_.tryResolveWordAtScreenPoint(
                    cx, cy,
                    [this](const std::string& w) { return services_.dictMgr().containsWord(w); },
                    outHit,
                    /*checkWindowOcclusion=*/true);
            },
            [this](bool frozen) { captionWnd_.setHoverLookupFreeze(frozen); });
        services_.startWorkers();

        syncTtsFromConfig();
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
            if (shuttingDown_.load(std::memory_order_acquire)) return;
            bool shouldPost = false;
            {
                std::lock_guard<std::mutex> lock(hookQueueMu_);
                if (ev.kind == HookEventKind::RegionUpdate &&
                    !hookQueue_.empty() && hookQueue_.back().kind == HookEventKind::RegionUpdate) {
                    hookQueue_.back() = ev;
                } else {
                    shouldPost = hookQueue_.empty();
                    hookQueue_.push_back(ev);
                }
            }
            if (shouldPost) {
                if (HWND h = ctrlHwnd_.load(std::memory_order_acquire)) PostMessageW(h, WM_APP_DRAIN_HOOKS, 0, 0);
            }
        };
        if (!hotkeys_.start(std::move(postHookEventToCtrl), cfg_)) { logErr("Global hook installation failed"); return false; }

        services_.enqueueBgDictLoad(cfg_.dictionaries, false, cfg_.ttsAccent, cfg_.dictMatchMode == "first");
        if (!isQaMode_) {
            const bool launchAtStartup = cfg_.launchAtStartup;
            const bool runAsAdmin = cfg_.runAsAdmin;
            services_.bgWorker().submit([launchAtStartup, runAsAdmin](const std::atomic<bool>&) {
                for (int i = 0; i < 6; ++i) {
                    if (platform::cleanupSelfUpdateArtifacts()) break;
                    platform::sleepMs(200);
                }
                std::string err;
                if (!syncStartupRegistration(launchAtStartup, false, &err, runAsAdmin)) {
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
            if (!isQaMode_ && cfg_.autoCheckUpdates) {
                services_.updateMgr().checkForUpdatesAsync(/*silentIfOffline=*/true);
            }
        }

        syncIdleUnloadTimer();

        initElapsedMs_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tInit0).count();
        logInfo("HoverDict ready in " + std::to_string(static_cast<int>(initElapsedMs_)) + "ms" +
                ((!isQaMode_ && startMinimized) ? " (minimized to tray)" : "") +
                ". Hold " + formatShortcut(cfg_.shortcutVks) + " for " + std::to_string(cfg_.holdMs) + "ms over any word.");
        return true;
    }

    int runMessageLoop() {
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            // Win32 GetMessageW prioritizes posted messages (QS_POSTMESSAGE: VSync ticks,
            // background caption snapshots, hook drains) ahead of hardware input (QS_INPUT:
            // mouse/keyboard). Drain pending user input before dispatching any WM_APP posted
            // message so continuous streaming or heavy frames can never starve UI interactivity.
            if (msg.message >= WM_APP && msg.message <= 0xBFFF) {
                MSG inMsg{};
                for (int drained = 0; drained < 16 &&
                     PeekMessageW(&inMsg, nullptr, 0, 0, PM_REMOVE | PM_QS_INPUT); ++drained) {
                    if (inMsg.message == WM_QUIT) {
                        PostQuitMessage(static_cast<int>(inMsg.wParam));
                        break;
                    }
                    TranslateMessage(&inMsg);
                    DispatchMessageW(&inMsg);
                }
                if (msg.hwnd && !IsWindow(msg.hwnd)) continue;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        shutdown();
        return static_cast<int>(msg.wParam);
    }

    int runQa(const std::wstring& outDir) {
        QaAppContext ctx{
            hInst_, ctrlHwnd_.load(std::memory_order_acquire), cfg_, initElapsedMs_,
            capture_, ocr_, services_.cjkGlyphMatcher(), services_.dictMgr(), popup_, wordHighlight_, regionOverlay_, mainWnd_, hotkeys_,
            settings_, onboarding_, services_.localRuntime(), services_.modelMgr(), services_.dictDownloader(), services_.lookup(),
            services_.caption(), captionWnd_,
            [this]() { return services_.totalLoadedEntries(); },
            [this]() { shutdown(); }
        };
        return runQaSuite(ctx, outDir);
    }

private:
    void postUiEvent(UiEvent ev) {
        if (shuttingDown_.load(std::memory_order_acquire)) return;
        bool needPost = false;
        {
            std::lock_guard<std::mutex> lock(uiQueueMu_);
            needPost = uiQueue_.empty();
            if (ev.kind == UiEvent::Kind::CaptionUpdated &&
                !uiQueue_.empty() &&
                uiQueue_.back().kind == UiEvent::Kind::CaptionUpdated) {
                // Coalesce adjacent CaptionUpdated wakeups in place
            } else {
                uiQueue_.push_back(std::move(ev));
            }
        }
        if (needPost) {
            if (HWND h = ctrlHwnd_.load(std::memory_order_acquire)) PostMessageW(h, WM_APP_DRAIN_UI, 0, 0);
        }
    }

    void drainUiEvents() {
        std::deque<UiEvent> batch;
        {
            std::lock_guard<std::mutex> lock(uiQueueMu_);
            batch.swap(uiQueue_);
        }
        AppServices::UiDispatchCallbacks cbs;
        cbs.onMainAiResult = [this](uint64_t reqId, const AiExplainResult& res,
                                    const DictEntry* correctedDict, uint64_t resolvedHistId) {
            mainWnd_.applyAiResult(reqId, res, correctedDict, resolvedHistId);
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
        auto applyCaptionSnap = [this]() {
            if (captionWnd_.isVisible()) {
                captionWnd_.applySnapshot(services_.caption().snapshot());
            }
        };
        bool sawCaptionUpdate = false;
        for (auto& ev : batch) {
            if (ev.kind == UiEvent::Kind::CaptionUpdated) {
                sawCaptionUpdate = true;
                continue;
            }
            services_.dispatchUiEvent(std::move(ev), cfg_, cbs);
        }
        if (sawCaptionUpdate) {
            cbs.onCaptionUpdated = applyCaptionSnap;
            UiEvent capEv;
            capEv.kind = UiEvent::Kind::CaptionUpdated;
            services_.dispatchUiEvent(std::move(capEv), cfg_, cbs);
        }
        syncIdleUnloadTimer();
    }

    void drainHookEvents() {
        std::deque<HookEvent> batch;
        {
            std::lock_guard<std::mutex> lock(hookQueueMu_);
            batch.swap(hookQueue_);
        }
        AppServices::HookDispatchCallbacks cbs;
        cbs.onWheel = [this](int delta) { popup_.handleWheelDelta(delta); };
        cbs.onRegionUpdate = [this](const RectI& rect, bool isDark) {
            if (regionOverlay_.isSnipActive()) {
                hotkeys_.setSnipActive(false);
                regionOverlay_.hideImmediate();
            }
            regionOverlay_.updateDragRect(rect, isDark);
        };
        cbs.onRegionCommit = [this](const RectI& rect) { triggerParagraphRegion(rect); };
        cbs.onRegionCancel = [this]() {
            hotkeys_.setSnipActive(false);
            regionOverlay_.hideImmediate();
        };
        cbs.onSnipStart = [this]() { startRegionSnipMode(); };
        cbs.onCaptionToggle = [this]() { toggleLiveCaption(); };
        for (const auto& ev : batch) {
            services_.dispatchHookEvent(ev, cfg_, cbs);
        }
        syncIdleUnloadTimer();
    }

    void syncIdleUnloadTimer() {
        if (isQaMode_ || shuttingDown_.load(std::memory_order_acquire)) return;
        HWND h = ctrlHwnd_.load(std::memory_order_acquire);
        if (!h) return;
        UINT wantMs = 0;
        if (capture_.hasActiveDuplicator()) {
            wantMs = 10000;
        } else if (services_.hasLoadedLocalRuntimes() || tts_.isLocalRuntimeRunning()) {
            wantMs = 60000;
        }
        if (wantMs == activeIdleTimerIntervalMs_) return;
        activeIdleTimerIntervalMs_ = wantMs;
        if (wantMs == 0) KillTimer(h, kTimerIdleUnload);
        else SetTimer(h, kTimerIdleUnload, wantMs, nullptr);
    }

    void startManagedAiOrProbe(bool isAutoRecovery = false) {
        services_.startManagedAiOrProbe(cfg_, isAutoRecovery,
            [this](const std::string& text, bool ready) {
                mainWnd_.setAiServerStatus(text, ready);
            });
        syncIdleUnloadTimer();
    }

    void openOnboarding() {
        onboarding_.show(hInst_, cfg_, &services_.dictDownloader(), &services_.modelMgr(),
                         [this](const AppConfig& updatedCfg, bool openSettingsAfter) {
                             applyNewConfig(updatedCfg);
                             mainWnd_.showAndFocus();
                             if (openSettingsAfter) openSettings(2);
                         });
    }

    void openSettings(int initialTab = -1, bool triggerUpdateCheck = false) {
        HWND owner = mainWnd_.isVisible() ? mainWnd_.hwnd() : ctrlHwnd_.load(std::memory_order_acquire);
        auto activeModels = std::make_shared<ActiveModelsGuard>();
        activeModels->update(cfg_);
        settings_.show(
            hInst_, owner, cfg_, &services_.modelMgr(),
            [this, activeModels](const AppConfig& c) { applyNewConfig(c); activeModels->update(c); },
            [this, activeModels](const InstalledModel& m) {
                if (activeModels->matches(m)) {
                    tts_.unloadLocalRuntimeBlocking();
                    services_.caption().shutdownBlocking();
                    services_.localRuntime().stopManagedLlama();
                }
            },
            &services_.dictDownloader(),
            [this]() { openOnboarding(); },
            &services_.updateMgr(),
            [this]() {
                std::string err;
                if (!services_.updateMgr().launchStagedUpdateInstaller(err)) {
                    logErr("Failed to launch staged updater: " + err);
                    return;
                }
                PostQuitMessage(0);
            },
            initialTab);
        if (triggerUpdateCheck && !services_.updateMgr().isBusy()) {
            services_.updateMgr().checkForUpdatesAsync(/*silentIfOffline=*/false);
        }
    }

    void shutdown() {
        if (shutdownDone_) return;
        shutdownDone_ = true;
        shuttingDown_.store(true, std::memory_order_release);

        hotkeys_.stop();
        onboarding_.close();
        settings_.close();
        settings_.waitForBackgroundTasks();
        services_.shutdownCore(!isQaMode_);
        tts_.stop();
        mainWnd_.destroy();
        captionWnd_.destroy();
        regionOverlay_.destroy();
        wordHighlight_.destroy();
        popup_.destroy();
        tray_.destroy();

        if (HWND h = ctrlHwnd_.exchange(nullptr, std::memory_order_acq_rel)) {
            activeIdleTimerIntervalMs_ = 0;
            KillTimer(h, kTimerIdleUnload);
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

    void syncTtsFromConfig() {
        tts_.updateConfig(cfg_.ttsAccent, cfg_.ttsVoiceHint);
        tts_.updateCloudConfig(TtsCloudConfig::fromAppConfig(cfg_));
        const uint64_t gen = ttsCfgGen_.fetch_add(1, std::memory_order_acq_rel) + 1;
        const AiProvider prov = cfg_.ai.effectiveProvider();
        const bool allowLocalTts = (prov == AiProvider::BuiltinLocal) ||
                                   (prov == AiProvider::ExternalLocal &&
                                    toLowerAscii(trimAscii(cfg_.ai.externalTtsMode)) == "builtin");
        if (!allowLocalTts || trimAscii(cfg_.ai.activeTtsModelId).empty()) {
            tts_.updateLocalConfig(TtsLocalConfig{});
            return;
        }
        AppConfig cfgSnap = cfg_;
        services_.bgWorker().submit([this, cfgSnap, gen](const std::atomic<bool>& stop) {
            if (stop.load(std::memory_order_acquire) ||
                gen != ttsCfgGen_.load(std::memory_order_acquire)) {
                return;
            }
            TtsLocalConfig localCfg = TtsLocalConfig::fromAppConfig(cfgSnap, services_.modelMgr());
            if (!stop.load(std::memory_order_acquire) &&
                gen == ttsCfgGen_.load(std::memory_order_acquire)) {
                tts_.updateLocalConfig(localCfg);
            }
        });
    }

    void applyNewConfig(const AppConfig& newCfg) {
        const bool dictsChanged = (newCfg.dictionaries != cfg_.dictionaries) ||
                                  (newCfg.ttsAccent != cfg_.ttsAccent);
        const bool aiChanged = (newCfg.ai != cfg_.ai);
        const bool langChanged = (newCfg.uiLanguage != cfg_.uiLanguage);
        const bool captionBackendChanged = aiChanged || langChanged ||
                                           (newCfg.captionUseLiveTranslate != cfg_.captionUseLiveTranslate) ||
                                           (newCfg.targetLanguage != cfg_.targetLanguage) ||
                                           (newCfg.sourceLanguages != cfg_.sourceLanguages) ||
                                           (newCfg.captionSource != cfg_.captionSource) ||
                                           (newCfg.captionDisplayMode != cfg_.captionDisplayMode) ||
                                           (newCfg.captionTransparent != cfg_.captionTransparent) ||
                                           (newCfg.captionPosX != cfg_.captionPosX) ||
                                           (newCfg.captionPosY != cfg_.captionPosY) ||
                                           (newCfg.captionWidth != cfg_.captionWidth) ||
                                           (newCfg.captionHeight != cfg_.captionHeight);
        const bool startupChanged = (newCfg.launchAtStartup != cfg_.launchAtStartup);
        const bool adminChanged = (newCfg.runAsAdmin != cfg_.runAsAdmin);
        const bool historyChanged = (newCfg.historyEnabled != cfg_.historyEnabled);

        if (!isQaMode_ && newCfg.runAsAdmin && !cfg_.runAsAdmin &&
            !platform::win32::isCurrentProcessElevated() &&
            !platform::win32::hasCurrentProcessUiAccess()) {
            saveConfig(configPath_, newCfg);
            const std::wstring relaunchArgs = mainWnd_.isVisible()
                ? L"--elevated-relaunch --show"
                : L"--elevated-relaunch --tray";
            if (platform::tryRelaunchCurrentProcessElevated(relaunchArgs)) {
                cfg_ = newCfg;
                PostQuitMessage(0);
                return;
            }
            AppConfig reverted = newCfg;
            reverted.runAsAdmin = false;
            saveConfig(configPath_, reverted);
            applyNewConfig(reverted);
            return;
        }

        cfg_ = newCfg;
        if (historyChanged) services_.setHistoryEnabled(cfg_.historyEnabled);

        hotkeys_.updateConfig(cfg_);
        if (!cfg_.highlightPickedWord) wordHighlight_.hideImmediate();
        syncTtsFromConfig();
        tray_.updateTooltip(cfg_, captionWnd_.isVisible());
        captionWnd_.applyConfig(cfg_);
        if (captionBackendChanged && services_.caption().isActive()) services_.caption().updateConfig(cfg_);
        if (langChanged || aiChanged) {
            auto st = aiChanged ? formatLocalizedAiStatus(cfg_) : services_.formatCurrentAiStatus(cfg_);
            mainWnd_.setAiServerStatus(st.text, st.ready);
        }
        mainWnd_.updateConfig(cfg_, services_.totalLoadedEntries());

        if (!isQaMode_) services_.saveConfigAsync(configPath_, cfg_);
        if ((startupChanged || adminChanged) && !isQaMode_) {
            const bool launchAtStartup = cfg_.launchAtStartup;
            const bool runAsAdmin = cfg_.runAsAdmin;
            services_.bgWorker().submit([launchAtStartup, runAsAdmin](const std::atomic<bool>&) {
                std::string err;
                if (!syncStartupRegistration(launchAtStartup, true, &err, runAsAdmin)) {
                    logWarn("Failed to update Windows startup registration: " + err);
                }
            });
        }
        services_.dictMgr().setFirstMatchOnly(cfg_.dictMatchMode == "first");
        if (dictsChanged) services_.enqueueBgDictLoad(cfg_.dictionaries, false, cfg_.ttsAccent, cfg_.dictMatchMode == "first");
        if (aiChanged) startManagedAiOrProbe();
        syncIdleUnloadTimer();
    }

    void resetDisplayAndHooks(const char* reason) {
        logInfo(reason);
        capture_.invalidate();
        popup_.handleDisplayOrDpiChange();
        wordHighlight_.handleDisplayOrDpiChange();
        regionOverlay_.handleDisplayOrDpiChange();
        captionWnd_.handleDisplayOrDpiChange();
        hotkeys_.resetAndReinstall();
        services_.tryRecoverUnexpectedLlamaDeath(cfg_, [this](const std::string& text, bool ready) {
            mainWnd_.setAiServerStatus(text, ready);
        });
        syncIdleUnloadTimer();
    }

    void triggerParagraphRegion(const RectI& regionRect) {
        hotkeys_.setSnipActive(false);
        regionOverlay_.hideImmediate();
        services_.lookup().startParagraphTranslate(regionRect);
        syncIdleUnloadTimer();
    }

    void startRegionSnipMode() {
        services_.lookup().cancelActive();
        popup_.hide();
        wordHighlight_.hideImmediate();
        regionOverlay_.startSnipMode(resolveUiLanguage(cfg_.uiLanguage), ui::resolveDarkTheme(cfg_.theme));
        hotkeys_.setSnipActive(regionOverlay_.isSnipActive());
    }

    void persistConfigAsync() {
        if (isQaMode_) return;
        services_.saveConfigAsync(configPath_, cfg_);
    }

    void ensureOverlaysAboveCaption() {
        if (wordHighlight_.isVisible() && wordHighlight_.hwnd()) {
            SetWindowPos(wordHighlight_.hwnd(), HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
        }
        if (popup_.isVisible() && popup_.hwnd()) {
            SetWindowPos(popup_.hwnd(), HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
        }
    }

    void syncLiveCaptionIndicators() {
        const bool active = captionWnd_.isVisible();
        mainWnd_.setLiveCaptionActive(active);
        tray_.updateTooltip(cfg_, active);
    }

    void startLiveCaption() {
        if (captionWnd_.isVisible()) {
            if (captionWnd_.isMinimized()) captionWnd_.restore();
            return;
        }
        services_.caption().start(cfg_);
        captionWnd_.show(cfg_, services_.caption().snapshot());
        syncLiveCaptionIndicators();
        syncIdleUnloadTimer();
    }

    void stopLiveCaption() {
        if (!captionWnd_.isVisible() && !services_.caption().isActive()) return;
        captionWnd_.hide();
        services_.caption().stopAsync();
        syncLiveCaptionIndicators();
        syncIdleUnloadTimer();
    }

    void toggleLiveCaption() {
        if (captionWnd_.isVisible()) {
            if (captionWnd_.isMinimized()) captionWnd_.restore();
            else stopLiveCaption();
        } else {
            startLiveCaption();
        }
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
            tray_.updateTooltip(cfg_, captionWnd_.isVisible());
            return 0;
        }

        switch (msg) {
            case WM_DISPLAYCHANGE:
                logInfo("Display change detected (resolution/HDR/monitor); resetting capture & surfaces");
                capture_.invalidate();
                popup_.handleDisplayOrDpiChange();
                wordHighlight_.handleDisplayOrDpiChange();
                regionOverlay_.handleDisplayOrDpiChange();
                captionWnd_.handleDisplayOrDpiChange();
                mainWnd_.handleDisplayOrThemeChange();
                syncIdleUnloadTimer();
                return 0;

            case WM_SETTINGCHANGE:
                tray_.updateThemeIcon();
                mainWnd_.handleDisplayOrThemeChange();
                return 0;

            case WM_POWERBROADCAST:
                if (wParam == PBT_APMSUSPEND) {
                    if (services_.caption().isActive() && !services_.caption().isPaused()) {
                        services_.caption().setPaused(true, cfg_);
                        if (captionWnd_.isVisible()) captionWnd_.applySnapshot(services_.caption().snapshot());
                    }
                    services_.lookup().cancelActive();
                    services_.cancelMainAi();
                    mainWnd_.cancelPendingAiLoading();
                    popup_.hide();
                    wordHighlight_.hideImmediate();
                    hotkeys_.setSnipActive(false);
                    regionOverlay_.hideImmediate();
                    hotkeys_.resetKeyState();
                    tts_.unloadLocalRuntimeAsync();
                    services_.suspendManagedLlamaForStandby(cfg_, [this](const std::string& text, bool ready) {
                        mainWnd_.setAiServerStatus(text, ready);
                    });
                    httpResetConnectionPool();
                    syncIdleUnloadTimer();
                } else if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
                    resetDisplayAndHooks("System resume detected; resetting DXGI capture, popup, and hooks");
                }
                return TRUE;

            case WM_TIMER:
                if (wParam == kTimerIdleUnload && !shuttingDown_.load(std::memory_order_acquire)) {
                    services_.checkIdleManagedLlamaUnload(cfg_, [this](const std::string& text, bool ready) {
                        mainWnd_.setAiServerStatus(text, ready);
                    });
                    tts_.checkLocalIdleUnload(platform::monotonicMs());
                    if (!wordHighlight_.isVisible()) {
                        capture_.releaseIdleDuplicator(8000ULL);
                    }
                    syncIdleUnloadTimer();
                }
                return 0;

            case WM_WTSSESSION_CHANGE:
                if (wParam == WTS_SESSION_UNLOCK || wParam == WTS_CONSOLE_CONNECT || wParam == WTS_REMOTE_CONNECT) {
                    resetDisplayAndHooks("Session unlock/connect detected; resetting DXGI capture, popup, and hooks");
                } else if (wParam == WTS_SESSION_LOCK) {
                    if (services_.caption().isActive() && !services_.caption().isPaused()) {
                        services_.caption().setPaused(true, cfg_);
                        if (captionWnd_.isVisible()) captionWnd_.applySnapshot(services_.caption().snapshot());
                    }
                    services_.lookup().cancelActive();
                    services_.cancelMainAi();
                    mainWnd_.cancelPendingAiLoading();
                    popup_.hide();
                    wordHighlight_.hideImmediate();
                    hotkeys_.setSnipActive(false);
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
            case WM_APP_DEFERRED_BOOT:
                if (!shuttingDown_.load(std::memory_order_acquire)) {
                    startManagedAiOrProbe();
                    if (!isQaMode_ && cfg_.autoCheckUpdates) {
                        services_.updateMgr().checkForUpdatesAsync(/*silentIfOffline=*/true);
                    }
                }
                return 0;
            case WM_APP_DRAIN_UI:      drainUiEvents(); return 0;
            case WM_APP_DRAIN_HOOKS:   drainHookEvents(); return 0;

            case WM_APP_TRAY:
                if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) tray_.showContextMenu(cfg_, captionWnd_.isVisible());
                else if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) mainWnd_.showAndFocus();
                return 0;

            case WM_COMMAND:
                switch (LOWORD(wParam)) {
                    case IDM_TRAY_OPEN_MAIN:        mainWnd_.showAndFocus(); break;
                    case IDM_TRAY_TOGGLE_ENABLED:   cfg_.enabled = !cfg_.enabled; applyNewConfig(cfg_); break;
                    case IDM_TRAY_TOGGLE_AUTOREAD:  cfg_.autoReadOnHover = !cfg_.autoReadOnHover; applyNewConfig(cfg_); break;
                    case IDM_TRAY_TOGGLE_ADMIN: {
                        AppConfig next = cfg_;
                        next.runAsAdmin = !cfg_.runAsAdmin;
                        applyNewConfig(next);
                        break;
                    }
                    case IDM_TRAY_LIVE_CAPTION:
                        if (captionWnd_.isVisible()) stopLiveCaption();
                        else startLiveCaption();
                        break;
                    case IDM_TRAY_TRANSLATE_REGION: startRegionSnipMode(); break;
                    case IDM_TRAY_IMPORT_DICT: {
                        HWND owner = mainWnd_.isVisible() ? mainWnd_.hwnd() : ctrlHwnd_.load(std::memory_order_acquire);
                        std::string p = ui::browseForDictionaryFile(owner, resolveUiLanguage(cfg_.uiLanguage));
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
                    case IDM_TRAY_SETUP_GUIDE:   openOnboarding(); break;
                    case IDM_TRAY_SETTINGS:      openSettings(); break;
                    case IDM_TRAY_CHECK_UPDATES: openSettings(4, true); break;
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
    UINT activeIdleTimerIntervalMs_ = 0;
    bool isQaMode_ = false;
    bool shutdownDone_ = false;

    ScreenCapture capture_;
    WinrtOcrEngine ocr_;
    TtsEngine tts_;
    PopupWindow popup_;
    WordHighlightOverlay wordHighlight_;
    RegionSelectionOverlay regionOverlay_;
    CaptionWindow captionWnd_;
    MainWindow mainWnd_;
    HotkeyMonitor hotkeys_;
    TrayIcon tray_;
    SettingsWindow settings_;
    OnboardingWindow onboarding_;
    AppServices services_;

    std::mutex uiQueueMu_;
    std::deque<UiEvent> uiQueue_;
    std::mutex hookQueueMu_;
    std::deque<HookEvent> hookQueue_;
    std::atomic<bool> shuttingDown_{ false };
    std::atomic<uint64_t> ttsCfgGen_{ 0 };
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
    int selfUpdateExit = 0;
    if (hoverdict::platform::tryRunSelfUpdateHelperIfRequested(selfUpdateExit)) {
        return selfUpdateExit;
    }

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
    const bool isElevatedRelaunch = (cmdLine.find(L"--elevated-relaunch") != std::wstring::npos);
    const bool noAutoElevate = launchOpts.isQaMode || isElevatedRelaunch ||
                               (cmdLine.find(L"--no-elevate") != std::wstring::npos);

    if (!noAutoElevate &&
        !hoverdict::platform::win32::isCurrentProcessElevated() &&
        !hoverdict::platform::win32::hasCurrentProcessUiAccess()) {
        hoverdict::AppConfig bootCfg;
        if (hoverdict::loadConfig(hoverdict::getDefaultConfigPath(), bootCfg) && bootCfg.runAsAdmin) {
            std::wstring extra = L"--elevated-relaunch";
            if (!cmdLine.empty()) extra += L" " + cmdLine;
            if (hoverdict::platform::tryRelaunchCurrentProcessElevated(extra)) {
                return 0;
            }
        }
    }

    HANDLE mutex = nullptr;
    if (!launchOpts.isQaMode) {
        mutex = CreateMutexW(nullptr, FALSE, L"Local\\HoverDict_SingleInstance_v1");
        if (mutex) {
            const DWORD waitRes = WaitForSingleObject(mutex, isElevatedRelaunch ? 4000 : 0);
            if (waitRes != WAIT_OBJECT_0 && waitRes != WAIT_ABANDONED) {
                if (!launchOpts.cliMinimized) {
                    if (HWND existing = FindWindowW(hoverdict::kControllerClass, nullptr)) {
                        PostMessageW(existing, hoverdict::WM_APP_SHOW_MAIN, 0, 0);
                    }
                }
                CloseHandle(mutex);
                return 0;
            }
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
                exitCode = app.runMessageLoop();
            }
        } else {
            exitCode = 1;
        }
    }

    CoUninitialize();
    if (mutex) {
        ReleaseMutex(mutex);
        CloseHandle(mutex);
    }
    return exitCode;
}
