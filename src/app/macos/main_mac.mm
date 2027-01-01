#include "ai/ai_client.h"
#include "ai/http_client.h"
#include "app/app_services.h"
#include "audio/tts_engine.h"
#include "caption/caption_orchestrator.h"
#include "capture/macos/screen_capture_mac.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/i18n.h"
#include "common/key_codes.h"
#include "common/log.h"
#include "common/startup.h"
#include "dict/system_dict.h"
#include "input/hotkey_monitor.h"
#include "ocr/macos/vision_ocr.h"
#include "platform/display.h"
#include "platform/platform.h"
#include "ui/macos/macos_caption_panel.h"
#include "ui/macos/macos_main_window.h"
#include "ui/macos/macos_onboarding_window.h"
#include "ui/macos/macos_presenters.h"
#include "ui/macos/macos_region_overlay.h"
#include "ui/macos/macos_settings_window.h"
#include "ui/macos/macos_status_menu.h"
#include "ui/macos/macos_ui_common.h"
#include "ui/theme_tokens.h"

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Foundation/Foundation.h>

#include <signal.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace hoverdict {

struct MacLaunchOptions {
    bool cliMinimized = false;
    bool cliShow = false;
    bool forceOnboarding = false;
    bool forceSettings = false;
};

namespace {

void syncMacBundleLanguagePreference(const std::string& uiLanguage) {
    @autoreleasepool {
        std::string pref = toLowerAscii(trimAscii(uiLanguage));
        NSUserDefaults* defs = [NSUserDefaults standardUserDefaults];
        if (pref.empty() || pref == "auto" || pref == "system") {
            [defs removeObjectForKey:@"AppleLanguages"];
        } else {
            UiLang lang = parseUiLanguageCode(pref);
            NSString* code = @"en";
            switch (lang) {
                case UiLang::ZhHans: code = @"zh-Hans"; break;
                case UiLang::ZhHant: code = @"zh-Hant"; break;
                case UiLang::Tr:     code = @"tr"; break;
                case UiLang::Ja:     code = @"ja"; break;
                case UiLang::Ko:     code = @"ko"; break;
                case UiLang::Es:     code = @"es"; break;
                case UiLang::Fr:     code = @"fr"; break;
                case UiLang::De:     code = @"de"; break;
                case UiLang::Ru:     code = @"ru"; break;
                case UiLang::Ar:     code = @"ar"; break;
                case UiLang::Pt:     code = @"pt"; break;
                case UiLang::It:     code = @"it"; break;
                case UiLang::En:
                default:             code = @"en"; break;
            }
            [defs setObject:@[code] forKey:@"AppleLanguages"];
        }
    }
}

} // namespace

class MacHoverDictController {
public:
    using MenuRefreshFn = std::function<void()>;
    using HealthTimerSyncFn = std::function<void()>;

