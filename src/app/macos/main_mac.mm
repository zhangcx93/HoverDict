#include "ai/ai_client.h"
#include "ai/http_client.h"
#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "app/app_types.h"
#include "app/lookup_orchestrator.h"
#include "audio/tts_engine.h"
#include "capture/macos/screen_capture_mac.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/i18n.h"
#include "common/key_codes.h"
#include "common/latest_worker.h"
#include "common/log.h"
#include "common/startup.h"
#include "dict/dict_downloader.h"
#include "dict/dict_manager.h"
#include "dict/system_dict.h"
#include "input/hotkey_monitor.h"
#include "ocr/cjk_glyph_matcher.h"
#include "ocr/macos/vision_ocr.h"
#include "platform/display.h"
#include "platform/platform.h"
#include "ui/macos/macos_main_window.h"
#include "ui/macos/macos_onboarding_window.h"
#include "ui/macos/macos_presenters.h"
#include "ui/macos/macos_region_overlay.h"
#include "ui/macos/macos_settings_window.h"
#include "ui/macos/macos_ui_common.h"
#include "ui/theme_tokens.h"

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Foundation/Foundation.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace hoverdict {

struct MacLaunchOptions {
    bool preview = false;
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

AiStatusLabel formatLocalizedAiStatus(const AppConfig& cfg) {
    UiLang lang = resolveUiLanguage(cfg.uiLanguage);
    const AiProvider prov = cfg.ai.effectiveProvider();
    if (prov == AiProvider::Off) {
        return { trUtf8(lang, StrId::MainAiStatusOffline), false };
    }
    if (!isAiEffectivelyConfigured(cfg)) {
        return { trUtf8(lang, StrId::MainAiStatusNotConfigured), false };
    }
    if (prov == AiProvider::CloudApi) {
        return { "Cloud · " + cfg.ai.cloudModel, true };
    }
    if (prov == AiProvider::ExternalLocal) {
        std::string srv = inferExternalServerLabel(cfg.ai.externalEndpoint);
        return { srv + " · " + std::string(trUtf8(lang, StrId::MainAiStatusChecking)), false };
    }
    return formatPendingAiStatus(cfg);
}

} // namespace

class MacHoverDictController {
public:
    using MenuRefreshFn = std::function<void()>;

    bool init(const MacLaunchOptions& opts, MenuRefreshFn onMenuRefresh) {
        auto t0 = std::chrono::steady_clock::now();
        onMenuRefresh_ = std::move(onMenuRefresh);

        platform::refreshDisplayCache();

        std::string dataDir = platform::getUserDataDirUtf8();
        ensureDirRecursiveUtf8(dataDir);
        Logger::instance().initUtf8(platform::getAppCacheDirUtf8() + "/hoverdict.log");
        logInfo("HoverDict macOS starting...");

        configPath_ = getDefaultConfigPathUtf8();
        if (!loadConfigUtf8(configPath_, cfg_)) {
            applyFreshInstallLanguageDefaults(cfg_);
            // Mac-native trackpad-favored defaults:
            // - Three-Finger Tap / Force Click (replaces macOS Look Up) + Option (⌥) hold for word pickup
            // - Option (⌥) + Left-Click Drag on trackpad + Option+Shift+Q for region snip
            // - macOS System Dictionary (Oxford EN-ZH, Oxford EN, Apple Dict) enabled out of box
            // - AI starts in Offline mode until the user connects Ollama / Built-in GGUF / Cloud API
            cfg_.shortcutVks = { KeyCode::Alt };
            cfg_.holdMs = 200;
            cfg_.trackpadLookupGesture = "quicklook";
            cfg_.paragraphDragVks = { KeyCode::Alt, KeyCode::LButton };
            cfg_.paragraphShortcutVks = { KeyCode::Alt, KeyCode::Shift, 'Q' };
            cfg_.useSystemDictionary = true;
            cfg_.ai.enabled = false;
            cfg_.ai.provider = "off";
            cfg_.ai.mode = "off";
            cfg_.ai.managedLlama.serverExe = platform::defaultLlamaServerRelPath();
            std::vector<std::string> existingDicts;
            for (const auto& d : cfg_.dictionaries) {
                if (fileExistsUtf8(resolvePathUtf8(d))) existingDicts.push_back(d);
            }
            cfg_.dictionaries = std::move(existingDicts);
            saveConfigUtf8(configPath_, cfg_);
        }
        syncMacBundleLanguagePreference(cfg_.uiLanguage);

        // Self-heal built-in local AI: if user already downloaded a local model into models/
        // while provider is builtin_local and modelPath is still unset, auto-bind & enable it.
        if (cfg_.ai.effectiveProvider() == AiProvider::BuiltinLocal &&
            (cfg_.ai.managedLlama.modelPath.empty() || !fileExistsUtf8(resolvePathUtf8(cfg_.ai.managedLlama.modelPath)))) {
            auto installed = modelMgr_.scanInstalledModels();
            const InstalledModel* chosen = nullptr;
            for (const auto& m : installed) {
                if (m.hasVision() || m.role == ModelRole::VisionAndTranslate) { chosen = &m; break; }
            }
            if (!chosen && !installed.empty()) chosen = &installed[0];
            if (chosen) {
                ModelManager::applyLocalModelSelection(cfg_, chosen, nullptr);
                saveConfigUtf8(configPath_, cfg_);
                logInfo("Auto-selected installed local model: " + chosen->displayName + " (" + chosen->modelPath + ")");
            }
        }

        // Exclude ONLY HoverDict's floating overlay windows from ScreenCaptureKit,
        // keeping HoverDict's own Main Window practice sandbox 100% capturable!
        capture_.setOverlayWindowNumbersProvider([this]() {
            std::vector<uint32_t> ids;
            if (uint32_t p = popup_.windowNumber()) ids.push_back(p);
            if (uint32_t h = wordHighlight_.windowNumber()) ids.push_back(h);
            for (uint32_t r : regionOverlay_.windowNumbers()) ids.push_back(r);
            return ids;
        });

        // Wire presenters & overlays
        popup_.setSpeakCallback([this](const std::string& text) { return tts_.speakAsync(text); });
        popup_.setStopSpeakCallback([this]() { tts_.cancelPlayback(); });
        popup_.setLookupCallback([this](const std::string& w) { return dictMgr_.lookup(w); });
        popup_.setStateCallback([this](bool vis, const RectI& card, const RectI& word,
                                       bool isNewShow, bool pinned, bool requireEnter) {
            hotkeys_.updatePopupState(vis, card, word, isNewShow, pinned, requireEnter);
        });
        regionOverlay_.setCommitCallback([this](const RectI& r) {
            lookup_.startParagraphTranslate(r);
        });

        // Wire Main Window
        MacMainWindow::Callbacks mcbs;
        mcbs.onOfflineLookup = [this](const std::string& w) { return dictMgr_.lookup(w); };
        mcbs.onAiQuery = [this](uint64_t reqId, const std::string& q) { enqueueMainAiQuery(reqId, q); };
        mcbs.onSpeak = [this](const std::string& t) { return tts_.speakAsync(t); };
        mcbs.onStopSpeak = [this]() { tts_.cancelPlayback(); };
        mcbs.onOpenSettings = [this]() { openSettings(); };
        mcbs.onOpenOnboarding = [this]() { openOnboarding(); };
        mcbs.onToggleHoverEnabled = [this]() { toggleEnabled(); };
        mcbs.onPreviewPopup = [this]() { triggerPreview(); };
        mcbs.onStartSnip = [this]() { startSnipMode(); };
        mainWnd_.init(cfg_, 0, std::move(mcbs), cfg_.useSystemDictionary);

        // Attach shared LookupOrchestrator
        lookup_.attach({
            &capture_, &ocr_, &cjkGlyphMatcher_, &dictMgr_, &popup_, &wordHighlight_, &cfg_,
            [this](UiEvent ev) { postUiEvent(std::move(ev)); }
        });
        startWorkers();

        tts_.updateConfig(cfg_.ttsAccent, cfg_.ttsVoiceHint);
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
        enqueueBgDictLoad(cfg_.dictionaries, cfg_.useSystemDictionary, cfg_.ttsAccent);

        // Pre-warm Apple Vision OCR on a low-priority background queue so the user's very first
        // hover or region snip never stalls for 20+ seconds compiling the Vision ANE graph.
        ocr_.warmupAsync(cfg_.sourceLanguages);

        // Sync LaunchAgent registration asynchronously (no-op when disabled & no plist exists)
        bool launchAtStartup = cfg_.launchAtStartup;
        bgWorker_.submit([launchAtStartup](const std::atomic<bool>&) {
            std::string err;
            if (!syncStartupRegistration(launchAtStartup, false, &err)) {
                logWarn("LaunchAgent sync warning: " + err);
            }
        });

        auto st = formatLocalizedAiStatus(cfg_);
        mainWnd_.setAiServerStatus(st.text, st.ready);
        startManagedAiOrProbe();

        if (onMenuRefresh_) onMenuRefresh_();

        const bool startMinimized = resolveStartMinimized(
            cfg_.startMinimized, opts.cliMinimized, opts.cliShow, opts.forceOnboarding);
        if (opts.preview) {
            triggerPreview();
        } else if (opts.forceSettings) {
            openSettings();
        } else if (!startMinimized) {
            if (!cfg_.onboardingCompleted || opts.forceOnboarding) {
                openOnboarding();
            } else {
                mainWnd_.showAndFocus();
            }
        }

        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        logInfo("HoverDict macOS ready in " + std::to_string(static_cast<int>(ms)) + "ms. Hold " +
                macui::formatMacShortcut(cfg_.shortcutVks) + " (" + std::to_string(cfg_.holdMs) + "ms).");
        return true;
    }

    const AppConfig& config() const { return cfg_; }
    std::string configPath() const { return configPath_; }

    void openMainWindow() {
        if (onboarding_.isVisible()) {
            openOnboarding();
            return;
        }
        mainWnd_.showAndFocus();
    }
    void triggerPreview() {
        lookup_.triggerPreviewCard([this](BoundedTaskWorker::Task t) { bgWorker_.submit(std::move(t)); });
    }
    void startSnipMode() {
        regionOverlay_.startSnipMode(resolveUiLanguage(cfg_.uiLanguage), ui::resolveDarkTheme(cfg_.theme));
    }
    void toggleEnabled() {
        cfg_.enabled = !cfg_.enabled;
        applyNewConfig(cfg_);
    }
    void toggleAutoRead() {
        cfg_.autoReadOnHover = !cfg_.autoReadOnHover;
        applyNewConfig(cfg_);
    }
    void openConfigFile() {
        platform::openPathInFileManager(configPath_);
    }

    void openOnboarding() {
        onboarding_.show(cfg_, &dictDownloader_, &modelMgr_,
                         [this](const AppConfig& updated, bool openSettingsAfter) {
                             applyNewConfig(updated);
                             if (AXIsProcessTrusted()) startHotkeyTapIfPossible();
                             mainWnd_.refreshPermissionsBanner();
                             mainWnd_.showAndFocus();
                             if (openSettingsAfter) openSettings();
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
                             cfg_.onboardingStep = progressDraft.onboardingStep;
                             saveConfigUtf8(configPath_, cfg_);
                             syncMacBundleLanguagePreference(cfg_.uiLanguage);
                             if (onMenuRefresh_) onMenuRefresh_();
                         });
    }

    void openSettings() {
        struct ActiveModelsState {
            std::mutex mu;
            std::string primPath, transPath, visId, transId;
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
                return mpLow == primPath || mpLow == transPath || m.id == visId || m.id == transId;
            }
        };
        auto activeModels = std::make_shared<ActiveModelsState>();
        activeModels->update(cfg_);

        settings_.show(
            cfg_, &modelMgr_,
            [this, activeModels](const AppConfig& c) {
                applyNewConfig(c);
                activeModels->update(c);
            },
            [this, activeModels](const InstalledModel& m) {
                if (activeModels->matches(m)) localRuntime_.stopManagedLlama();
            },
            &dictDownloader_,
            [this]() { openOnboarding(); });
    }

    void onDisplayOrWakeChanged() {
        platform::refreshDisplayCache();
        capture_.invalidate();
        regionOverlay_.hideImmediate();
        if (AXIsProcessTrusted()) {
            if (!hotkeysStarted_) startHotkeyTapIfPossible();
            else hotkeys_.resetAndReinstall();
        }
    }

    void onWorkspaceAppOrSpaceChanged() {
        capture_.invalidate();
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

        if (cfg_.ai.effectiveProvider() == AiProvider::BuiltinLocal &&
            (cfg_.ai.managedLlama.autoStart || cfg_.ai.managedLlama.translateAutoStart) &&
            localRuntime_.isManagedLlamaUnexpectedlyDead()) {
            const uint64_t nowMs = platform::monotonicMs();
            if (lastLocalAiRecoverMs_ > 0 && nowMs - lastLocalAiRecoverMs_ > 300000ULL) {
                localAiCrashRecoverCount_ = 0;
            }
            if (localAiCrashRecoverCount_ < 3 &&
                (lastLocalAiRecoverMs_ == 0 || nowMs - lastLocalAiRecoverMs_ >= 5000ULL)) {
                ++localAiCrashRecoverCount_;
                lastLocalAiRecoverMs_ = nowMs;
                logWarn("Managed llama-server exited unexpectedly — restarting automatically (attempt " +
                        std::to_string(localAiCrashRecoverCount_) + "/3)");
                startManagedAiOrProbe(true);
            } else if (localAiCrashRecoverCount_ >= 3) {
                UiLang lang = resolveUiLanguage(cfg_.uiLanguage);
                mainWnd_.setAiServerStatus(
                    std::string(trUtf8(lang, StrId::MainAiStatusOffline)), false);
            }
        }
    }

    void shutdown() {
        if (shutdownDone_.exchange(true, std::memory_order_acq_rel)) return;
        hotkeys_.stop();
        dictDownloader_.cancelDownload();
        modelMgr_.cancelDownload();
        localRuntime_.requestStop();
        stopWorkers();
        localRuntime_.stopManagedLlama();
        httpResetConnectionPool();
        tts_.stop();
        onboarding_.close();
        settings_.close();
        mainWnd_.close();
        regionOverlay_.hideImmediate();
        wordHighlight_.hideImmediate();
        popup_.hide();
        Logger::instance().shutdown();
    }

private:
    struct MainAiJob {
        uint64_t reqId = 0;
        std::string query;
        AppConfig cfgSnap;
        std::shared_ptr<std::atomic<bool>> cancelFlag;
    };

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
        }
    }

    void postUiEvent(UiEvent ev) {
        if (shutdownDone_.load(std::memory_order_acquire)) return;
        auto sharedEv = std::make_shared<UiEvent>(std::move(ev));
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!shutdownDone_.load(std::memory_order_acquire)) {
                handleUiEvent(std::move(*sharedEv));
            }
        });
    }

    void startWorkers() {
        lookup_.start();
        mainAiWorker_.start([this](MainAiJob& job, const std::atomic<bool>& stop) {
            if (job.cancelFlag && job.cancelFlag->load(std::memory_order_acquire)) return;
            DictEntry initDict;
            const DictEntry* initPtr = nullptr;
            if (job.query.find(' ') == std::string::npos) {
                initDict = dictMgr_.lookup(job.query);
                initPtr = &initDict;
            }
            AiExplainResult res = AiClient::explainOrTranslateText(job.cfgSnap, job.query, job.cancelFlag.get(), initPtr);
            if (res.ok && res.hasSentence()) {
                augmentWordAlignmentsWithDict(res.sentence, res.translation,
                    [this](const std::string& w) { return dictMgr_.lookup(w); }, res.alignments);
            }
            if ((!job.cancelFlag || !job.cancelFlag->load(std::memory_order_acquire)) &&
                !stop.load(std::memory_order_acquire)) {
                auto payload = std::make_unique<AiPayload>();
                payload->requestId = job.reqId;
                payload->result = std::move(res);
                UiEvent ev;
                ev.kind = UiEvent::Kind::MainAiResult;
                ev.ai = std::move(payload);
                postUiEvent(std::move(ev));
            }
        });
        bgWorker_.start();
        runtimeWorker_.start([](BoundedTaskWorker::Task& task, const std::atomic<bool>& stop) {
            if (task) task(stop);
        });
    }

    void stopWorkers() {
        cancelMainAi();
        localRuntime_.requestStop();
        cjkGlyphMatcher_.stop();
        lookup_.stop();
        mainAiWorker_.stop();
        bgWorker_.stop();
        runtimeWorker_.stop();
    }

    void cancelMainAi() {
        std::lock_guard<std::mutex> lk(mainCancelMu_);
        if (mainCancel_) mainCancel_->store(true, std::memory_order_release);
    }

    void enqueueMainAiQuery(uint64_t reqId, const std::string& query) {
        auto cf = std::make_shared<std::atomic<bool>>(false);
        {
            std::lock_guard<std::mutex> lk(mainCancelMu_);
            if (mainCancel_) mainCancel_->store(true, std::memory_order_release);
            mainCancel_ = cf;
        }
        mainAiWorker_.submit(MainAiJob{ reqId, query, cfg_, std::move(cf) });
    }

    void enqueueRuntimeTask(BoundedTaskWorker::Task fn) {
        localRuntime_.requestStop();
        runtimeWorker_.submit(std::move(fn));
    }

    size_t totalLoadedEntries() const {
        size_t total = 0;
        for (const auto& info : dictMgr_.loadedInfo()) total += info.entries;
        return total;
    }

    void enqueueBgDictLoad(const std::vector<std::string>& paths, bool useSystemDict, const std::string& accent) {
        bgWorker_.submit([this, paths, useSystemDict, accent](const std::atomic<bool>& stop) {
            if (stop.load(std::memory_order_acquire)) return;
            dictMgr_.loadFromPaths(paths, useSystemDict, accent);
            if (stop.load(std::memory_order_acquire)) return;

            UiEvent ev;
            ev.kind = UiEvent::Kind::DictsLoaded;
            ev.count = totalLoadedEntries();
            ev.flag = dictMgr_.hasSystemDictionary();
            postUiEvent(std::move(ev));

            auto cps = CjkGlyphMatcher::collectCodepoints([this](const std::string& w) {
                return dictMgr_.hasLocalOfflineEntry(w);
            });
            if (!stop.load(std::memory_order_acquire)) {
                cjkGlyphMatcher_.warmupAsync(std::move(cps), CjkGlyphMatcher::defaultCachePath());
            }
        });
    }

    void startManagedAiOrProbe(bool isAutoRecovery = false) {
        if (!isAutoRecovery) {
            localAiCrashRecoverCount_ = 0;
            lastLocalAiRecoverMs_ = 0;
        }
        AppConfig snap = cfg_;
        const AiProvider prov = snap.ai.effectiveProvider();
        auto st = formatLocalizedAiStatus(snap);
        mainWnd_.setAiServerStatus(st.text, st.ready);

        if (prov == AiProvider::Off || prov == AiProvider::CloudApi || !isAiEffectivelyConfigured(snap)) {
            enqueueRuntimeTask([this](const std::atomic<bool>&) { localRuntime_.stopManagedLlama(); });
            return;
        }
        if (prov == AiProvider::ExternalLocal) {
            std::string srvLbl = inferExternalServerLabel(snap.ai.externalEndpoint);
            std::string mdLbl = trimAscii(snap.ai.externalModel);
            enqueueRuntimeTask([this, snap, srvLbl, mdLbl](const std::atomic<bool>& stop) {
                if (stop.load(std::memory_order_acquire)) return;
                localRuntime_.stopManagedLlama();
                if (stop.load(std::memory_order_acquire)) return;
                auto det = LocalRuntimeManager::probeEndpointModels(snap.ai.externalEndpoint, snap.ai.externalApiKey, &stop);
                if (stop.load(std::memory_order_acquire)) return;

                UiEvent ev;
                ev.kind = UiEvent::Kind::AiStatus;
                if (!det.found) {
                    ev.flag = false;
                    ev.text = srvLbl + " · " + std::string(trUtf8(resolveUiLanguage(snap.uiLanguage), StrId::MainAiStatusOffline));
                } else if (mdLbl.empty()) {
                    ev.flag = false;
                    ev.text = srvLbl + " · " + std::string(trUtf8(resolveUiLanguage(snap.uiLanguage), StrId::SetPipeNoModelSet));
                } else {
                    bool modelPresent = det.models.empty();
                    for (const auto& m : det.models) {
                        if (ollamaModelNameMatches(m, mdLbl)) { modelPresent = true; break; }
                    }
                    if (!modelPresent) {
                        ev.flag = false;
                        ev.text = srvLbl + " · " + mdLbl + " (?)";
                    } else {
                        if (det.isOllama) {
                            probeOllamaModelCapabilities(snap.ai.externalEndpoint, mdLbl, snap.ai.externalApiKey, &stop);
                        }
                        if (stop.load(std::memory_order_acquire)) return;
                        ev.flag = true;
                        ev.text = srvLbl + " · " + mdLbl;
                    }
                }
                postUiEvent(std::move(ev));
            });
            return;
        }

        // Built-in local managed Metal llama-server
        if (snap.ai.managedLlama.autoStart || snap.ai.managedLlama.translateAutoStart) {
            ManagedLlamaConfig mlCfg = snap.ai.managedLlama;
            if (mlCfg.serverExe.empty()) mlCfg.serverExe = platform::defaultLlamaServerRelPath();
            if (mlCfg.modelAlias.empty()) mlCfg.modelAlias = snap.ai.model;
            if (mlCfg.translateModelAlias.empty()) mlCfg.translateModelAlias = snap.ai.translateModel;
            if (snap.ai.mode != "local_split") mlCfg.translateAutoStart = false;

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
            enqueueRuntimeTask([this](const std::atomic<bool>&) { localRuntime_.stopManagedLlama(); });
        }
    }

    void applyNewConfig(const AppConfig& next) {
        const bool dictsChanged = (cfg_.dictionaries != next.dictionaries) ||
                                  (cfg_.useSystemDictionary != next.useSystemDictionary) ||
                                  (cfg_.ttsAccent != next.ttsAccent);
        const bool aiChanged = (cfg_.ai != next.ai);
        const bool langChanged = (cfg_.uiLanguage != next.uiLanguage);
        const bool startupChanged = (cfg_.launchAtStartup != next.launchAtStartup);
        cfg_ = next;
        saveConfigUtf8(configPath_, cfg_);
        if (langChanged) syncMacBundleLanguagePreference(cfg_.uiLanguage);

        hotkeys_.updateConfig(cfg_);
        tts_.updateConfig(cfg_.ttsAccent, cfg_.ttsVoiceHint);
        if (!cfg_.highlightPickedWord) wordHighlight_.hideImmediate();
        if (langChanged || aiChanged) {
            auto st = formatLocalizedAiStatus(cfg_);
            mainWnd_.setAiServerStatus(st.text, st.ready);
        }
        mainWnd_.updateConfig(cfg_, totalLoadedEntries(), dictMgr_.hasSystemDictionary() || cfg_.useSystemDictionary);
        if (onMenuRefresh_) onMenuRefresh_();

        if (dictsChanged) enqueueBgDictLoad(cfg_.dictionaries, cfg_.useSystemDictionary, cfg_.ttsAccent);
        if (aiChanged) startManagedAiOrProbe();
        if (startupChanged) {
            bool enable = cfg_.launchAtStartup;
            bgWorker_.submit([enable](const std::atomic<bool>&) {
                std::string err;
                if (!syncStartupRegistration(enable, true, &err)) {
                    logWarn("Failed to sync LaunchAgent: " + err);
                }
            });
        }
    }

    void handleHookEvent(const HookEvent& ev) {
        switch (ev.kind) {
            case HookEventKind::Prefetch:
                lookup_.beginPrefetchAt(ev.point.x, ev.point.y);
                break;
            case HookEventKind::CancelPrefetch:
                lookup_.cancelPrefetch();
                break;
            case HookEventKind::Trigger:
                lookup_.onHoldTriggeredAt(ev.point.x, ev.point.y);
                break;
            case HookEventKind::Dismiss:
                lookup_.onPopupDismissed(ev.dismissReason == DismissReason::Escape);
                break;
            case HookEventKind::Wheel:
                popup_.handleScrollWheelDelta(ev.wheelDelta);
                break;
            case HookEventKind::RegionUpdate:
                regionOverlay_.updateDragRect(ev.rect, ui::resolveDarkTheme(cfg_.theme));
                break;
            case HookEventKind::RegionCommit:
                regionOverlay_.hideImmediate();
                lookup_.startParagraphTranslate(ev.rect);
                break;
            case HookEventKind::RegionCancel:
                regionOverlay_.hideImmediate();
                break;
            case HookEventKind::SnipStart:
                startSnipMode();
                break;
        }
    }

    void handleUiEvent(UiEvent ev) {
        switch (ev.kind) {
            case UiEvent::Kind::OfflineReady:
                if (ev.offline) lookup_.handleOfflineReady(std::move(ev.offline));
                break;
            case UiEvent::Kind::LookupMissed:
                lookup_.handleLookupMissed(ev.requestId, ev.flag);
                break;
            case UiEvent::Kind::AiResult:
                if (ev.ai) lookup_.handleAiResult(std::move(ev.ai));
                break;
            case UiEvent::Kind::AiAlignments:
                lookup_.handleAiAlignments(ev.requestId, std::move(ev.alignments));
                break;
            case UiEvent::Kind::AiDone:
                lookup_.handleAiDone(ev.requestId, ev.flag, ev.text);
                break;
            case UiEvent::Kind::ParagraphStarted:
                if (ev.paragraph) lookup_.handleParagraphStarted(std::move(ev.paragraph));
                break;
            case UiEvent::Kind::ParagraphChunk:
                lookup_.handleParagraphChunk(ev.requestId, ev.text);
                break;
            case UiEvent::Kind::ParagraphDone:
                lookup_.handleParagraphDone(ev.requestId, ev.flag, ev.extraText, ev.text);
                break;
            case UiEvent::Kind::MainAiResult:
                if (ev.ai) mainWnd_.applyAiResult(ev.ai->requestId, ev.ai->result);
                break;
            case UiEvent::Kind::AiStatus:
                mainWnd_.setAiServerStatus(ev.text, ev.flag);
                break;
            case UiEvent::Kind::DictsLoaded:
                mainWnd_.updateConfig(cfg_, ev.count, ev.flag);
                break;
            case UiEvent::Kind::TtsState:
                popup_.onTtsStateChanged(ev.requestId, ev.flag);
                mainWnd_.onTtsStateChanged(ev.requestId, ev.flag);
                break;
        }
    }

    std::string configPath_;
    AppConfig cfg_;
    MenuRefreshFn onMenuRefresh_;
    bool hotkeysStarted_ = false;
    int localAiCrashRecoverCount_ = 0;
    uint64_t lastLocalAiRecoverMs_ = 0;
    std::atomic<bool> shutdownDone_{ false };

    MacScreenCapture capture_;
    VisionOcrEngine ocr_;
    CjkGlyphMatcher cjkGlyphMatcher_;
    DictManager dictMgr_;
    ModelManager modelMgr_;
    DictDownloader dictDownloader_;
    MacPopupPresenter popup_;
    MacWordHighlightPresenter wordHighlight_;
    MacRegionSelectionOverlay regionOverlay_;
    MacMainWindow mainWnd_;
    MacSettingsWindow settings_;
    MacOnboardingWindow onboarding_;
    TtsEngine tts_;
    HotkeyMonitor hotkeys_;
    LocalRuntimeManager localRuntime_;

    LatestSlotWorker<MainAiJob> mainAiWorker_;
    std::mutex mainCancelMu_;
    std::shared_ptr<std::atomic<bool>> mainCancel_;
    BoundedTaskWorker bgWorker_;
    LatestSlotWorker<BoundedTaskWorker::Task> runtimeWorker_;
    LookupOrchestrator lookup_;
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
@property (nonatomic, assign) hoverdict::MacHoverDictController* controller;
@property (nonatomic, assign) hoverdict::MacLaunchOptions launchOpts;
- (void)rebuildMainMenu;
- (void)rebuildStatusMenu;
@end

