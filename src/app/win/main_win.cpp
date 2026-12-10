#include "ai/ai_client.h"
#include "ai/http_client.h"
#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "app/app_types.h"
#include "app/lookup_orchestrator.h"
#include "audio/tts_engine.h"
#include "capture/win/screen_capture_win.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/i18n.h"
#include "common/latest_worker.h"
#include "common/log.h"
#include "common/startup.h"
#include "common/types.h"
#include "common/utf8.h"
#include "dict/dict_downloader.h"
#include "dict/dict_manager.h"
#include "input/hotkey_monitor.h"
#include "ocr/cjk_glyph_matcher.h"
#include "ocr/win/winrt_ocr.h"
#include "qa/win/qa_runner.h"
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
        popup_.setLookupCallback([this](const std::string& w) { return dictMgr_.lookup(w); });
        popup_.setStateCallback([this](bool vis, const RectI& card, const RectI& word,
                                       bool isNewShow, bool pinned, bool requireEnterBeforeAutoLeave) {
            hotkeys_.updatePopupState(vis, card, word, isNewShow, pinned, requireEnterBeforeAutoLeave);
        });

        MainWindow::Callbacks mcbs;
        mcbs.onOfflineLookup = [this](const std::string& w) { return dictMgr_.lookup(w); };
        mcbs.onAiQuery = [this](uint64_t reqId, const std::string& q) { enqueueMainAiQuery(reqId, q); };
        mcbs.onSpeak = [this](const std::string& t) { return tts_.speakAsync(t); };
        mcbs.onStopSpeak = [this]() { tts_.cancelPlayback(); };
        mcbs.onOpenSettings = [this]() { openSettings(); };
        mcbs.onOpenOnboarding = [this]() { openOnboarding(); };
        mcbs.onToggleHoverEnabled = [this]() { cfg_.enabled = !cfg_.enabled; applyNewConfig(cfg_); };
        mcbs.onPreviewPopup = [this]() { triggerPreviewCard(); };
        if (!mainWnd_.create(hInst_, cfg_, 0, std::move(mcbs))) { logErr("Failed to create MainWindow"); return false; }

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

        tray_.create(ctrlHwnd_);
        tray_.updateTooltip(cfg_);

        auto dispatchHookEvent = [this](const HookEvent& ev) {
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
        if (!hotkeys_.start(std::move(dispatchHookEvent), cfg_)) { logErr("Global hook installation failed"); return false; }

        enqueueBgDictLoad(cfg_.dictionaries);
        if (!isQaMode_) {
            bool launchAtStartup = cfg_.launchAtStartup;
            bgWorker_.submit([launchAtStartup](const std::atomic<bool>&) {
                std::string err;
                if (!syncStartupRegistration(launchAtStartup, false, &err)) {
                    logWarn("Failed to sync Windows startup registration: " + err);
                }
            });
        }

        const bool startMinimized = resolveStartMinimized(
            cfg_.startMinimized, opts.cliMinimized, opts.cliShow, opts.forceOnboarding);
        const bool showMainOnLaunch = !isQaMode_ && !startMinimized;

        auto st = formatPendingAiStatus(cfg_);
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
        lookup_.triggerPreviewCard([this](BoundedTaskWorker::Task fn) { bgWorker_.submit(std::move(fn)); });
    }

    int runQa(const std::wstring& outDir) {
        QaAppContext ctx{
            hInst_, ctrlHwnd_.load(std::memory_order_acquire), cfg_, initElapsedMs_,
            capture_, ocr_, cjkGlyphMatcher_, dictMgr_, popup_, wordHighlight_, mainWnd_, hotkeys_,
            settings_, onboarding_, localRuntime_, modelMgr_, dictDownloader_, lookup_,
            [this]() { return totalLoadedEntries(); },
            [this]() { triggerPreviewCard(); },
            [this]() { shutdown(); }
        };
        return runQaSuite(ctx, outDir);
    }