    bool init(const MacLaunchOptions& opts, MenuRefreshFn onMenuRefresh, HealthTimerSyncFn onSyncHealthTimer = {}) {
        auto t0 = std::chrono::steady_clock::now();
        onMenuRefresh_ = std::move(onMenuRefresh);
        onSyncHealthTimer_ = std::move(onSyncHealthTimer);

        platform::refreshDisplayCache();

        std::string dataDir = platform::getUserDataDirUtf8();
        ensureDirRecursiveUtf8(dataDir);
        Logger::instance().initUtf8(platform::getAppCacheDirUtf8() + "/hoverdict.log");
        logInfo("HoverDict macOS starting...");

        configPath_ = getDefaultConfigPathUtf8();
        if (!loadConfigUtf8(configPath_, cfg_)) {
            applyFreshInstallLanguageDefaults(cfg_);
            // macOS defaults + hardware-detected touchpad defaults (shared across touchpad-capable devices):
            // - Option (⌥) hold + Option+Shift+Q snip shortcut
            // - On touchpad-capable devices: Three-Finger Tap / Force Click + Option + Left-Click Drag
            // - On mouse-only Macs: touchpad gesture off + Option + Right-Click Drag
            // - macOS System Dictionary (Oxford EN-ZH, Oxford EN, Apple Dict) enabled out of box
            // - AI starts in Offline mode until the user connects Ollama / Built-in GGUF / Cloud API
            cfg_.shortcutVks = { KeyCode::Alt };
            cfg_.holdMs = 200;
            cfg_.paragraphDragVks = { KeyCode::Alt, KeyCode::RButton };
            cfg_.paragraphShortcutVks = { KeyCode::Alt, KeyCode::Shift, 'Q' };
            applyFreshInstallTouchpadDefaults(cfg_, platform::detectTouchpadCapabilities());
            cfg_.useSystemDictionary = true;
            cfg_.ai.enabled = false;
            cfg_.ai.provider = "off";
            cfg_.ai.mode = "off";
            cfg_.ai.managedLlama.serverExe = platform::defaultLlamaServerRelPath();
            std::vector<std::string> existingDicts;
            for (const auto& d : cfg_.dictionaries) {
                if (isMacSystemDictToken(d) || fileExistsUtf8(resolvePathUtf8(d))) existingDicts.push_back(d);
            }
            cfg_.dictionaries = std::move(existingDicts);
            normalizeSystemDictionariesInConfig(cfg_);
            saveConfigUtf8(configPath_, cfg_);
        } else {
            const auto prevDicts = cfg_.dictionaries;
            const bool prevUseSys = cfg_.useSystemDictionary;
            normalizeSystemDictionariesInConfig(cfg_);
            if (cfg_.dictionaries != prevDicts || cfg_.useSystemDictionary != prevUseSys) {
                saveConfigUtf8(configPath_, cfg_);
            }
        }
        syncMacBundleLanguagePreference(cfg_.uiLanguage);

        // Self-heal built-in local AI: if user already downloaded a local model into models/
        // while provider is builtin_local and modelPath is still unset, auto-bind & enable it.
        if (autoBindInstalledLocalModelIfNeeded(cfg_, services_.modelMgr())) {
            saveConfigUtf8(configPath_, cfg_);
        }

        // Exclude ONLY HoverDict's floating overlay windows from ScreenCaptureKit,
        // keeping HoverDict's own Main Window practice sandbox 100% capturable!
        refreshOverlayWindowNumbersOnMain();
        capture_.setOverlayWindowNumbersProvider([this]() {
            if ([NSThread isMainThread]) {
                return refreshOverlayWindowNumbersOnMain();
            }
            std::lock_guard<std::mutex> lk(overlayWinIdsMu_);
            return cachedOverlayWinIds_;
        });

        // Wire presenters & overlays
        popup_.setSpeakCallback([this](const std::string& text, const std::string& lang) { return tts_.speakAsync(text, lang); });
        popup_.setStopSpeakCallback([this]() { tts_.cancelPlayback(); });
        popup_.setLookupCallback([this](const std::string& w) { return services_.dictMgr().lookup(w); });
        popup_.setContainsCallback([this](const std::string& w) { return services_.dictMgr().containsWord(w); });
        popup_.setStateCallback([this](bool vis, const RectI& card, const RectI& word,
                                       bool isNewShow, bool pinned, bool requireEnter,
                                       bool ttsHoldAutoLeave) {
            hotkeys_.updatePopupState(vis, card, word, isNewShow, pinned, requireEnter, ttsHoldAutoLeave);
            historyUiGate_.setPopupVisible(vis);
            if (!vis) {
                services_.lookup().notifyPopupHidden();
                flushPendingHistoryUiIfReady();
            }
            if (isNewShow || vis != popupVisible_) {
                popupVisible_ = vis;
                refreshOverlayWindowNumbersOnMain();
            }
        });
        wordHighlight_.setHiddenCallback([this]() {
            refreshOverlayWindowNumbersOnMain();
            flushPendingHistoryUiIfReady();
        });
        statusMenu_.setHiddenCallback([this]() {
            refreshOverlayWindowNumbersOnMain();
        });
        regionOverlay_.setHiddenCallback([this]() {
            hotkeys_.setSnipActive(false);
            regionBoxVisible_ = false;
            refreshOverlayWindowNumbersOnMain();
        });
        regionOverlay_.setCommitCallback([this](const RectI& r) {
            hotkeys_.setSnipActive(false);
            regionBoxVisible_ = false;
            refreshOverlayWindowNumbersOnMain();
            services_.lookup().startParagraphTranslate(r);
        });
        {
            MacCaptionPanel::Callbacks ccbs;
            ccbs.onCloseRequested = [this]() { stopLiveCaption(); };
            ccbs.onTogglePause = [this](bool paused) { services_.caption().setPaused(paused, cfg_); };
            ccbs.onClearTranscript = [this]() { services_.caption().clearTranscript(); };
            ccbs.onRetryError = [this]() { services_.caption().retryAfterError(cfg_); };
            ccbs.onOpenAiSettings = [this]() { openSettings(2); };
            ccbs.onDismissError = [this]() { services_.caption().dismissError(); };
            ccbs.onChangeSource = [this](AudioCaptureSource src) {
                cfg_.captionSource = audioCaptureSourceToString(src);
                services_.caption().setSource(src, cfg_);
                persistCaptionRuntimeConfig();
            };
            ccbs.onChangeDisplayMode = [this](CaptionDisplayMode mode) {
                cfg_.captionDisplayMode = captionDisplayModeToString(mode);
                services_.caption().setDisplayMode(mode, cfg_);
                persistCaptionRuntimeConfig();
            };
            ccbs.onToggleTransparent = [this](bool transparent) {
                cfg_.captionTransparent = transparent;
                persistCaptionRuntimeConfig();
            };
            ccbs.onToggleAlwaysOnTop = [this](bool alwaysOnTop) {
                cfg_.captionAlwaysOnTop = alwaysOnTop;
                persistCaptionRuntimeConfig();
            };
            ccbs.onChangeFontSize = [this](int fontPt) {
                cfg_.captionFontSize = fontPt;
                persistCaptionRuntimeConfig();
            };
            ccbs.onGeometryChanged = [this](int xPts, int yPts, int wPts, int hPts) {
                cfg_.captionPosX = xPts;
                cfg_.captionPosY = yPts;
                cfg_.captionWidth = wPts;
                cfg_.captionHeight = hPts;
                if (services_.caption().isActive()) services_.caption().updateConfig(cfg_);
                persistCaptionRuntimeConfig();
            };
            ccbs.queryLiveMeter = [this]() { return services_.caption().currentMeterLevel(); };
            ccbs.onVisibilityChanged = [this]() { refreshOverlayWindowNumbersOnMain(); };
            captionPanel_.setCallbacks(std::move(ccbs));
        }

        // Load persisted word-picking & search history with cached LLM explanations (only when enabled)
        services_.setHistoryEnabled(cfg_.historyEnabled);
        services_.initHistoryPath(LookupHistoryStore::defaultFilePathUtf8(), cfg_.historyEnabled);

        // Wire Main Window
        MacMainWindow::Callbacks mcbs;
        mcbs.onOfflineLookup = [this](const std::string& w) { return services_.dictMgr().lookup(w); };
        mcbs.onAiQuery = [this](uint64_t reqId, const std::string& q) { services_.enqueueMainAiQuery(reqId, q, cfg_); };
        mcbs.onSpeak = [this](const std::string& t, const std::string& lang) { return tts_.speakAsync(t, lang); };
        mcbs.onStopSpeak = [this]() { tts_.cancelPlayback(); };
        mcbs.onOpenSettings = [this]() { openSettings(); };
        mcbs.onOpenOnboarding = [this]() { openOnboarding(); };
        mcbs.onToggleHoverEnabled = [this]() { toggleEnabled(); };
        mcbs.onStartSnip = [this]() { startSnipMode(); };
        mcbs.onToggleLiveCaption = [this]() { toggleLiveCaption(); };
        mcbs.onRecordManualSearch = [this](uint64_t reqId, const std::string& q, bool isSent, const DictEntry* dict) {
            return services_.recordManualSearch(reqId, q, isSent, dict, cfg_.targetLanguage);
        };
        mcbs.onBindManualAiToItem = [this](uint64_t reqId, uint64_t itemId) {
            services_.bindManualAiToItem(reqId, itemId);
        };
        mcbs.onDeleteHistory = [this](uint64_t id) { services_.deleteHistoryItem(id); };
        mcbs.onClearHistory = [this]() { services_.clearHistory(); };
        mcbs.onWindowClosed = [this]() { scheduleDockPolicySync(); };
        mainWnd_.init(cfg_, 0, &services_.history(), std::move(mcbs), cfg_.useSystemDictionary);
        settings_.setClosedCallback([this]() { scheduleDockPolicySync(); });
        onboarding_.setClosedCallback([this]() { scheduleDockPolicySync(); });
        captureFrontmostExternalApp();

        // Attach shared LookupOrchestrator (auto-records picked words + caches LLM output)
        services_.attachOrchestrator(
            &capture_, &ocr_, &popup_, &wordHighlight_, &cfg_,
            [this](UiEvent ev) { postUiEvent(std::move(ev)); },
            [this](uint64_t id, bool scrollToStart) { notifyMainHistoryUpdated(id, scrollToStart); },
            [this](int cx, int cy, OcrHit& outHit) {
                return captionPanel_.tryResolveWordAtScreenPoint(
                    cx, cy,
                    [this](const std::string& w) { return services_.dictMgr().containsWord(w); },
                    outHit,
                    /*checkWindowOcclusion=*/true);
            },
            [this](bool frozen) { captionPanel_.setHoverLookupFreeze(frozen); });
        services_.startWorkers();

        syncTtsFromConfig();
        tts_.start([this](uint64_t gen, bool speaking) {
            UiEvent ev;
            ev.kind = UiEvent::Kind::TtsState;
            ev.requestId = gen;
            ev.flag = speaking;
            postUiEvent(std::move(ev));
        });

        // Only start CGEventTap right away if Accessibility is ALREADY granted!
        // Never trigger any permission popup before the Onboarding tutorial appears.
        if (AXIsProcessTrusted()) {
            startHotkeyTapIfPossible();
        }
        services_.enqueueBgDictLoad(cfg_.dictionaries, cfg_.useSystemDictionary, cfg_.ttsAccent, cfg_.dictMatchMode == "first");

        // Pre-warm Apple Vision OCR on a low-priority background queue so the user's very first
        // hover or region snip never stalls for 20+ seconds compiling the Vision ANE graph.
        ocr_.warmupAsync(cfg_.sourceLanguages);

        // Sync startup login item only if enabled or a legacy LaunchAgent plist needs cleanup.
        bool launchAtStartup = cfg_.launchAtStartup;
        bool hasLegacyPlist = false;
        @autoreleasepool {
            NSString* home = NSHomeDirectory();
            if (home && home.length > 0) {
                NSString* legacyPath = [home stringByAppendingPathComponent:@"Library/LaunchAgents/com.hoverdict.app.plist"];
                hasLegacyPlist = [[NSFileManager defaultManager] fileExistsAtPath:legacyPath] == YES;
            }
        }
        if (launchAtStartup || hasLegacyPlist) {
            services_.bgWorker().submit([launchAtStartup](const std::atomic<bool>&) {
                std::string err;
                if (!syncStartupRegistration(launchAtStartup, false, &err)) {
                    logWarn("Startup login item sync warning: " + err);
                }
            });
        }

        startManagedAiOrProbe();

        if (onMenuRefresh_) onMenuRefresh_();

        const bool startMinimized = resolveStartMinimized(
            cfg_.startMinimized, opts.cliMinimized, opts.cliShow, opts.forceOnboarding);
        if (opts.forceSettings) {
            openSettings();
        } else if (!startMinimized) {
            if (!cfg_.onboardingCompleted || opts.forceOnboarding) {
                openOnboarding();
            } else {
                openMainWindow();
            }
        }

        if (cfg_.autoCheckUpdates) {
            services_.updateMgr().checkForUpdatesAsync(/*silentIfOffline=*/true);
        }

        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        logInfo("HoverDict macOS ready in " + std::to_string(static_cast<int>(ms)) + "ms. Hold " +
                macui::formatMacShortcut(cfg_.shortcutVks) + " (" + std::to_string(cfg_.holdMs) + "ms).");
        return true;
    }

    const AppConfig& config() const { return cfg_; }
    std::string configPath() const { return configPath_; }
    bool isHotkeysStarted() const { return hotkeysStarted_; }
    bool hasInteractivePermissionUiOpen() const {
        return onboarding_.isOpen() || mainWnd_.isVisible() || settings_.isOpen();
    }
    uint64_t nextIdleUnloadDeadlineMs() const {
        const uint64_t now = platform::monotonicMs();
        uint64_t earliest = services_.nextIdleUnloadDeadlineMs(cfg_, now);
        const uint64_t ttsDl = tts_.nextLocalIdleUnloadDeadlineMs(now);
        if (ttsDl != 0 && (earliest == 0 || ttsDl < earliest)) earliest = ttsDl;
        return earliest;
    }