@implementation HoverDictAppDelegate

- (void)applicationDidFinishLaunching:(NSNotification*)notification {
    (void)notification;
    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSSquareStatusItemLength];

    HoverDictAppDelegate* __weak weakSelf = self;
    self.controller->init(self.launchOpts, [weakSelf]() {
        HoverDictAppDelegate* strongSelf = weakSelf;
        if (strongSelf) {
            [strongSelf rebuildMainMenu];
            [strongSelf rebuildStatusMenu];
        }
    });
    [self rebuildMainMenu];
    [self rebuildStatusMenu];

    NSNotificationCenter* wsCenter = [[NSWorkspace sharedWorkspace] notificationCenter];
    [wsCenter addObserver:self
                 selector:@selector(onSystemWakeOrDisplayChange:)
                     name:NSWorkspaceDidWakeNotification
                   object:nil];
    [wsCenter addObserver:self
                 selector:@selector(onWorkspaceAppOrSpaceChanged:)
                     name:NSWorkspaceDidActivateApplicationNotification
                   object:nil];
    [wsCenter addObserver:self
                 selector:@selector(onWorkspaceAppOrSpaceChanged:)
                     name:NSWorkspaceActiveSpaceDidChangeNotification
                   object:nil];
    [[NSNotificationCenter defaultCenter]
        addObserver:self
           selector:@selector(onSystemWakeOrDisplayChange:)
               name:NSApplicationDidChangeScreenParametersNotification
             object:nil];

    // Lightweight 2s self-healing watchdog: activates CGEventTap the moment Accessibility is granted
    // and recovers automatically if macOS disables the tap after sleep or Space transitions.
    self.healthTimer = [NSTimer scheduledTimerWithTimeInterval:2.0 repeats:YES block:^(NSTimer* /*t*/) {
        HoverDictAppDelegate* strongSelf = weakSelf;
        if (strongSelf && strongSelf.controller) {
            strongSelf.controller->onPeriodicHealthCheck();
        }
    }];
}