private:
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
        if (HWND h = ctrlHwnd_.load(std::memory_order_acquire)) PostMessageW(h, WM_APP_DRAIN_UI, 0, 0);
    }

    void drainUiEvents() {
        std::deque<UiEvent> batch;
        {
            std::lock_guard<std::mutex> lock(uiQueueMu_);
            batch.swap(uiQueue_);
        }
        for (auto& ev : batch) {
            switch (ev.kind) {
                case UiEvent::Kind::OfflineReady: lookup_.handleOfflineReady(std::move(ev.offline)); break;
                case UiEvent::Kind::LookupMissed: lookup_.handleLookupMissed(ev.requestId, ev.flag); break;
                case UiEvent::Kind::AiResult:     lookup_.handleAiResult(std::move(ev.ai)); break;
                case UiEvent::Kind::AiAlignments: lookup_.handleAiAlignments(ev.requestId, std::move(ev.alignments)); break;
                case UiEvent::Kind::AiDone:       lookup_.handleAiDone(ev.requestId, ev.flag, ev.text); break;
                case UiEvent::Kind::ParagraphStarted: lookup_.handleParagraphStarted(std::move(ev.paragraph)); break;
                case UiEvent::Kind::ParagraphChunk:   lookup_.handleParagraphChunk(ev.requestId, ev.text); break;
                case UiEvent::Kind::ParagraphDone:    lookup_.handleParagraphDone(ev.requestId, ev.flag, ev.extraText, ev.text); break;
                case UiEvent::Kind::MainAiResult:
                    if (ev.ai) mainWnd_.applyAiResult(ev.ai->requestId, ev.ai->result);
                    break;
                case UiEvent::Kind::AiStatus:     mainWnd_.setAiServerStatus(ev.text, ev.flag); break;
                case UiEvent::Kind::DictsLoaded:  mainWnd_.updateConfig(cfg_, ev.count); break;
                case UiEvent::Kind::TtsState:
                    popup_.setSpeaking(ev.requestId, ev.flag);
                    mainWnd_.setSpeaking(ev.requestId, ev.flag);
                    break;
            }
        }
    }

    void startWorkers() {
        shuttingDown_.store(false, std::memory_order_release);
        lookup_.start();
        mainAiWorker_.start([this](MainAiJob& job, const std::atomic<bool>& stop) {
            if (job.cancelFlag && job.cancelFlag->load(std::memory_order_acquire)) return;
            DictEntry initDict;
            const DictEntry* initDictPtr = nullptr;
            if (job.query.find(' ') == std::string::npos) {
                initDict = dictMgr_.lookup(job.query);
                initDictPtr = &initDict;
            }
            AiExplainResult res = AiClient::explainOrTranslateText(job.cfgSnap, job.query, job.cancelFlag.get(), initDictPtr);
            if (res.ok && res.hasSentence()) {
                augmentWordAlignmentsWithDict(res.sentence, res.translation,
                    [this](const std::string& w) { return dictMgr_.lookup(w); }, res.alignments);
            }
            if ((!job.cancelFlag || !job.cancelFlag->load(std::memory_order_acquire)) && !stop.load(std::memory_order_acquire)) {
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
        shuttingDown_.store(true, std::memory_order_release);
        cancelMainAi();
        localRuntime_.requestStop();
        cjkGlyphMatcher_.stop();
        lookup_.stop();
        mainAiWorker_.stop();
        bgWorker_.stop();
        runtimeWorker_.stop();
    }

    void enqueueRuntimeTask(BoundedTaskWorker::Task fn) {
        localRuntime_.requestStop();
        runtimeWorker_.submit(std::move(fn));
    }

    void enqueueBgDictLoad(const std::vector<std::string>& paths) {
        bgWorker_.submit([this, paths](const std::atomic<bool>& stop) {
            if (stop.load(std::memory_order_acquire)) return;
            dictMgr_.loadFromPaths(paths);
            if (stop.load(std::memory_order_acquire)) return;
            UiEvent ev;
            ev.kind = UiEvent::Kind::DictsLoaded;
            ev.count = totalLoadedEntries();
            postUiEvent(std::move(ev));

            // Warm up local CJK pixel-stroke glyph index asynchronously (disk-cached, non-blocking).
            auto cps = CjkGlyphMatcher::collectCodepoints([this](const std::string& w) {
                return dictMgr_.lookup(w).found;
            });
            if (!stop.load(std::memory_order_acquire)) {
                cjkGlyphMatcher_.warmupAsync(std::move(cps), CjkGlyphMatcher::defaultCachePath());
            }
        });
    }

    void startManagedAiOrProbe() {
        AppConfig snap = cfg_;
        const AiProvider prov = snap.ai.effectiveProvider();
        auto st = formatPendingAiStatus(snap);
        mainWnd_.setAiServerStatus(st.text, st.ready);

        if (prov == AiProvider::Off || prov == AiProvider::CloudApi) {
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
                    ev.text = srvLbl + " Offline (Check Settings)";
                } else if (mdLbl.empty()) {
                    ev.flag = false;
                    ev.text = srvLbl + " Online (No model set)";
                } else if (det.models.empty() && det.isOllama) {
                    ev.flag = false;
                    ev.text = srvLbl + " Online (No models pulled)";
                } else {
                    bool modelPresent = det.models.empty();
                    for (const auto& m : det.models) {
                        if (ollamaModelNameMatches(m, mdLbl)) { modelPresent = true; break; }
                    }
                    if (!modelPresent) {
                        ev.flag = false;
                        ev.text = srvLbl + " \xC2\xB7 Model '" + mdLbl + "' not found";
                    } else {
                        if (det.isOllama) {
                            probeOllamaModelCapabilities(snap.ai.externalEndpoint, mdLbl, snap.ai.externalApiKey, &stop);
                            if (snap.ai.effectiveIsSplit() && !stop.load(std::memory_order_acquire)) {
                                probeOllamaModelCapabilities(snap.ai.effectiveTranslateEndpoint(),
                                                             snap.ai.effectiveTranslateModel(),
                                                             snap.ai.effectiveTranslateApiKey(), &stop);
                            }
                        }
                        if (stop.load(std::memory_order_acquire)) return;
                        ev.flag = true;
                        ev.text = srvLbl + " \xC2\xB7 " + mdLbl + " (Ready)";
                    }
                }
                postUiEvent(std::move(ev));
            });
            return;
        }

        if (snap.ai.managedLlama.autoStart || snap.ai.managedLlama.translateAutoStart) {
            ManagedLlamaConfig mlCfg = snap.ai.managedLlama;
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

    size_t totalLoadedEntries() const {
        size_t total = 0;
        for (const auto& info : dictMgr_.loadedInfo()) total += info.entries;
        return total;
    }

    void openOnboarding() {
        onboarding_.show(hInst_, cfg_, &dictDownloader_, &modelMgr_,
                         [this](const AppConfig& updatedCfg, bool openSettingsAfter) {
                             applyNewConfig(updatedCfg);
                             mainWnd_.showAndFocus();
                             if (openSettingsAfter) openSettings();
                         });
    }

    void openSettings() {
        HWND owner = mainWnd_.isVisible() ? mainWnd_.hwnd() : ctrlHwnd_.load(std::memory_order_acquire);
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
            hInst_, owner, cfg_, &modelMgr_,
            [this, activeModels](const AppConfig& c) { applyNewConfig(c); activeModels->update(c); },
            [this, activeModels](const InstalledModel& m) { if (activeModels->matches(m)) localRuntime_.stopManagedLlama(); },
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
        httpResetConnectionPool();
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

    void cancelMainAi() {
        std::lock_guard<std::mutex> lock(mainCancelMu_);
        if (mainCancel_) mainCancel_->store(true, std::memory_order_release);
    }

    void enqueueMainAiQuery(uint64_t reqId, const std::string& query) {
        auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
        {
            std::lock_guard<std::mutex> lock(mainCancelMu_);
            if (mainCancel_) mainCancel_->store(true, std::memory_order_release);
            mainCancel_ = cancelFlag;
        }
        mainAiWorker_.submit(MainAiJob{ reqId, query, cfg_, std::move(cancelFlag) });
    }

    void applyNewConfig(const AppConfig& newCfg) {
        bool dictsChanged = (newCfg.dictionaries != cfg_.dictionaries);
        bool aiChanged = (newCfg.ai != cfg_.ai);
        bool startupChanged = (newCfg.launchAtStartup != cfg_.launchAtStartup);
        cfg_ = newCfg;

        hotkeys_.updateConfig(cfg_);
        if (!cfg_.highlightPickedWord) wordHighlight_.hideImmediate();
        tts_.updateConfig(cfg_.ttsAccent, cfg_.ttsVoiceHint);
        tray_.updateTooltip(cfg_);
        mainWnd_.updateConfig(cfg_, totalLoadedEntries());

        AppConfig cfgToSave = cfg_;
        std::wstring cfgPath = configPath_;
        bool shouldSyncStartup = startupChanged && !isQaMode_;
        bgWorker_.submit([cfgPath, cfgToSave, shouldSyncStartup](const std::atomic<bool>&) {
            saveConfig(cfgPath, cfgToSave);
            if (shouldSyncStartup) {
                std::string err;
                if (!syncStartupRegistration(cfgToSave.launchAtStartup, true, &err)) {
                    logWarn("Failed to update Windows startup registration: " + err);
                }
            }
        });
        if (dictsChanged) enqueueBgDictLoad(cfg_.dictionaries);
        if (aiChanged) startManagedAiOrProbe();
    }

    void resetDisplayAndHooks(const char* reason) {
        logInfo(reason);
        capture_.invalidate();
        popup_.handleDisplayOrDpiChange();
        wordHighlight_.handleDisplayOrDpiChange();
        regionOverlay_.handleDisplayOrDpiChange();
        hotkeys_.resetAndReinstall();
    }

    void triggerParagraphRegion(const RectI& regionRect) {
        regionOverlay_.hideImmediate();
        lookup_.startParagraphTranslate(regionRect);
    }

    void startRegionSnipMode() {
        lookup_.cancelActive();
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
                    lookup_.cancelActive();
                    popup_.hide();
                    wordHighlight_.hideImmediate();
                    regionOverlay_.hideImmediate();
                    hotkeys_.resetKeyState();
                }
                return 0;

            case WM_APP_SHOW_MAIN:     mainWnd_.showAndFocus(); return 0;
            case WM_APP_DEFERRED_BOOT: if (!shuttingDown_.load(std::memory_order_acquire)) startManagedAiOrProbe(); return 0;
            case WM_APP_DRAIN_UI:      drainUiEvents(); return 0;

            case WM_APP_HOOK_PREFETCH:
                lookup_.beginPrefetchAt(static_cast<int>(static_cast<intptr_t>(wParam)),
                                        static_cast<int>(static_cast<intptr_t>(lParam)));
                return 0;
            case WM_APP_HOOK_CANCEL_PREFETCH: lookup_.cancelPrefetch(); return 0;
            case WM_APP_HOOK_TRIGGER:
                lookup_.onHoldTriggeredAt(static_cast<int>(static_cast<intptr_t>(wParam)),
                                          static_cast<int>(static_cast<intptr_t>(lParam)));
                return 0;
            case WM_APP_HOOK_DISMISS:
                lookup_.onPopupDismissed(static_cast<DismissReason>(wParam) == DismissReason::Escape);
                return 0;
            case WM_APP_HOOK_WHEEL:
                popup_.handleWheelDelta(static_cast<int>(static_cast<intptr_t>(wParam)));
                return 0;
            case WM_APP_HOOK_REGION_UPDATE: {
                if (regionOverlay_.isSnipActive()) regionOverlay_.hideImmediate();
                regionOverlay_.updateDragRect(unpackHookRect(wParam, lParam), ui::resolveDarkTheme(cfg_.theme));
                return 0;
            }
            case WM_APP_HOOK_REGION_CANCEL:
                regionOverlay_.hideImmediate();
                return 0;
            case WM_APP_HOOK_REGION_COMMIT:
                triggerParagraphRegion(unpackHookRect(wParam, lParam));
                return 0;
            case WM_APP_HOOK_SNIP_START:
                startRegionSnipMode();
                return 0;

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
                            AppConfig next = cfg_;
                            next.dictionaries.insert(next.dictionaries.begin(), std::move(p));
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
    double initElapsedMs_ = 0.0;
    bool isQaMode_ = false;
    bool shutdownDone_ = false;

    ScreenCapture capture_;
    WinrtOcrEngine ocr_;
    CjkGlyphMatcher cjkGlyphMatcher_;
    DictManager dictMgr_;
    TtsEngine tts_;
    PopupWindow popup_;
    WordHighlightOverlay wordHighlight_;
    RegionSelectionOverlay regionOverlay_;
    MainWindow mainWnd_;
    HotkeyMonitor hotkeys_;
    TrayIcon tray_;
    SettingsWindow settings_;
    OnboardingWindow onboarding_;
    LocalRuntimeManager localRuntime_;
    ModelManager modelMgr_;
    DictDownloader dictDownloader_;
    LookupOrchestrator lookup_;

    std::mutex uiQueueMu_;
    std::deque<UiEvent> uiQueue_;

    std::atomic<bool> shuttingDown_{ false };
    LatestSlotWorker<MainAiJob> mainAiWorker_;
    BoundedTaskWorker bgWorker_{ 32 };
    LatestSlotWorker<BoundedTaskWorker::Task> runtimeWorker_;
    std::mutex mainCancelMu_;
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