    bool onDockReopen(bool /*hasVisibleWindows*/) {
        if (onboarding_.isOpen()) {
            openOnboarding();
            return false;
        }
        // Live Caption & Settings are independent windows: if any user window is already
        // on screen, bring it forward without reopening a closed Main Window.
        // Ignore AppKit's raw hasVisibleWindows flag because transient non-activating
        // overlay panels (hover popup / word highlight / status menu) can report visible.
        const bool mainOnScreen = mainWnd_.isVisible() && !mainWnd_.isMinimized();
        const bool settingsOnScreen = settings_.isVisible() && !settings_.isMinimized();
        const bool captionOnScreen = captionPanel_.isVisible() && !captionPanel_.isMinimized();
        if (mainOnScreen || settingsOnScreen || captionOnScreen) {
            if (!mainOnScreen && !settingsOnScreen && captionOnScreen) {
                prepareDockWindowOpen();
                captionPanel_.bringToFront();
            }
            return false;
        }
        // No user window is currently on screen; restore an existing minimized or Cmd+H-hidden
        // window independently rather than reopening a closed Main Window.
        if (mainWnd_.isMinimized() || mainWnd_.isOpen()) {
            openMainWindow();
            return false;
        }
        if (captionPanel_.isVisible()) {
            prepareDockWindowOpen();
            if (captionPanel_.isMinimized()) captionPanel_.restore();
            else captionPanel_.bringToFront();
            return false;
        }
        if (settings_.isMinimized() || settings_.isOpen()) {
            const bool wasAccessory = prepareDockWindowOpen();
            settings_.bringToFront();
            finishDockWindowOpen(wasAccessory);
            return false;
        }
        openMainWindow();
        return false;
    }
    void openMainWindow() {
        if (onboarding_.isOpen()) {
            openOnboarding();
            return;
        }
        const bool wasAccessory = prepareDockWindowOpen();
        mainWnd_.showAndFocus();
        finishDockWindowOpen(wasAccessory);
        syncHealthTimer();
    }
    void startSnipMode() {
        services_.lookup().cancelActive();
        popup_.hide();
        wordHighlight_.hideImmediate();
        statusMenu_.hide();
        regionOverlay_.startSnipMode(resolveUiLanguage(cfg_.uiLanguage), ui::resolveDarkTheme(cfg_.theme));
        hotkeys_.setSnipActive(regionOverlay_.isSnipActive());
        refreshOverlayWindowNumbersOnMain();
    }
    void toggleEnabled() {
        AppConfig next = cfg_;
        next.enabled = !cfg_.enabled;
        applyNewConfig(next);
    }
    void toggleAutoRead() {
        AppConfig next = cfg_;
        next.autoReadOnHover = !cfg_.autoReadOnHover;
        applyNewConfig(next);
    }
    void toggleLiveCaption() {
        if (captionPanel_.isVisible()) {
            if (captionPanel_.isMinimized()) captionPanel_.restore();
            else stopLiveCaption();
        } else {
            startLiveCaption();
        }
    }
    void startLiveCaption() {
        if (captionPanel_.isVisible()) {
            if (captionPanel_.isMinimized()) {
                const bool wasAccessory = prepareDockWindowOpen();
                captionPanel_.restore();
                finishDockWindowOpen(wasAccessory);
            }
            return;
        }
        const bool wasAccessory = prepareDockWindowOpen();
        services_.caption().start(cfg_);
        captionPanel_.show(cfg_, services_.caption().snapshot());
        finishDockWindowOpen(wasAccessory);
        refreshOverlayWindowNumbersOnMain();
        mainWnd_.setLiveCaptionActive(true);
        if (onMenuRefresh_) onMenuRefresh_();
        syncHealthTimer();
    }
    void stopLiveCaption() {
        if (!captionPanel_.isVisible() && !services_.caption().isActive()) return;
        captureVisibleCaptionState();
        captionPanel_.hide();
        refreshOverlayWindowNumbersOnMain();
        services_.caption().stopAsync();
        mainWnd_.setLiveCaptionActive(false);
        if (onMenuRefresh_) onMenuRefresh_();
        scheduleDockPolicySync();
        syncHealthTimer();
    }
    bool isLiveCaptionActive() const { return captionPanel_.isVisible(); }

    void toggleStatusMenu(NSStatusBarButton* anchorButton) {
        const UiLang lang = resolveUiLanguage(cfg_.uiLanguage);
        std::vector<MacStatusMenuEntry> entries;

        // Group 1: Open UI
        entries.push_back({ false, std::string(trUtf8(lang, StrId::TrayOpenMain)), "", false, false,
                            [this]() { openMainWindow(); } });
        entries.push_back({ false, std::string(trUtf8(lang, StrId::TraySettings)), "\xE2\x8C\x98,", false, false,
                            [this]() { openSettings(); } });
        entries.push_back({ false, std::string(trUtf8(lang, StrId::TraySetupAndPerms)), "", false, false,
                            [this]() { openOnboarding(); } });
        entries.push_back({ false, std::string(trUtf8(lang, StrId::TrayCheckUpdates)), "", false, false,
                            [this]() { openSettings(4, true); } });

        entries.push_back(MacStatusMenuEntry::separator());

        // Group 2: Functions / Actions
        const bool capActive = captionPanel_.isVisible();
        std::string capTitle = capActive
            ? std::string(trUtf8(lang, StrId::TrayLiveCaptionStop))
            : std::string(trUtf8(lang, StrId::TrayLiveCaption));
        std::string capKey = cfg_.captionShortcutVks.empty()
            ? std::string()
            : macui::formatMacShortcut(cfg_.captionShortcutVks);
        entries.push_back({ false, std::move(capTitle), std::move(capKey), capActive, capActive,
                            [this]() {
                                if (captionPanel_.isVisible()) stopLiveCaption();
                                else startLiveCaption();
                            } });

        std::string snipTitle = cfg_.paragraphShortcutVks.empty()
            ? std::string(trUtf8(lang, StrId::TrayTranslateRegion))
            : trFmtUtf8(lang, StrId::TrayTranslateRegionFmt,
                        macui::formatMacShortcut(cfg_.paragraphShortcutVks));
        entries.push_back({ false, std::move(snipTitle), "", false, false,
                            [this]() { startSnipMode(); } });

        entries.push_back(MacStatusMenuEntry::separator());

        // Group 3: Toggle Options
        std::string enTitle = trFmtUtf8(lang, StrId::TrayEnabledFmt,
                                        macui::formatMacShortcut(cfg_.shortcutVks),
                                        std::to_string(cfg_.holdMs));
        entries.push_back({ false, std::move(enTitle), "", true, cfg_.enabled,
                            [this]() { toggleEnabled(); } });
        entries.push_back({ false, std::string(trUtf8(lang, StrId::TrayAutoRead)), "", true, cfg_.autoReadOnHover,
                            [this]() { toggleAutoRead(); } });

        entries.push_back(MacStatusMenuEntry::separator());

        // Group 4: Quit
        entries.push_back({ false, std::string(trUtf8(lang, StrId::TrayQuit)), "\xE2\x8C\x98Q", false, false,
                            []() { [NSApp terminate:nil]; } });

        statusMenu_.toggle(anchorButton, std::move(entries), cfg_.theme);
        refreshOverlayWindowNumbersOnMain();
    }

    void openOnboarding() {
        const bool wasAccessory = prepareDockWindowOpen();
        onboarding_.show(cfg_, &services_.dictDownloader(), &services_.modelMgr(),
                         [this](const AppConfig& updated, bool openSettingsAfter) {
                             AppConfig merged = updated;
                             syncRuntimeOverlayState(merged, cfg_);
                             applyNewConfig(merged);
                             if (AXIsProcessTrusted()) startHotkeyTapIfPossible();
                             mainWnd_.refreshPermissionsBanner();
                             openMainWindow();
                             if (openSettingsAfter) openSettings(isAiEffectivelyConfigured(merged) ? -1 : 2);
                         },
                         [this]() {
                             if (AXIsProcessTrusted()) startHotkeyTapIfPossible();
                             mainWnd_.refreshPermissionsBanner();
                         },
                         [this](const AppConfig& progressDraft) {
                             // Persist onboarding progress & UI language immediately so macOS
                             // Screen Recording relaunch resumes seamlessly on the exact step.
                             cfg_.uiLanguage = progressDraft.uiLanguage;
                             cfg_.targetLanguage = progressDraft.targetLanguage;
                             cfg_.sourceLanguages = progressDraft.sourceLanguages;
                             cfg_.dictionaries = progressDraft.dictionaries;
                             cfg_.ai = progressDraft.ai;
                             cfg_.captionUseLiveTranslate = progressDraft.captionUseLiveTranslate;
                             cfg_.onboardingStep = progressDraft.onboardingStep;
                             services_.saveConfigAsync(configPath_, cfg_);
                             syncMacBundleLanguagePreference(cfg_.uiLanguage);
                             if (onMenuRefresh_) onMenuRefresh_();
                         });
        finishDockWindowOpen(wasAccessory);
        syncHealthTimer();
    }