- (void)rebuildMainMenu {
    if (!self.controller) return;
    const auto& cfg = self.controller->config();
    hoverdict::UiLang lang = hoverdict::resolveUiLanguage(cfg.uiLanguage);
    auto tr = [&](hoverdict::StrId id) -> NSString* {
        return hoverdict::macui::nsFromUtf8(hoverdict::trUtf8(lang, id));
    };

    NSMenu* mainMenu = [[NSMenu alloc] initWithTitle:@"MainMenu"];

    // 1) Application menu (HoverDict)
    NSMenuItem* appMenuItem = [[NSMenuItem alloc] init];
    [mainMenu addItem:appMenuItem];
    NSMenu* appMenu = [[NSMenu alloc] initWithTitle:@"HoverDict"];
    [appMenu addItemWithTitle:tr(hoverdict::StrId::MenuAbout)
                       action:@selector(orderFrontStandardAboutPanel:) keyEquivalent:@""];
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
    NSMenuItem* snipItem = [fileMenu addItemWithTitle:tr(hoverdict::StrId::TrayTranslateRegion)
                                               action:@selector(onStartSnip:) keyEquivalent:@""];
    snipItem.target = self;
    NSMenuItem* prevItem = [fileMenu addItemWithTitle:tr(hoverdict::StrId::TrayPreviewPopup)
                                               action:@selector(onPreview:) keyEquivalent:@"p"];
    prevItem.target = self;
    [fileMenu addItem:[NSMenuItem separatorItem]];
    NSMenuItem* cfgItem = [fileMenu addItemWithTitle:tr(hoverdict::StrId::TrayOpenConfig)
                                              action:@selector(onOpenConfig:) keyEquivalent:@""];
    cfgItem.target = self;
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

    NSMenu* menu = [[NSMenu alloc] initWithTitle:@"HoverDict"];

    NSMenuItem* openItem = [menu addItemWithTitle:hoverdict::macui::nsFromUtf8(hoverdict::trUtf8(lang, hoverdict::StrId::TrayOpenMain))
                                           action:@selector(onOpenMain:) keyEquivalent:@""];
    openItem.target = self;

    [menu addItem:[NSMenuItem separatorItem]];

    std::string enTitle = hoverdict::trFmtUtf8(
        lang, hoverdict::StrId::TrayEnabledFmt,
        hoverdict::macui::formatMacShortcut(cfg.shortcutVks),
        std::to_string(cfg.holdMs));
    NSMenuItem* enItem = [menu addItemWithTitle:hoverdict::macui::nsFromUtf8(enTitle)
                                         action:@selector(onToggleEnabled:) keyEquivalent:@""];
    enItem.state = cfg.enabled ? NSControlStateValueOn : NSControlStateValueOff;
    enItem.target = self;

    std::string snipTitle = cfg.paragraphShortcutVks.empty()
        ? std::string(hoverdict::trUtf8(lang, hoverdict::StrId::TrayTranslateRegion))
        : hoverdict::trFmtUtf8(lang, hoverdict::StrId::TrayTranslateRegionFmt,
                               hoverdict::macui::formatMacShortcut(cfg.paragraphShortcutVks));
    NSMenuItem* snipItem = [menu addItemWithTitle:hoverdict::macui::nsFromUtf8(snipTitle)
                                           action:@selector(onStartSnip:) keyEquivalent:@""];
    snipItem.target = self;

    NSMenuItem* autoReadItem = [menu addItemWithTitle:hoverdict::macui::nsFromUtf8(hoverdict::trUtf8(lang, hoverdict::StrId::TrayAutoRead))
                                               action:@selector(onToggleAutoRead:) keyEquivalent:@""];
    autoReadItem.state = cfg.autoReadOnHover ? NSControlStateValueOn : NSControlStateValueOff;
    autoReadItem.target = self;

    NSMenuItem* prevItem = [menu addItemWithTitle:hoverdict::macui::nsFromUtf8(hoverdict::trUtf8(lang, hoverdict::StrId::TrayPreviewPopup))
                                           action:@selector(onPreview:) keyEquivalent:@"p"];
    prevItem.target = self;

    [menu addItem:[NSMenuItem separatorItem]];

    NSMenuItem* setupItem = [menu addItemWithTitle:hoverdict::macui::nsFromUtf8(hoverdict::trUtf8(lang, hoverdict::StrId::TraySetupAndPerms))
                                            action:@selector(onOpenOnboarding:) keyEquivalent:@""];
    setupItem.target = self;

    NSMenuItem* setItem = [menu addItemWithTitle:hoverdict::macui::nsFromUtf8(hoverdict::trUtf8(lang, hoverdict::StrId::TraySettings))
                                          action:@selector(onOpenSettings:) keyEquivalent:@","];
    setItem.target = self;

    NSMenuItem* cfgItem = [menu addItemWithTitle:hoverdict::macui::nsFromUtf8(hoverdict::trUtf8(lang, hoverdict::StrId::TrayOpenConfig))
                                          action:@selector(onOpenConfig:) keyEquivalent:@""];
    cfgItem.target = self;

    [menu addItem:[NSMenuItem separatorItem]];

    NSMenuItem* quitItem = [menu addItemWithTitle:hoverdict::macui::nsFromUtf8(hoverdict::trUtf8(lang, hoverdict::StrId::TrayQuit))
                                           action:@selector(onQuit:) keyEquivalent:@"q"];
    quitItem.target = self;

    self.statusItem.menu = menu;
}

