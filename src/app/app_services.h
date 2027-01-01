#pragma once

#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "app/app_types.h"
#include "app/lookup_history.h"
#include "app/lookup_orchestrator.h"
#include "caption/caption_orchestrator.h"
#include "common/cancel_signal.h"
#include "common/latest_worker.h"
#include "common/types.h"
#include "common/updater.h"
#include "dict/dict_downloader.h"
#include "dict/dict_manager.h"
#include "input/hotkey_events.h"
#include "ocr/cjk_glyph_matcher.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace hoverdict {

// Thread-safe tracker used by Settings on both macOS and Windows to stop managed llama-server
// before deleting an active model file.
class ActiveModelsGuard {
public:
    void update(const AppConfig& cfg);
    bool matches(const InstalledModel& model) const;

private:
    mutable std::mutex mu_;
    std::string primPath_;
    std::string transPath_;
    std::string visId_;
    std::string transId_;
    std::string speechId_;
    std::string ttsId_;
};

// Defers Main Window history pill-rail updates while the hover popup is open (or while the
// word highlight is fading out over an empty-rail Main Window) so the welcome demo never shifts.
class HistoryUiSyncGate {
public:
    void setPopupVisible(bool visible) { popupVisible_ = visible; }
    bool isPopupVisible() const { return popupVisible_; }

    bool requestUpdate(uint64_t id, bool scrollToStart, bool mainVisible,
                       bool historyRailVisible, bool wordHighlightVisible) {
        const bool wouldShiftUnderHighlight =
            mainVisible && !historyRailVisible && wordHighlightVisible;
        if (popupVisible_ || wouldShiftUnderHighlight) {
            pending_ = true;
            pendingId_ = id;
            if (scrollToStart) pendingScrollStart_ = true;
            return false;
        }
        return true;
    }

    bool takePendingIfReady(bool mainVisible, bool historyRailVisible, bool wordHighlightVisible,
                            uint64_t& outId, bool& outScrollToStart) {
        if (!pending_ || popupVisible_) return false;
        if (mainVisible && !historyRailVisible && wordHighlightVisible) return false;
        outId = pendingId_;
        outScrollToStart = pendingScrollStart_;
        pending_ = false;
        pendingId_ = 0;
        pendingScrollStart_ = false;
        return true;
    }

private:
    bool popupVisible_ = false;
    bool pending_ = false;
    uint64_t pendingId_ = 0;
    bool pendingScrollStart_ = false;
};

// Shared localized AI status formatter (used on launch, config changes, and probing on all platforms).
AiStatusLabel formatLocalizedAiStatus(const AppConfig& cfg);
std::string formatStandbyAiStatus(const AppConfig& cfg);

// Self-heals BuiltinLocal config when a model exists in models/ while modelPath is empty/missing.
// Returns true if `cfg` was updated (caller should persist config).
bool autoBindInstalledLocalModelIfNeeded(AppConfig& cfg, ModelManager& modelMgr);

using UiEventSink = std::function<void(UiEvent)>;

// Cross-platform application services core shared by macOS (`main_mac.mm`) and Windows (`main_win.cpp`):
// owns dictionary manager, lookup orchestrator, lookup history, model/dict downloaders,
// managed llama-server lifecycle + crash recovery, background workers, and UI/Hook event routing.
class AppServices {
public:
    struct UiDispatchCallbacks {
        std::function<void(uint64_t reqId, const AiExplainResult& res,
                           const DictEntry* correctedDict, uint64_t resolvedHistoryId)> onMainAiResult;
        std::function<void(const std::string& text, bool ready)> onAiStatus;
        std::function<void(size_t dictCount, bool hasSystemDict)> onDictsLoaded;
        std::function<void(uint64_t gen, bool speaking)> onTtsState;
        std::function<void()> onCaptionUpdated;
    };

    struct HookDispatchCallbacks {
        std::function<void(int wheelDelta)> onWheel;
        std::function<void(const RectI& rect, bool isDark)> onRegionUpdate;
        std::function<void(const RectI& rect)> onRegionCommit;
        std::function<void()> onRegionCancel;
        std::function<void()> onSnipStart;
        std::function<void()> onCaptionToggle;
    };

    using HistoryUpdatedFn = std::function<void(uint64_t itemId, bool scrollToStart)>;

    AppServices() = default;
    ~AppServices();

    AppServices(const AppServices&) = delete;
    AppServices& operator=(const AppServices&) = delete;

    // Connects platform capture/OCR/UI presenters to the shared LookupOrchestrator + history store.
    void attachOrchestrator(IScreenCapture* capture,
                            IOcrEngine* ocr,
                            IPopupPresenter* popup,
                            IWordHighlightPresenter* wordHighlight,
                            AppConfig* cfg,
                            UiEventSink postUiEvent,
                            HistoryUpdatedFn onHistoryUpdated,
                            std::function<bool(int, int, OcrHit&)> resolveDirectHit = {},
                            std::function<void(bool)> onCaptionHoverFreeze = {});

    void startWorkers();
    void stopWorkers();
    void shutdownCore(bool persistHistory);

    // History & config persistence (coalesced LatestSlotWorkers with deterministic flush on shutdown)
    void setHistoryEnabled(bool enabled);
    bool isHistoryEnabled() const { return historyEnabled_; }
    void initHistoryPath(std::string pathUtf8, bool loadExisting = true);
    void saveHistoryAsync();
    void saveConfigAsync(const std::string& pathUtf8, const AppConfig& cfg);
    void saveConfigAsync(const std::wstring& pathW, const AppConfig& cfg);
    uint64_t recordManualSearch(uint64_t reqId, const std::string& query, bool isSentence,
                                const DictEntry* dict, const std::string& targetLang);
    void bindManualAiToItem(uint64_t reqId, uint64_t itemId);
    void deleteHistoryItem(uint64_t id);
    void clearHistory();