    void openSettings(int initialTab = -1, bool triggerUpdateCheck = false) {
        const bool wasAccessory = prepareDockWindowOpen();
        auto activeModels = std::make_shared<ActiveModelsGuard>();
        activeModels->update(cfg_);

        settings_.setTtsPreviewCallbacks(
            [this](const TtsPreviewRequest& req, TtsEngine::PreviewCallback cb) {
                return tts_.previewAsync(req, std::move(cb));
            },
            [this]() { tts_.cancelPlayback(); });
        settings_.show(
            cfg_, &services_.modelMgr(),
            [this, activeModels](const AppConfig& c) {
                AppConfig merged = c;
                syncRuntimeOverlayState(merged, cfg_);
                applyNewConfig(merged);
                activeModels->update(cfg_);
            },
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
                    logErr("Failed to launch staged macOS updater: " + err);
                    return;
                }
                [NSApp terminate:nil];
            },
            initialTab);
        finishDockWindowOpen(wasAccessory);
        syncHealthTimer();
        if (triggerUpdateCheck && !services_.updateMgr().isBusy()) {
            services_.updateMgr().checkForUpdatesAsync(/*silentIfOffline=*/false);
        }
    }

    void onSystemWillSleep() {
        if (shutdownDone_.load(std::memory_order_acquire)) return;
        if (services_.caption().isActive() && !services_.caption().isPaused()) {
            services_.caption().setPaused(true, cfg_);
            if (captionPanel_.isVisible()) captionPanel_.applySnapshot(services_.caption().snapshot());
        }
        services_.lookup().cancelActive();
        services_.cancelMainAi();
        mainWnd_.cancelPendingAiLoading();
        hotkeys_.setSnipActive(false);
        regionOverlay_.hideImmediate();
        wordHighlight_.hideImmediate();
        statusMenu_.hide();
        popup_.hide();
        hotkeys_.resetKeyState();
        tts_.unloadLocalRuntimeAsync();
        services_.suspendManagedLlamaForStandby(cfg_, [this](const std::string& text, bool ready) {
            cancelLlamaExitWatchers();
            mainWnd_.setAiServerStatus(text, ready);
        });
        httpResetConnectionPool();
        syncHealthTimer();
    }

    void onDisplayOrWakeChanged() {
        statusMenu_.hide();
        platform::refreshDisplayCache();
        capture_.invalidate();
        hotkeys_.setSnipActive(false);
        regionOverlay_.hideImmediate();
        hotkeys_.notifyWorkspaceChanged();
        if (AXIsProcessTrusted()) {
            if (!hotkeysStarted_) startHotkeyTapIfPossible();
            else hotkeys_.resetAndReinstall();
        }
        handleManagedLlamaCrashIfNeeded();
        syncHealthTimer();
    }

    void recordExternalActiveApp(pid_t pid) {
        if (pid > 1 && pid != getpid()) {
            lastExternalActivePid_ = pid;
        }
    }

    void onWorkspaceAppOrSpaceChanged(bool invalidateCapture, int64_t frontPid = 0, const std::string& bundleIdUtf8 = {}) {
        statusMenu_.hide();
        if (invalidateCapture) capture_.invalidate();
        hotkeys_.notifyWorkspaceChanged(frontPid, bundleIdUtf8);
        hotkeys_.resetKeyState();
    }

    void onAppDidBecomeActive() {
        if (shutdownDone_.load(std::memory_order_acquire)) return;
        if (AXIsProcessTrusted()) {
            if (!hotkeysStarted_) startHotkeyTapIfPossible();
            else if (!hotkeys_.isHealthy()) hotkeys_.resetAndReinstall();
        }
        mainWnd_.refreshPermissionsBanner();
        onboarding_.refreshPermissions();
    }

    void onPeriodicHealthCheck() {
        if (shutdownDone_.load(std::memory_order_acquire)) return;
        const bool hasAx = AXIsProcessTrusted() == true;
        if (hasAx) {
            if (!hotkeysStarted_) {
                startHotkeyTapIfPossible();
                mainWnd_.refreshPermissionsBanner();
            } else if (!hotkeys_.isHealthy()) {
                logWarn("macOS CGEventTap unhealthy — auto-reinstalling");
                hotkeys_.resetAndReinstall();
            }
        }

        services_.checkIdleManagedLlamaUnload(cfg_, [this](const std::string& text, bool ready) {
            cancelLlamaExitWatchers();
            mainWnd_.setAiServerStatus(text, ready);
        });
        tts_.checkLocalIdleUnload(platform::monotonicMs());
        handleManagedLlamaCrashIfNeeded();
        syncHealthTimer();
    }

    void handleManagedLlamaCrashIfNeeded() {
        if (shutdownDone_.load(std::memory_order_acquire)) return;
        if (!services_.localRuntime().isManagedLlamaUnexpectedlyDead()) return;
        cancelLlamaExitWatchers();
        services_.tryRecoverUnexpectedLlamaDeath(cfg_, [this](const std::string& text, bool ready) {
            mainWnd_.setAiServerStatus(text, ready);
        });
    }

    void shutdown() {
        if (shutdownDone_.exchange(true, std::memory_order_acq_rel)) return;
        cancelLlamaExitWatchers();
        captureVisibleCaptionState();
        hotkeys_.stop();
        onboarding_.close();
        settings_.close();
        services_.shutdownCore(true);
        tts_.stop();
        mainWnd_.close();
        captionPanel_.hide();
        regionOverlay_.hideImmediate();
        wordHighlight_.hideImmediate();
        statusMenu_.hide();
        popup_.hide();
        Logger::instance().shutdown();
    }