- (void)applicationWillTerminate:(NSNotification*)notification {
    (void)notification;
    if (self.healthTimer) {
        [self.healthTimer invalidate];
        self.healthTimer = nil;
    }
    [[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver:self];
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    if (self.controller) self.controller->shutdown();
}

- (void)applicationDidBecomeActive:(NSNotification*)notification {
    (void)notification;
    if (self.controller) self.controller->onAppDidBecomeActive();
}

- (BOOL)applicationShouldHandleReopen:(NSApplication*)sender hasVisibleWindows:(BOOL)flag {
    (void)sender; (void)flag;
    if (self.controller) self.controller->openMainWindow();
    return YES;
}

- (void)onSystemWakeOrDisplayChange:(NSNotification*)notification {
    (void)notification;
    if (self.controller) self.controller->onDisplayOrWakeChanged();
}

- (void)onWorkspaceAppOrSpaceChanged:(NSNotification*)notification {
    (void)notification;
    if (self.controller) self.controller->onWorkspaceAppOrSpaceChanged();
}

- (void)onOpenMain:(id)sender { (void)sender; if (self.controller) self.controller->openMainWindow(); }
- (void)onToggleEnabled:(id)sender { (void)sender; if (self.controller) self.controller->toggleEnabled(); }
- (void)onStartSnip:(id)sender { (void)sender; if (self.controller) self.controller->startSnipMode(); }
- (void)onToggleAutoRead:(id)sender { (void)sender; if (self.controller) self.controller->toggleAutoRead(); }
- (void)onPreview:(id)sender { (void)sender; if (self.controller) self.controller->triggerPreview(); }
- (void)onOpenOnboarding:(id)sender { (void)sender; if (self.controller) self.controller->openOnboarding(); }
- (void)onOpenSettings:(id)sender { (void)sender; if (self.controller) self.controller->openSettings(); }
- (void)onOpenConfig:(id)sender { (void)sender; if (self.controller) self.controller->openConfigFile(); }
- (void)onQuit:(id)sender { (void)sender; [NSApp terminate:nil]; }

@end

int main(int argc, const char* argv[]) {
    hoverdict::MacLaunchOptions opts{};
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--preview") == 0) opts.preview = true;
        else if (std::strcmp(argv[i], "--minimized") == 0) opts.cliMinimized = true;
        else if (std::strcmp(argv[i], "--show") == 0) opts.cliShow = true;
        else if (std::strcmp(argv[i], "--onboarding") == 0) opts.forceOnboarding = true;
        else if (std::strcmp(argv[i], "--settings") == 0) opts.forceSettings = true;
    }

    @autoreleasepool {
        NSApplication* app = [NSApplication sharedApplication];
        // Regular macOS app policy: appears properly in the Dock, Cmd+Tab, and native macOS top menu bar
        // while keeping the convenient H status item in the menu bar for instant global access.
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];

        hoverdict::MacHoverDictController controller;
        HoverDictAppDelegate* delegate = [[HoverDictAppDelegate alloc] init];
        delegate.controller = &controller;
        delegate.launchOpts = opts;
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