    // Dictionary loading + CJK pixel-stroke glyph warmup
    size_t totalLoadedEntries() const;
    void enqueueBgDictLoad(const std::vector<std::string>& paths,
                           bool useSystemDict = false,
                           const std::string& ttsAccent = "us",
                           bool firstMatchOnly = false);

    // Manual main-window AI search worker
    void cancelMainAi();
    void enqueueMainAiQuery(uint64_t reqId, const std::string& query, const AppConfig& cfg);

    // Managed local llama-server / external local probe + standby & 3-attempt crash recovery
    void enqueueRuntimeTask(BoundedTaskWorker::Task fn);
    void startManagedAiOrProbe(const AppConfig& cfg,
                               bool isAutoRecovery,
                               const std::function<void(const std::string&, bool)>& onImmediateStatus);
    bool tryRecoverUnexpectedLlamaDeath(const AppConfig& cfg,
                                        const std::function<void(const std::string&, bool)>& onStatus);
    bool suspendManagedLlamaForStandby(const AppConfig& cfg,
                                       const std::function<void(const std::string&, bool)>& onStatus);
    bool checkIdleManagedLlamaUnload(const AppConfig& cfg,
                                     const std::function<void(const std::string&, bool)>& onStatus,
                                     uint64_t idleTimeoutMs = LocalRuntimeManager::kDefaultIdleUnloadMs);
    uint64_t nextIdleUnloadDeadlineMs(const AppConfig& cfg,
                                      uint64_t nowMs = 0,
                                      uint64_t idleTimeoutMs = LocalRuntimeManager::kDefaultIdleUnloadMs) const;
    bool prepareLocalAiForRequest(const AppConfig& cfg,
                                  const std::atomic<bool>* cancelFlag,
                                  std::shared_ptr<void>& outGuard,
                                  std::string& outError);
    AiStatusLabel formatCurrentAiStatus(const AppConfig& cfg) const;

    // Unified UI/Hook event routers
    void dispatchUiEvent(UiEvent ev, const AppConfig& cfg, const UiDispatchCallbacks& cbs);
    void dispatchHookEvent(const HookEvent& ev, const AppConfig& cfg, const HookDispatchCallbacks& cbs);

    // Direct accessors for platform UI / Windows QA harness
    CjkGlyphMatcher& cjkGlyphMatcher() { return cjkGlyphMatcher_; }
    DictManager& dictMgr() { return dictMgr_; }
    const DictManager& dictMgr() const { return dictMgr_; }
    ModelManager& modelMgr() { return modelMgr_; }
    DictDownloader& dictDownloader() { return dictDownloader_; }
    UpdateManager& updateMgr() { return updateMgr_; }
    LocalRuntimeManager& localRuntime() { return localRuntime_; }
    const LocalRuntimeManager& localRuntime() const { return localRuntime_; }
    LookupHistoryStore& history() { return history_; }
    LookupOrchestrator& lookup() { return lookup_; }
    CaptionOrchestrator& caption() { return caption_; }
    const CaptionOrchestrator& caption() const { return caption_; }
    BoundedTaskWorker& bgWorker() { return bgWorker_; }

private:
    struct MainAiJob {
        uint64_t reqId = 0;
        std::string query;
        AppConfig cfgSnap;
        std::shared_ptr<std::atomic<bool>> cancelFlag;
    };

    void emitUiEvent(UiEvent ev);

    std::string historyPath_;
    bool historyEnabled_ = true;
    std::atomic<bool> shuttingDown_{ false };
    UiEventSink postUiEvent_;
    HistoryUpdatedFn onHistoryUpdated_;
    int localAiCrashRecoverCount_ = 0;
    uint64_t lastLocalAiRecoverMs_ = 0;

    CjkGlyphMatcher cjkGlyphMatcher_;
    DictManager dictMgr_;
    ModelManager modelMgr_;
    DictDownloader dictDownloader_;
    UpdateManager updateMgr_;
    LocalRuntimeManager localRuntime_;
    LookupHistoryStore history_;
    LookupOrchestrator lookup_;
    CaptionOrchestrator caption_;

    struct HistorySaveJob {
        std::string path;
        std::vector<LookupHistoryItem> items;
    };

    struct ConfigSaveJob {
        std::string pathUtf8;
        std::wstring pathW;
        AppConfig cfg;
    };

    void applyPendingAsyncHistoryLoadOnUiThread();

    std::atomic<uint64_t> historyToggleGen_{ 0 };
    std::mutex asyncHistoryLoadMu_;
    uint64_t completedHistoryGen_ = 0;
    std::unique_ptr<LookupHistoryStore> completedHistoryLoad_;

    LatestSlotWorker<MainAiJob> mainAiWorker_;
    LatestSlotWorker<HistorySaveJob> historySaveWorker_;
    LatestSlotWorker<ConfigSaveJob> configSaveWorker_;
    LatestCancelSlot mainCancelSlot_;
    BoundedTaskWorker bgWorker_{ 32 };
    LatestSlotWorker<BoundedTaskWorker::Task> runtimeWorker_;
};

} // namespace hoverdict