private:
    void syncHealthTimer() {
        if (!shutdownDone_.load(std::memory_order_acquire) && onSyncHealthTimer_) {
            onSyncHealthTimer_();
        }
    }

    void startHotkeyTapIfPossible() {
        if (hotkeysStarted_ && hotkeys_.isHealthy()) return;
        if (!AXIsProcessTrusted()) return;
        bool ok = hotkeys_.start([this](const HookEvent& ev) {
            HookEvent copy = ev;
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!shutdownDone_.load(std::memory_order_acquire)) {
                    handleHookEvent(copy);
                }
            });
        }, cfg_);
        hotkeysStarted_ = ok;
        if (ok) {
            logInfo("macOS CGEventTap active (trackpad gesture=" + cfg_.trackpadLookupGesture + ")");
            syncHealthTimer();
        }
    }

    void postUiEvent(UiEvent ev) {
        if (shutdownDone_.load(std::memory_order_acquire)) return;
        if (ev.kind == UiEvent::Kind::CaptionUpdated) {
            if (captionUpdateQueued_.exchange(true, std::memory_order_acq_rel)) {
                return;
            }
        }
        auto sharedEv = std::make_shared<UiEvent>(std::move(ev));
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!shutdownDone_.load(std::memory_order_acquire)) {
                handleUiEvent(std::move(*sharedEv));
            }
        });
    }

    void startManagedAiOrProbe(bool isAutoRecovery = false) {
        cancelLlamaExitWatchers();
        services_.startManagedAiOrProbe(cfg_, isAutoRecovery,
            [this](const std::string& text, bool ready) {
                mainWnd_.setAiServerStatus(text, ready);
            });
        syncHealthTimer();
    }

    void syncTtsFromConfig() {
        tts_.updateConfig(cfg_.ttsAccent, cfg_.effectiveSystemTtsVoice(),
                          cfg_.ttsSystemSpeed, cfg_.ttsSystemPitch);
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

    void applyNewConfig(const AppConfig& next) {
        const bool dictsChanged = (cfg_.dictionaries != next.dictionaries) ||
                                  (cfg_.useSystemDictionary != next.useSystemDictionary) ||
                                  (cfg_.ttsAccent != next.ttsAccent);
        const bool dictMatchChanged = (cfg_.dictMatchMode != next.dictMatchMode);
        const bool aiChanged = (cfg_.ai != next.ai);
        const bool langChanged = (cfg_.uiLanguage != next.uiLanguage);
        const bool srcLangsChanged = (cfg_.sourceLanguages != next.sourceLanguages);
        const bool hotkeysChanged = (cfg_.enabled != next.enabled) ||
                                    (cfg_.shortcutVks != next.shortcutVks) ||
                                    (cfg_.holdMs != next.holdMs) ||
                                    (cfg_.autoDismissOnLeave != next.autoDismissOnLeave) ||
                                    (cfg_.paragraphTranslateEnabled != next.paragraphTranslateEnabled) ||
                                    (cfg_.paragraphDragVks != next.paragraphDragVks) ||
                                    (cfg_.paragraphShortcutVks != next.paragraphShortcutVks) ||
                                    (cfg_.captionShortcutVks != next.captionShortcutVks) ||
                                    (cfg_.trackpadLookupGesture != next.trackpadLookupGesture) ||
                                    (cfg_.prefetchMode != next.prefetchMode);
        const bool ttsChanged = aiChanged ||
                                (cfg_.ttsAccent != next.ttsAccent) ||
                                (cfg_.ttsVoiceHint != next.ttsVoiceHint) ||
                                (cfg_.ttsSystemVoiceWin != next.ttsSystemVoiceWin) ||
                                (cfg_.ttsSystemVoiceMac != next.ttsSystemVoiceMac) ||
                                (cfg_.ttsSystemSpeed != next.ttsSystemSpeed) ||
                                (cfg_.ttsSystemPitch != next.ttsSystemPitch) ||
                                (cfg_.ttsProvider != next.ttsProvider) ||
                                (cfg_.ttsCloudEndpoint != next.ttsCloudEndpoint) ||
                                (cfg_.ttsCloudModel != next.ttsCloudModel) ||
                                (cfg_.ttsCloudApiKey != next.ttsCloudApiKey) ||
                                (cfg_.ttsCloudVoice != next.ttsCloudVoice);
        const bool captionUiChanged = (cfg_.theme != next.theme) ||
                                      langChanged ||
                                      (cfg_.captionFontSize != next.captionFontSize) ||
                                      (cfg_.captionTransparent != next.captionTransparent) ||
                                      (cfg_.captionAlwaysOnTop != next.captionAlwaysOnTop) ||
                                      (cfg_.captionTransFontColor != next.captionTransFontColor) ||
                                      (cfg_.captionTransBgStyle != next.captionTransBgStyle);
        const bool captionBackendChanged = aiChanged || langChanged ||
                                           (cfg_.captionUseLiveTranslate != next.captionUseLiveTranslate) ||
                                           (cfg_.targetLanguage != next.targetLanguage) ||
                                           srcLangsChanged ||
                                           (cfg_.captionSource != next.captionSource) ||
                                           (cfg_.captionDisplayMode != next.captionDisplayMode) ||
                                           (cfg_.captionPosX != next.captionPosX) ||
                                           (cfg_.captionPosY != next.captionPosY);
        const bool menuChanged = langChanged ||
                                 (cfg_.enabled != next.enabled) ||
                                 (cfg_.shortcutVks != next.shortcutVks);
        const bool startupChanged = (cfg_.launchAtStartup != next.launchAtStartup);
        const bool historyChanged = (cfg_.historyEnabled != next.historyEnabled);
        cfg_ = next;
        syncOpenConfigDialogs();
        services_.saveConfigAsync(configPath_, cfg_);
        if (langChanged) syncMacBundleLanguagePreference(cfg_.uiLanguage);
        if (historyChanged) services_.setHistoryEnabled(cfg_.historyEnabled);

        if (hotkeysChanged) hotkeys_.updateConfig(cfg_);
        if (ttsChanged) syncTtsFromConfig();
        if (!cfg_.highlightPickedWord) wordHighlight_.hideImmediate();
        if (langChanged || aiChanged) {
            auto st = aiChanged ? formatLocalizedAiStatus(cfg_) : services_.formatCurrentAiStatus(cfg_);
            mainWnd_.setAiServerStatus(st.text, st.ready);
        }
        if (dictMatchChanged) {
            services_.dictMgr().setFirstMatchOnly(cfg_.dictMatchMode == "first");
        }
        mainWnd_.updateConfig(cfg_, services_.totalLoadedEntries(),
                              services_.dictMgr().hasSystemDictionary() || cfg_.useSystemDictionary);
        if (captionUiChanged) captionPanel_.applyConfig(cfg_);
        if (captionBackendChanged && services_.caption().isActive()) services_.caption().updateConfig(cfg_);
        if (menuChanged && onMenuRefresh_) onMenuRefresh_();

        if (dictsChanged) services_.enqueueBgDictLoad(cfg_.dictionaries, cfg_.useSystemDictionary, cfg_.ttsAccent, cfg_.dictMatchMode == "first");
        if (aiChanged) startManagedAiOrProbe();
        if (srcLangsChanged) ocr_.warmupAsync(cfg_.sourceLanguages);
        if (startupChanged) {
            bool enable = cfg_.launchAtStartup;
            services_.bgWorker().submit([enable](const std::atomic<bool>&) {
                std::string err;
                if (!syncStartupRegistration(enable, true, &err)) {
                    logWarn("Failed to sync LaunchAgent: " + err);
                }
            });
        }
        syncHealthTimer();
    }

    void handleHookEvent(const HookEvent& ev) {
        AppServices::HookDispatchCallbacks cbs;
        cbs.onWheel = [this](int delta) { popup_.handleScrollWheelDelta(delta); };
        cbs.onRegionUpdate = [this](const RectI& rect, bool isDark) {
            regionOverlay_.updateDragRect(rect, isDark);
            const bool nowVisible = !rect.empty();
            if (nowVisible != regionBoxVisible_) {
                regionBoxVisible_ = nowVisible;
                refreshOverlayWindowNumbersOnMain();
            }
        };
        cbs.onRegionCommit = [this](const RectI& rect) {
            regionOverlay_.hideImmediate();
            services_.lookup().startParagraphTranslate(rect);
        };
        cbs.onRegionCancel = [this]() {
            hotkeys_.setSnipActive(false);
            regionOverlay_.hideImmediate();
        };
        cbs.onSnipStart = [this]() { startSnipMode(); };
        cbs.onCaptionToggle = [this]() { toggleLiveCaption(); };
        services_.dispatchHookEvent(ev, cfg_, cbs);
    }

    void handleUiEvent(UiEvent ev) {
        const UiEvent::Kind kind = ev.kind;
        if (kind == UiEvent::Kind::CaptionUpdated) {
            captionUpdateQueued_.store(false, std::memory_order_release);
        }
        AppServices::UiDispatchCallbacks cbs;
        cbs.onMainAiResult = [this](uint64_t reqId, const AiExplainResult& res,
                                    const DictEntry* correctedDict, uint64_t resolvedHistId) {
            mainWnd_.applyAiResult(reqId, res, correctedDict, resolvedHistId);
        };
        cbs.onAiStatus = [this](const std::string& text, bool ready) {
            mainWnd_.setAiServerStatus(text, ready);
            if (ready) refreshLlamaExitWatchers();
        };
        cbs.onDictsLoaded = [this](size_t count, bool hasSysDict) {
            mainWnd_.updateConfig(cfg_, count, hasSysDict);
        };
        cbs.onTtsState = [this](uint64_t gen, bool speaking) {
            popup_.onTtsStateChanged(gen, speaking);
            mainWnd_.onTtsStateChanged(gen, speaking);
        };
        cbs.onCaptionUpdated = [this]() {
            if (captionPanel_.isVisible()) {
                captionPanel_.applySnapshot(services_.caption().snapshot());
            }
        };
        services_.dispatchUiEvent(std::move(ev), cfg_, cbs);
        if (kind == UiEvent::Kind::OfflineReady ||
            (kind == UiEvent::Kind::AiResult && !popupVisible_) ||
            kind == UiEvent::Kind::AiDone ||
            kind == UiEvent::Kind::ParagraphStarted ||
            kind == UiEvent::Kind::ParagraphDone) {
            refreshOverlayWindowNumbersOnMain();
        }
        if (kind == UiEvent::Kind::AiStatus ||
            kind == UiEvent::Kind::TtsState ||
            kind == UiEvent::Kind::MainAiResult ||
            kind == UiEvent::Kind::AiDone ||
            kind == UiEvent::Kind::ParagraphDone) {
            syncHealthTimer();
        }
    }

    void cancelLlamaExitWatchers() {
        if (primaryExitWatch_) {
            dispatch_source_cancel(primaryExitWatch_);
            primaryExitWatch_ = nil;
        }
        if (translateExitWatch_) {
            dispatch_source_cancel(translateExitWatch_);
            translateExitWatch_ = nil;
        }
    }

    dispatch_source_t createProcExitWatcher(uint32_t pid) {
        if (pid <= 1) return nil;
        dispatch_source_t src = dispatch_source_create(
            DISPATCH_SOURCE_TYPE_PROC, static_cast<uintptr_t>(pid), DISPATCH_PROC_EXIT, dispatch_get_main_queue());
        if (!src) return nil;
        MacHoverDictController* rawSelf = this;
        dispatch_source_set_event_handler(src, ^{
            if (rawSelf && !rawSelf->shutdownDone_.load(std::memory_order_acquire)) {
                rawSelf->handleManagedLlamaCrashIfNeeded();
            }
        });
        dispatch_resume(src);
        return src;
    }

    void refreshLlamaExitWatchers() {
        cancelLlamaExitWatchers();
        if (shutdownDone_.load(std::memory_order_acquire)) return;
        primaryExitWatch_ = createProcExitWatcher(services_.localRuntime().primaryProcessId());
        translateExitWatch_ = createProcExitWatcher(services_.localRuntime().translateProcessId());
    }

    void notifyMainHistoryUpdated(uint64_t id, bool scrollRailToStart) {
        if (shutdownDone_.load(std::memory_order_acquire) || !cfg_.historyEnabled) return;
        if (historyUiGate_.requestUpdate(id, scrollRailToStart, mainWnd_.isVisible(),
                                         mainWnd_.isHistoryRailVisible(), wordHighlight_.isVisible())) {
            mainWnd_.onHistoryUpdated(id, scrollRailToStart);
        }
    }

    void flushPendingHistoryUiIfReady() {
        if (shutdownDone_.load(std::memory_order_acquire) || !cfg_.historyEnabled) return;
        uint64_t id = 0;
        bool scrollStart = false;
        if (historyUiGate_.takePendingIfReady(mainWnd_.isVisible(), mainWnd_.isHistoryRailVisible(),
                                              wordHighlight_.isVisible(), id, scrollStart)) {
            mainWnd_.onHistoryUpdated(id, scrollStart);
        }
    }

    bool hasAnyDockWindowOpen() const {
        return mainWnd_.isOpen() || captionPanel_.isVisible() ||
               settings_.isOpen() || onboarding_.isOpen();
    }

    void captureFrontmostExternalApp() {
        @autoreleasepool {
            NSRunningApplication* front = [[NSWorkspace sharedWorkspace] frontmostApplication];
            if (front && front.processIdentifier != getpid() &&
                front.activationPolicy == NSApplicationActivationPolicyRegular) {
                lastExternalActivePid_ = front.processIdentifier;
            }
        }
    }

    bool prepareDockWindowOpen() {
        captureFrontmostExternalApp();
        ++dockPolicyGen_;
        return [NSApp activationPolicy] != NSApplicationActivationPolicyRegular;
    }

    void finishDockWindowOpen(bool wasAccessory) {
        if ([NSApp activationPolicy] != NSApplicationActivationPolicyRegular) {
            [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        }
        if (wasAccessory && onMenuRefresh_) {
            onMenuRefresh_();
        }
    }

    void restorePreviousExternalAppFocus() {
        @autoreleasepool {
            NSRunningApplication* prev = nil;
            if (lastExternalActivePid_ > 1) {
                prev = [NSRunningApplication runningApplicationWithProcessIdentifier:lastExternalActivePid_];
                if (prev && (prev.isTerminated || prev.isHidden ||
                             prev.activationPolicy != NSApplicationActivationPolicyRegular)) {
                    prev = nil;
                }
            }
            if (prev) {
                if (@available(macOS 14.0, *)) {
                    [NSApp yieldActivationToApplication:prev];
                    [prev activateFromApplication:[NSRunningApplication currentApplication] options:0];
                } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                    [prev activateWithOptions:NSApplicationActivateIgnoringOtherApps];
#pragma clang diagnostic pop
                }
            }
            if ([NSApp isActive]) {
                [NSApp deactivate];
            }
        }
    }

    void scheduleDockPolicySync() {
        if (shutdownDone_.load(std::memory_order_acquire)) return;
        const uint64_t gen = ++dockPolicyGen_;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (shutdownDone_.load(std::memory_order_acquire) || gen != dockPolicyGen_) return;
            if (hasAnyDockWindowOpen()) {
                if ([NSApp activationPolicy] != NSApplicationActivationPolicyRegular) {
                    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
                    if (onMenuRefresh_) onMenuRefresh_();
                }
                return;
            }
            if ([NSApp activationPolicy] != NSApplicationActivationPolicyAccessory) {
                const bool wasActive = ([NSApp isActive] == YES);
                if (wasActive) {
                    restorePreviousExternalAppFocus();
                }
                [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
                if ([NSApp isHidden]) {
                    [NSApp unhideWithoutActivation];
                }
            }
            syncHealthTimer();
        });
    }

    void syncOpenConfigDialogs() {
        settings_.syncRuntimeState(cfg_);
        onboarding_.syncRuntimeState(cfg_);
    }

    void persistConfigAsync() {
        services_.saveConfigAsync(configPath_, cfg_);
    }

    void persistCaptionRuntimeConfig() {
        syncOpenConfigDialogs();
        persistConfigAsync();
    }

    void captureVisibleCaptionState() {
        if (!captionPanel_.isVisible()) return;
        if (captureCaptionWindowState(
                cfg_, captionPanel_.isTransparentMode(), captionPanel_.isAlwaysOnTop(),
                captionPanel_.fontSizePt(),
                audioCaptureSourceToString(captionPanel_.currentSource()),
                captionDisplayModeToString(captionPanel_.currentDisplayMode()))) {
            persistCaptionRuntimeConfig();
        }
    }

    std::vector<uint32_t> refreshOverlayWindowNumbersOnMain() {
        std::vector<uint32_t> ids;
        if (uint32_t p = popup_.windowNumber()) ids.push_back(p);
        if (uint32_t h = wordHighlight_.windowNumber()) ids.push_back(h);
        if (uint32_t m = statusMenu_.windowNumber()) ids.push_back(m);
        for (uint32_t r : regionOverlay_.windowNumbers()) ids.push_back(r);
        uint32_t capWid = captionPanel_.windowNumber();
        if (capWid != 0) ids.push_back(capWid);
        capture_.setCaptionWindowNumber(capWid);
        std::lock_guard<std::mutex> lk(overlayWinIdsMu_);
        cachedOverlayWinIds_ = ids;
        return ids;
    }

    std::mutex overlayWinIdsMu_;
    std::vector<uint32_t> cachedOverlayWinIds_;
    std::string configPath_;
    AppConfig cfg_;
    HistoryUiSyncGate historyUiGate_;
    MenuRefreshFn onMenuRefresh_;
    HealthTimerSyncFn onSyncHealthTimer_;
    bool hotkeysStarted_ = false;
    bool popupVisible_ = false;
    bool regionBoxVisible_ = false;
    uint64_t dockPolicyGen_ = 0;
    pid_t lastExternalActivePid_ = 0;
    std::atomic<bool> shutdownDone_{ false };
    std::atomic<bool> captionUpdateQueued_{ false };
    std::atomic<uint64_t> ttsCfgGen_{ 0 };
    dispatch_source_t primaryExitWatch_ = nil;
    dispatch_source_t translateExitWatch_ = nil;

    MacScreenCapture capture_;
    VisionOcrEngine ocr_;
    MacPopupPresenter popup_;
    MacWordHighlightPresenter wordHighlight_;
    MacRegionSelectionOverlay regionOverlay_;
    MacCaptionPanel captionPanel_;
    MacMainWindow mainWnd_;
    MacSettingsWindow settings_;
    MacOnboardingWindow onboarding_;
    MacStatusMenuPanel statusMenu_;
    TtsEngine tts_;
    HotkeyMonitor hotkeys_;
    AppServices services_;
};

} // namespace hoverdict

static NSImage* buildMenuBarTemplateIcon() {
    static NSImage* cached = nil;
    if (cached) return cached;

    NSString* resPath = [[NSBundle mainBundle] pathForResource:@"tray-template" ofType:@"png"];
    if (resPath.length > 0) {
        NSImage* loaded = [[NSImage alloc] initWithContentsOfFile:resPath];
        if (loaded && loaded.isValid) {
            loaded.size = NSMakeSize(18.0, 18.0);
            [loaded setTemplate:YES];
            cached = loaded;
            return cached;
        }
    }

    // Fallback vector glyph matching the Windows hover-frame + card icon if resource is missing
    NSSize sz = NSMakeSize(18, 18);
    NSImage* img = [NSImage imageWithSize:sz flipped:NO drawingHandler:^BOOL(NSRect dstRect) {
        (void)dstRect;
        [[NSColor blackColor] set];
        NSBezierPath* card = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(6.5, 2.0, 9.5, 10.5)
                                                             xRadius:2.2 yRadius:2.2];
        card.lineWidth = 1.4;
        [card stroke];
        NSBezierPath* frame = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(2.0, 6.5, 9.5, 9.5)
                                                              xRadius:2.2 yRadius:2.2];
        frame.lineWidth = 1.4;
        [frame stroke];
        return YES;
    }];
    [img setTemplate:YES];
    cached = img;
    return cached;
}

@interface HoverDictAppDelegate : NSObject <NSApplicationDelegate>
@property (nonatomic, strong) NSStatusItem* statusItem;
@property (nonatomic, strong) NSTimer* healthTimer;
@property (nonatomic, assign) uint64_t healthScheduleKey;
@property (nonatomic, strong) dispatch_source_t sigtermSource;
@property (nonatomic, strong) dispatch_source_t sigintSource;
@property (nonatomic, assign) hoverdict::MacHoverDictController* controller;
@property (nonatomic, assign) hoverdict::MacLaunchOptions launchOpts;
- (void)rebuildMainMenu;
- (void)rebuildStatusMenu;
- (void)scheduleAdaptiveHealthTimer;
@end

@implementation HoverDictAppDelegate {
    bool _mainMenuBuilt;
    hoverdict::UiLang _lastMainMenuLang;
}

- (void)installSignalHandlers {
    signal(SIGTERM, SIG_IGN);
    signal(SIGINT, SIG_IGN);

    auto makeSigSource = ^dispatch_source_t(int sig) {
        dispatch_source_t src = dispatch_source_create(
            DISPATCH_SOURCE_TYPE_SIGNAL, static_cast<uintptr_t>(sig), 0, dispatch_get_main_queue());
        if (src) {
            dispatch_source_set_event_handler(src, ^{
                hoverdict::logInfo("Received termination signal (" + std::to_string(sig) + ") — shutting down cleanly");
                [NSApp terminate:nil];
            });
            dispatch_resume(src);
        }
        return src;
    };
    self.sigtermSource = makeSigSource(SIGTERM);
    self.sigintSource = makeSigSource(SIGINT);
}

- (void)scheduleAdaptiveHealthTimer {
    NSTimeInterval delaySec = 0.0, tolerance = 0.0;
    BOOL repeats = NO;
    uint64_t scheduleKey = 0;
    if (self.controller != nullptr) {
        if (!self.controller->isHotkeysStarted()) {
            if (self.controller->hasInteractivePermissionUiOpen()) {
                delaySec = 3.0; tolerance = 1.0; repeats = YES; scheduleKey = 1;
            }
        } else if (const uint64_t dl = self.controller->nextIdleUnloadDeadlineMs(); dl != 0) {
            const uint64_t nowMs = hoverdict::platform::monotonicMs();
            const uint64_t targetMs = std::max<uint64_t>(nowMs + 1000ULL, dl + 250ULL);
            delaySec = static_cast<NSTimeInterval>(targetMs - nowMs) / 1000.0;
            tolerance = std::min<NSTimeInterval>(15.0, delaySec * 0.1);
            scheduleKey = dl + 2ULL;
        }
    }
    if (scheduleKey == 0) {
        [self.healthTimer invalidate]; self.healthTimer = nil; self.healthScheduleKey = 0;
        return;
    }
    if (self.healthTimer && self.healthScheduleKey == scheduleKey) return;
    [self.healthTimer invalidate]; self.healthTimer = nil;
    self.healthScheduleKey = scheduleKey;

    HoverDictAppDelegate* __weak weakSelf = self;
    NSTimer* timer = [NSTimer scheduledTimerWithTimeInterval:delaySec repeats:repeats block:^(NSTimer* /*t*/) {
        HoverDictAppDelegate* strongSelf = weakSelf;
        if (!strongSelf) return;
        if (!repeats) { strongSelf.healthTimer = nil; strongSelf.healthScheduleKey = 0; }
        if (strongSelf.controller) {
            strongSelf.controller->onPeriodicHealthCheck();
            [strongSelf scheduleAdaptiveHealthTimer];
        }
    }];
    timer.tolerance = tolerance;
    self.healthTimer = timer;
}

- (void)applicationDidFinishLaunching:(NSNotification*)notification {
    (void)notification;
    [self installSignalHandlers];
    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSSquareStatusItemLength];
    self.statusItem.autosaveName = @"com.hoverdict.app.statusItem";

    HoverDictAppDelegate* __weak weakSelf = self;
    self.controller->init(
        self.launchOpts,
        [weakSelf]() {
            HoverDictAppDelegate* strongSelf = weakSelf;
            if (strongSelf) {
                [strongSelf rebuildMainMenu];
                [strongSelf rebuildStatusMenu];
            }
        },
        [weakSelf]() {
            HoverDictAppDelegate* strongSelf = weakSelf;
            if (strongSelf) {
                [strongSelf scheduleAdaptiveHealthTimer];
            }
        });
    [self rebuildMainMenu];
    [self rebuildStatusMenu];

    NSNotificationCenter* wsCenter = [[NSWorkspace sharedWorkspace] notificationCenter];
    [wsCenter addObserver:self
                 selector:@selector(onSystemWillSleep:)
                     name:NSWorkspaceWillSleepNotification
                   object:nil];
    [wsCenter addObserver:self
                 selector:@selector(onSystemWakeOrDisplayChange:)
                     name:NSWorkspaceDidWakeNotification
                   object:nil];
    [wsCenter addObserver:self
                 selector:@selector(onWorkspaceAppActivated:)
                     name:NSWorkspaceDidActivateApplicationNotification
                   object:nil];
    [wsCenter addObserver:self
                 selector:@selector(onWorkspaceSpaceChanged:)
                     name:NSWorkspaceActiveSpaceDidChangeNotification
                   object:nil];
    [[NSNotificationCenter defaultCenter]
        addObserver:self
           selector:@selector(onSystemWakeOrDisplayChange:)
               name:NSApplicationDidChangeScreenParametersNotification
             object:nil];

    [self scheduleAdaptiveHealthTimer];
}

- (void)rebuildMainMenu {
    if (!self.controller) return;
    const auto& cfg = self.controller->config();
    hoverdict::UiLang lang = hoverdict::resolveUiLanguage(cfg.uiLanguage);
    if (_mainMenuBuilt && [NSApp mainMenu] != nil && _lastMainMenuLang == lang) {
        return;
    }
    _mainMenuBuilt = true;
    _lastMainMenuLang = lang;
    auto tr = [&](hoverdict::StrId id) -> NSString* {
        return hoverdict::macui::nsFromUtf8(hoverdict::trUtf8(lang, id));
    };

    NSMenu* mainMenu = [[NSMenu alloc] initWithTitle:@"MainMenu"];

    // 1) Application menu (HoverDict)
    NSMenuItem* appMenuItem = [[NSMenuItem alloc] init];
    [mainMenu addItem:appMenuItem];
    NSMenu* appMenu = [[NSMenu alloc] initWithTitle:@"HoverDict"];
    NSMenuItem* aboutItem = [appMenu addItemWithTitle:tr(hoverdict::StrId::MenuAbout)
                                               action:@selector(onOpenAbout:) keyEquivalent:@""];
    aboutItem.target = self;
    NSMenuItem* checkUpdAppItem = [appMenu addItemWithTitle:tr(hoverdict::StrId::TrayCheckUpdates)
                                                     action:@selector(onCheckUpdates:) keyEquivalent:@""];
    checkUpdAppItem.target = self;
    [appMenu addItem:[NSMenuItem separatorItem]];
    NSMenuItem* setItem = [appMenu addItemWithTitle:tr(hoverdict::StrId::TraySettings)
                                             action:@selector(onOpenSettings:) keyEquivalent:@","];
    setItem.target = self;
    NSMenuItem* setupItem = [appMenu addItemWithTitle:tr(hoverdict::StrId::TraySetupAndPerms)
                                               action:@selector(onOpenOnboarding:) keyEquivalent:@""];
    setupItem.target = self;
    [appMenu addItem:[NSMenuItem separatorItem]];
    NSMenuItem* servicesItem = [appMenu addItemWithTitle:tr(hoverdict::StrId::MenuServices)
                                                  action:nil keyEquivalent:@""];
    NSMenu* servicesMenu = [[NSMenu alloc] initWithTitle:tr(hoverdict::StrId::MenuServices)];
    servicesItem.submenu = servicesMenu;
    [NSApp setServicesMenu:servicesMenu];
    [appMenu addItem:[NSMenuItem separatorItem]];
    [appMenu addItemWithTitle:tr(hoverdict::StrId::MenuHide)
                       action:@selector(hide:) keyEquivalent:@"h"];
    NSMenuItem* hideOthers = [appMenu addItemWithTitle:tr(hoverdict::StrId::MenuHideOthers)
                                                action:@selector(hideOtherApplications:) keyEquivalent:@"h"];
    hideOthers.keyEquivalentModifierMask = NSEventModifierFlagOption | NSEventModifierFlagCommand;
    [appMenu addItemWithTitle:tr(hoverdict::StrId::MenuShowAll)
                       action:@selector(unhideAllApplications:) keyEquivalent:@""];
    [appMenu addItem:[NSMenuItem separatorItem]];
    [appMenu addItemWithTitle:tr(hoverdict::StrId::TrayQuit)
                       action:@selector(terminate:) keyEquivalent:@"q"];
    appMenuItem.submenu = appMenu;

    // 2) File menu
    NSMenuItem* fileMenuItem = [[NSMenuItem alloc] init];
    [mainMenu addItem:fileMenuItem];
    NSMenu* fileMenu = [[NSMenu alloc] initWithTitle:tr(hoverdict::StrId::MenuFile)];
    NSMenuItem* openItem = [fileMenu addItemWithTitle:tr(hoverdict::StrId::TrayOpenMain)
                                               action:@selector(onOpenMain:) keyEquivalent:@"n"];
    openItem.target = self;
    [fileMenu addItem:[NSMenuItem separatorItem]];
    NSMenuItem* snipItem = [fileMenu addItemWithTitle:tr(hoverdict::StrId::TrayTranslateRegion)
                                               action:@selector(onStartSnip:) keyEquivalent:@""];
    snipItem.target = self;
    [fileMenu addItem:[NSMenuItem separatorItem]];
    [fileMenu addItemWithTitle:tr(hoverdict::StrId::MenuCloseWindow)
                        action:@selector(performClose:) keyEquivalent:@"w"];
    fileMenuItem.submenu = fileMenu;

    // 3) Edit menu (enables native Cmd+C / Cmd+V / Cmd+X / Cmd+A / Cmd+Z in all inputs & text views)
    NSMenuItem* editMenuItem = [[NSMenuItem alloc] init];
    [mainMenu addItem:editMenuItem];
    NSMenu* editMenu = [[NSMenu alloc] initWithTitle:tr(hoverdict::StrId::MenuEdit)];
    [editMenu addItemWithTitle:tr(hoverdict::StrId::MenuUndo) action:@selector(undo:) keyEquivalent:@"z"];
    NSMenuItem* redoItem = [editMenu addItemWithTitle:tr(hoverdict::StrId::MenuRedo) action:@selector(redo:) keyEquivalent:@"z"];
    redoItem.keyEquivalentModifierMask = NSEventModifierFlagShift | NSEventModifierFlagCommand;
    [editMenu addItem:[NSMenuItem separatorItem]];
    [editMenu addItemWithTitle:tr(hoverdict::StrId::MenuCut) action:@selector(cut:) keyEquivalent:@"x"];
    [editMenu addItemWithTitle:tr(hoverdict::StrId::Copy) action:@selector(copy:) keyEquivalent:@"c"];
    [editMenu addItemWithTitle:tr(hoverdict::StrId::MenuPaste) action:@selector(paste:) keyEquivalent:@"v"];
    [editMenu addItemWithTitle:tr(hoverdict::StrId::MenuSelectAll) action:@selector(selectAll:) keyEquivalent:@"a"];
    editMenuItem.submenu = editMenu;

    // 4) Window menu
    NSMenuItem* winMenuItem = [[NSMenuItem alloc] init];
    [mainMenu addItem:winMenuItem];
    NSMenu* winMenu = [[NSMenu alloc] initWithTitle:tr(hoverdict::StrId::MenuWindow)];
    [winMenu addItemWithTitle:tr(hoverdict::StrId::MenuMinimize) action:@selector(performMiniaturize:) keyEquivalent:@"m"];
    [winMenu addItemWithTitle:tr(hoverdict::StrId::MenuZoom) action:@selector(performZoom:) keyEquivalent:@""];
    [winMenu addItem:[NSMenuItem separatorItem]];
    [winMenu addItemWithTitle:tr(hoverdict::StrId::MenuBringAllToFront) action:@selector(arrangeInFront:) keyEquivalent:@""];
    winMenuItem.submenu = winMenu;
    [NSApp setWindowsMenu:winMenu];

    [NSApp setMainMenu:mainMenu];
}

- (void)rebuildStatusMenu {
    if (!self.statusItem || !self.controller) return;
    const auto& cfg = self.controller->config();
    hoverdict::UiLang lang = hoverdict::resolveUiLanguage(cfg.uiLanguage);

    self.statusItem.button.image = buildMenuBarTemplateIcon();
    self.statusItem.button.appearsDisabled = !cfg.enabled;
    std::string tooltip = cfg.enabled
        ? hoverdict::trFmtUtf8(lang, hoverdict::StrId::TrayTooltipActiveFmt, hoverdict::macui::formatMacShortcut(cfg.shortcutVks))
        : std::string(hoverdict::trUtf8(lang, hoverdict::StrId::TrayTooltipPaused));
    self.statusItem.button.toolTip = hoverdict::macui::nsFromUtf8(tooltip);

    // Use a custom click handler + fullscreen-auxiliary Liquid Glass NSPanel instead of
    // statusItem.menu so the dropdown opens reliably over third-party Fullscreen Spaces
    // even while NSApplicationActivationPolicyRegular is active for open Desktop windows.
    self.statusItem.menu = nil;
    self.statusItem.button.target = self;
    self.statusItem.button.action = @selector(onStatusItemClicked:);
    [self.statusItem.button sendActionOn:(NSEventMaskLeftMouseUp | NSEventMaskRightMouseUp)];
}

- (void)applicationWillTerminate:(NSNotification*)notification {
    (void)notification;
    if (self.healthTimer) {
        [self.healthTimer invalidate];
        self.healthTimer = nil;
    }
    if (self.sigtermSource) {
        dispatch_source_cancel(self.sigtermSource);
        self.sigtermSource = nil;
    }
    if (self.sigintSource) {
        dispatch_source_cancel(self.sigintSource);
        self.sigintSource = nil;
    }
    [[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver:self];
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    if (self.controller) self.controller->shutdown();
}

- (void)applicationDidBecomeActive:(NSNotification*)notification {
    (void)notification;
    if (self.controller) {
        self.controller->onAppDidBecomeActive();
        [self scheduleAdaptiveHealthTimer];
    }
}

- (BOOL)applicationShouldHandleReopen:(NSApplication*)sender hasVisibleWindows:(BOOL)flag {
    (void)sender;
    if (self.controller) {
        return self.controller->onDockReopen(flag == YES) ? YES : NO;
    }
    return YES;
}

- (void)onSystemWillSleep:(NSNotification*)notification {
    (void)notification;
    if (self.controller) self.controller->onSystemWillSleep();
}

- (void)onSystemWakeOrDisplayChange:(NSNotification*)notification {
    (void)notification;
    if (self.controller) self.controller->onDisplayOrWakeChanged();
}

- (void)onWorkspaceAppActivated:(NSNotification*)notification {
    NSRunningApplication* app = notification.userInfo[NSWorkspaceApplicationKey];
    const bool isSelf = (app != nil && app.processIdentifier == getpid());
    if (self.controller) {
        if (app && !isSelf && app.activationPolicy == NSApplicationActivationPolicyRegular) {
            self.controller->recordExternalActiveApp(app.processIdentifier);
        }
        const int64_t pid = app ? static_cast<int64_t>(app.processIdentifier) : 0;
        const std::string bundleId = (app && app.bundleIdentifier)
            ? hoverdict::macui::utf8FromNs(app.bundleIdentifier)
            : std::string{};
        self.controller->onWorkspaceAppOrSpaceChanged(isSelf, pid, bundleId);
    }
}

- (void)onWorkspaceSpaceChanged:(NSNotification*)notification {
    (void)notification;
    if (self.controller) self.controller->onWorkspaceAppOrSpaceChanged(true);
}

- (void)onStatusItemClicked:(id)sender {
    (void)sender;
    if (self.controller && self.statusItem) {
        self.controller->toggleStatusMenu(self.statusItem.button);
    }
}

- (void)onOpenMain:(id)sender { (void)sender; if (self.controller) self.controller->openMainWindow(); }
- (void)onToggleEnabled:(id)sender { (void)sender; if (self.controller) self.controller->toggleEnabled(); }
- (void)onStartSnip:(id)sender { (void)sender; if (self.controller) self.controller->startSnipMode(); }
- (void)onToggleAutoRead:(id)sender { (void)sender; if (self.controller) self.controller->toggleAutoRead(); }
- (void)onOpenOnboarding:(id)sender { (void)sender; if (self.controller) self.controller->openOnboarding(); }
- (void)onOpenSettings:(id)sender { (void)sender; if (self.controller) self.controller->openSettings(); }
- (void)onOpenAbout:(id)sender { (void)sender; if (self.controller) self.controller->openSettings(4, false); }
- (void)onCheckUpdates:(id)sender { (void)sender; if (self.controller) self.controller->openSettings(4, true); }
- (void)onQuit:(id)sender { (void)sender; [NSApp terminate:nil]; }

@end

int main(int argc, const char* argv[]) {
    signal(SIGPIPE, SIG_IGN);
    hoverdict::MacLaunchOptions opts{};
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--minimized") == 0) opts.cliMinimized = true;
        else if (std::strcmp(argv[i], "--show") == 0) opts.cliShow = true;
        else if (std::strcmp(argv[i], "--onboarding") == 0) opts.forceOnboarding = true;
        else if (std::strcmp(argv[i], "--settings") == 0) opts.forceSettings = true;
    }

    @autoreleasepool {
        NSApplication* app = [NSApplication sharedApplication];
        // Start in Accessory (menu-bar agent) policy matching LSUIElement=true in Info.plist;
        // MacHoverDictController dynamically promotes to Regular whenever Main Window,
        // Live Caption, Settings, or Onboarding is open, and demotes back to Accessory
        // when all of them close.
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];

        hoverdict::MacHoverDictController controller;
        HoverDictAppDelegate* delegate = [[HoverDictAppDelegate alloc] init];
        delegate.controller = &controller;
        delegate.launchOpts = opts;
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
