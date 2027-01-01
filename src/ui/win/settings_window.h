#pragma once

#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "audio/tts_engine.h"
#include "common/i18n.h"
#include "common/types.h"
#include "common/updater.h"
#include "dict/dict_downloader.h"
#include "platform/platform.h"
#include "platform/win/window_driver_win.h"
#include "platform/win/win32_window_utils.h"
#include "ui/win/d2d_widgets.h"
#include "ui/win/settings/settings_widgets.h"
#include "ui/win/tray_icon.h"
#include "ui/win/window_chrome.h"

#include <windows.h>

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace hoverdict {

namespace settings_ui {
constexpr UINT WM_APP_SETTINGS_ASYNC = WM_APP + 52;
}

class ModelLibraryDialog;
class DictCatalogDialog;

class SettingsWindow {
public:
    using ApplyCallback = std::function<void(const AppConfig& newCfg)>;
    // Called right before deleting a model's files so HoverDictApp can stop llama-server file locks
    using BeforeDeleteCallback = std::function<void(const InstalledModel& model)>;
    using OpenOnboardingCallback = std::function<void()>;
    using ApplyUpdateRestartCallback = std::function<void()>;
    using PreviewTtsCallback = std::function<uint64_t(const TtsPreviewRequest&, TtsEngine::PreviewCallback)>;
    using CancelPreviewTtsCallback = std::function<void()>;

    SettingsWindow();
    ~SettingsWindow();

    void setTtsPreviewCallbacks(PreviewTtsCallback onPreview, CancelPreviewTtsCallback onCancel);

    void show(HINSTANCE hInst,
              HWND owner,
              const AppConfig& currentCfg,
              ModelManager* modelMgr,
              ApplyCallback onApply,
              BeforeDeleteCallback onBeforeDelete = nullptr,
              DictDownloader* dictDownloader = nullptr,
              OpenOnboardingCallback onOpenOnboarding = nullptr,
              UpdateManager* updateMgr = nullptr,
              ApplyUpdateRestartCallback onApplyUpdateAndRestart = nullptr,
              int initialTab = -1);
    void close();
    void syncRuntimeState(const AppConfig& liveCfg);
    void waitForBackgroundTasks();
    bool isOpen() const { return hwnd_ != nullptr; }
    HWND hwnd() const { return hwnd_; }
    float dpiScale() const { return dpiScale_; }
    HWND modelLibraryDialogHwnd() const;
    float modelLibraryDialogDpiScaleForQa() const;
    HWND dictCatalogDialogHwnd() const;

    // For QA automation / navigation
    void selectTab(int tabIndex);
    void selectProviderForQa(int providerIndex);
    void selectCloudModeForQa(int modeIndex);
    void openVoiceDropdownForQa();
    void openGeminiTransDropdownForQa();
    HWND dropdownHwndForQa() const { return dropdown_.isOpen() ? dropdown_.hwnd() : nullptr; }
    bool dropdownUnselectedClientPtForQa(POINT& outPt) const {
        return dropdown_.itemSelectClientPointPx(dropdown_.firstUnselectedIndex(), outPt);
    }
    bool isCloudApiKeyVisibleForQa() const { return editHost_.isFieldVisible(edCloudApiKey_); }
    bool isCloudApiKeyNativeFocusedForQa() const {
        return edCloudApiKey_ && IsWindowVisible(edCloudApiKey_) != FALSE && GetFocus() == edCloudApiKey_;
    }
    bool cloudApiKeyCenterClientPtForQa(POINT& outPt) const {
        if (!hwnd_ || aiLay_.fCloudApiKey.control.empty()) return false;
        const float effY = scroll_.snappedDip(dpiScale_);
        const float cx = (aiLay_.fCloudApiKey.control.left + aiLay_.fCloudApiKey.control.right) * 0.5f;
        const float cy = (aiLay_.fCloudApiKey.control.top + aiLay_.fCloudApiKey.control.bottom) * 0.5f - effY;
        if (cy <= 82.0f || cy >= clientH_ - 66.0f) return false;
        outPt = { static_cast<LONG>(std::round(cx * dpiScale_)), static_cast<LONG>(std::round(cy * dpiScale_)) };
        return true;
    }
    bool isCurrentTabLayoutCleanForQa() const;
    AppConfig draftConfigForQa() const { return buildDraftConfig(); }
    void openModelLibraryModalForQa(bool open);
    void selectModelLibrarySubTabForQa(int subTab);
    void openDictCatalogModalForQa(bool open);
    bool hasPendingChanges() const;
    bool clickSaveForQa();
    void toggleAutoReadForQa();
    void toggleLaunchAtStartupForQa();
    void toggleStartMinimizedForQa();
    void toggleHistoryEnabledForQa();

private:
    enum class Tab { General = 0, Languages = 1, AiSetup = 2, Dictionaries = 3, About = 4 };
    enum class DropdownKind {
        None = 0, VisionModel = 1, TranslateModel = 2, Shortcut = 3,
        TargetLang = 4, UiLang = 5, ParaDrag = 6, ParaShortcut = 7, TouchpadGesture = 8,
        SpeechModel = 9, CaptionShortcut = 10, TtsModel = 11, GeminiTransModel = 12,
        TtsVoice = 13, TtsSpeed = 14, TtsStyle = 15
    };

    struct ClickTarget {
        int kind = 0;
        int index = -1;
        std::string strArg;
        RectF rect{};
        bool sticky = false;
    };

    struct DictItem {
        std::string path;
        uint64_t sizeBytes = 0;
    };

    struct AsyncMsg {
        enum class Type {
            AutoDetectExternal, TestConn, HwProbe,
            DownloadUpdate, DictDownloadUpdate, ModelDeleted, UpdateState, StorageScan,
            SystemVoicesLoaded, GeminiVoicesLoaded, VoicePreviewState
        } type = Type::TestConn;

        bool ok = false;
        bool hasModelScan = false;
        bool hasDictSizes = false;
        bool previewPlaying = false;
        bool previewLoading = false;
        int connTarget = 0; // 0=builtin, 1=external, 2=cloud
        uint64_t reqGen = 0;
        uint64_t previewGen = 0;
        std::string text;
        std::string endpoint;
        std::string suggestedModel;
        std::string suggestedAsrModel;
        std::string suggestedTtsModel;
        std::string geminiVoicesCacheKey;
        HardwareAccelInventory hwInv;
        DownloadStateSnapshot dlSnap;
        DictDownloadSnapshot dictDlSnap;
        UpdateSnapshot updateSnap;
        settings_ui::InstalledModelScanResult modelScan;
        std::unordered_map<std::string, uint64_t> dictSizes;
        std::vector<SystemTtsVoiceInfo> systemVoices;
        std::vector<TtsVoiceOption> geminiVoices;
    };

    struct LayoutMetrics {
        float contentX = 0.0f, cardLeft = 0.0f, cardW = 0.0f;
        float ix = 0.0f, innerW = 0.0f, footerTop = 0.0f;
    };

    struct VoiceBarLayout {
        ui::LabeledField picker{};
        RectF previewBtn{};
        RectF presetsBtn{};
        ui::LabeledField fSpeedPicker{};
        ui::LabeledField fStylePicker{};
        ui::LabeledField fPitchField{};
    };

    struct AiLayout {
        RectF effectiveBanner{}, providerCard{}, provSecHdr{}, providerTiles[4]{};
        RectF configCard{}, cfgSecHdr{}, modelLibBox{}, modelLibBtn{}, autoRuntimeLine{}, offlineDesc{};
        RectF cloudServiceLbl{}, cloudOfficialCard{}, ttsEngineRow{}, ttsCloudHint{};
        RectF extAsrEngineRow{}, extTtsEngineRow{};
        ui::LabeledField fVisionPicker{}, fTranslatePicker{}, fSpeechPicker{}, fTtsPicker{};
        ui::LabeledField fExtEndpoint{}, fExtModel{}, fExtTransEp{}, fExtTransModel{}, fExtApiKey{};
        ui::LabeledField fExtAsrEp{}, fExtAsrModel{}, fExtTtsEp{}, fExtTtsModel{}, fExtTtsVoice{};
        ui::LabeledField fCloudEndpoint{}, fCloudModel{}, fCloudApiKey{}, fGeminiTransPicker{};
        ui::LabeledField fCloudTransModel{}, fCloudDecisionModel{};
        ui::LabeledField fTtsCloudModel{}, fTtsCloudVoice{};
        VoiceBarLayout voiceBar{};
    };

    struct GeneralLayout {
        RectF card1{}, sec1{}, cardPara{}, secPara{}, paraNote{};
        RectF cardAppear{}, secAppear{}, themeRow{}, capTransFontRow{}, capTransBgRow{};
        RectF cardStartup{}, secStartup{}, setupGuideBtn{};
        ui::LabeledField fTouchpadGesture{}, fShortcut{}, fHoldMs{}, fParaDrag{}, fParaShortcut{}, fCaptionShortcut{};
    };

    struct LanguagesLayout {
        RectF cardDisplay{}, secDisplay{}, uiLangRow{}, uiLangBtn{}, targetLangRow{}, targetLangBtn{};
        RectF cardLookup{}, secLookup{}, sourceLangsHint{};
        RectF cardTts{}, secTts{}, ttsAccentRow{}, ttsManagedHint{};
        VoiceBarLayout voiceBar{};
    };

    struct DictLayout {
        RectF card{}, sec1{}, matchModeRow{}, box{};
    };

    struct AboutLayout {
        RectF cardVer{}, secVer{}, iconRect{}, titleRect{}, metaRect{}, statusRect{}, progressArea{};
        RectF cardLog{}, secLog{}, logBox{}, logTextRect{};
        std::wstring changelogText;
    };

    // Win32 window plumbing & dialogs (settings_window.cpp)
    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    void updateThemeVisuals();
    void createEditControls();
    void updateEditCueBanners();
    void updateCloudApiKeyCue();
    void destroyEditControls();
    void relayoutAndRepaint();
    bool tickAnimation(const ui::FrameTime& ft);
    void releaseIdleResources();
    void openModelLibraryDialog();
    void onModelsChangedFromLibrary(const std::string& deletedModelId);
    void openDictCatalogDialog();
    void closeAllChildDialogs();
    void handleClickTarget(const ClickTarget& ct);

    // Chrome, layout & dropdown (settings_chrome.cpp)
    LayoutMetrics computeMetrics() const;
    void computeLayout();
    void positionNativeEdits();
    void renderToDC(HDC targetDc);
    void renderSidebar(const ui::UiPainter& p) const;
    void renderHeader(const ui::UiPainter& p, const LayoutMetrics& m) const;
    void renderFooter(const ui::UiPainter& p, const LayoutMetrics& m) const;
    void openDropdown(DropdownKind kind, const RectF& anchorDocRect);
    void closeDropdown();
    void handleDropdownPick(int idx);

    // Target & measurement helpers
    void addTarget(int kind, const RectF& r, bool sticky = false, int idx = -1, std::string arg = {});
    bool isTargetEnabled(const ClickTarget& ct) const;
    bool isTargetHovered(int kind, int idx = -1, const std::string& arg = "") const;
    std::vector<ui::SegmentItem> collectSegments(int actionKind, int count) const;
    float measureBtnW(const std::wstring& s, float minW = 80.0f, float padX = 16.0f) const {
        return surface_.measureButtonW(s, minW, padX);
    }
    float measureBtnW(StrId sid, float minW = 80.0f, float padX = 16.0f) const {
        return surface_.measureButtonW(trW(uiLang_, sid), minW, padX);
    }
    bool isDropdownOpen(DropdownKind kind) const {
        return dropdown_.isOpen() && dropdown_.tag() == static_cast<int>(kind);
    }

    // Tab layout / render / actions
    float layoutGeneralTab(const LayoutMetrics& m, float y);
    void renderGeneralTab(const ui::UiPainter& p, const LayoutMetrics& m) const;
    float layoutLanguagesTab(const LayoutMetrics& m, float y);
    void renderLanguagesTab(const ui::UiPainter& p, const LayoutMetrics& m) const;
    float layoutAiSetupTab(const LayoutMetrics& m, float y);
    void renderAiSetupTab(const ui::UiPainter& p, const LayoutMetrics& m) const;
    bool handleAiSetupAction(const ClickTarget& ct);
    float layoutDictionariesTab(const LayoutMetrics& m, float y);
    void renderDictionariesTab(const ui::UiPainter& p, const LayoutMetrics& m) const;
    bool handleGeneralLangOrDictAction(const ClickTarget& ct);
    float layoutAboutTab(const LayoutMetrics& m, float y);
    void renderAboutTab(const ui::UiPainter& p, const LayoutMetrics& m) const;
    bool handleAboutAction(const ClickTarget& ct);

    // Config & draft state (settings_config.cpp)
    void populateFromConfig(const AppConfig& cfg);
    void refreshInstalledModels();
    bool addDictionaryPath(const std::string& rawPath);
    std::vector<std::string> dictPaths() const;
    void syncEditToWorkingConfig(int editId);
    void syncExternalEditsFromConfig();
    void syncCloudEditsFromConfig();
    void applyBuiltinSelectionToWorkingConfig();
    AppConfig buildDraftConfig() const;
    AppConfig buildFinalConfig();
    const InstalledModel* findInstalledById(const std::string& id) const;
    std::wstring describeActiveTtsEngineW() const;
    std::string describePipelineUtf8(const AppConfig& cfg, bool isDraft = false) const;
    std::string currentSelectedPipelineUtf8() const;
    bool hasPendingAiChanges() const;
    void invalidateDirtyCache() { dirtyCacheValid_ = false; }
    void ensureDirtyCache() const;
    bool computeHasPendingAiChanges(const AppConfig& draft) const;
    bool computeHasPendingChanges(const AppConfig& draft, bool pendingAi) const;
    const std::wstring& savedPipelineSummaryW() const { ensureDirtyCache(); return cachedSavedPipelineW_; }
    const std::wstring& selectedPipelineSummaryW() const { ensureDirtyCache(); return cachedSelectedPipelineW_; }
    bool isOfficialCloudTtsAuto() const {
        return activeProvider_ == AiProvider::CloudApi && cloudApiMode_ != CloudApiMode::Custom;
    }

    // Voice selector & trial demo playback (settings_voice_picker.cpp)
    TtsVoicePlatform activeVoicePlatform() const;
    std::vector<TtsVoiceOption> currentPlatformVoiceOptions(TtsVoicePlatform plat) const;
    std::wstring localizedVoicePlatformLabelW(TtsVoicePlatform plat) const;
    std::wstring localizedVoiceDisplayTitleW(TtsVoicePlatform plat, const TtsVoiceOption& opt) const;
    std::wstring localizedTtsStyleLabelW(const std::string& styleKey) const;
    std::string resolvedDemoLangForVoice(TtsVoicePlatform plat, const std::string& voiceId) const;
    void startSystemVoicesScan();
    void startGeminiVoicesFetchIfNeeded();
    void openVoiceDropdown(const RectF& anchorDocRect);
    void openTtsSpeedDropdown(const RectF& anchorDocRect);
    void openTtsStyleDropdown(const RectF& anchorDocRect);
    void handleVoiceDropdownHit(const settings_ui::DropdownHit& hit);
    void handleTtsPitchSelect(int pitchIdx);
    void toggleVoicePreview(const std::string& overrideVoiceId = {}, bool useOverride = false);
    void stopVoicePreview();
    void syncVoiceDropdownState();
    void handleVoicePreviewAsyncMsg(const AsyncMsg& m);
    void layoutVoiceSelectorRow(ui::VStack& body, VoiceBarLayout& out, bool showCustomInput,
                                ui::LabeledField* customEditField, float gapBefore = ui::kSpaceSM);
    void renderVoiceSelectorRow(const ui::UiPainter& p, const VoiceBarLayout& lay,
                                bool showCustomInput, const ui::LabeledField* customEditField,
                                HWND customEditHwnd) const;

    // Background async operations (settings_async.cpp)
    void rebindModelManagerObserver();
    void rebindDictDownloaderObserver();
    void rebindUpdateManagerObserver();
    void detachAllObservers();
    void startHardwareProbe();
    void startStorageScan(bool scanModels, bool scanDictSizes);
    void triggerExternalAutoDetect();
    void triggerProviderTestConnection();
    void drainAsyncMailbox();

    HWND hwnd_ = nullptr;
    HINSTANCE hInst_ = nullptr;
    AppIconHandles appIcons_;
    settings_ui::NativeEditHost editHost_;
    ui::CustomWindowChrome chrome_{ 40.0f };
    bool trackingMouseLeave_ = false;

    ModelManager* modelMgr_ = nullptr;
    std::unique_ptr<ModelManager> ownedModelMgr_;
    DictDownloader* dictDownloader_ = nullptr;
    DictDownloadSnapshot dictDlSnap_;
    UpdateManager* updateMgr_ = nullptr;
    UpdateSnapshot updateSnap_;
    uint64_t modelObsToken_ = 0;
    uint64_t dictObsToken_ = 0;
    uint64_t updateObsToken_ = 0;
    LatestCancelSlot aiTestSlot_;
    std::shared_ptr<settings_ui::AsyncMailbox<AsyncMsg>> mailbox_;
    settings_ui::JoinableTaskGroup asyncTasks_;

    std::unique_ptr<ModelLibraryDialog> modelLibDlg_;
    std::unique_ptr<DictCatalogDialog> dictDlg_;

    AppConfig savedCfg_, workingCfg_;
    UiLang uiLang_ = UiLang::En;
    ApplyCallback onApply_;
    BeforeDeleteCallback onBeforeDelete_;
    OpenOnboardingCallback onOpenOnboarding_;
    ApplyUpdateRestartCallback onApplyUpdateAndRestart_;
    PreviewTtsCallback onPreviewTts_;
    CancelPreviewTtsCallback onCancelPreviewTts_;

    std::vector<SystemTtsVoiceInfo> osSystemVoices_;
    bool osSystemVoicesLoaded_ = false;
    bool osSystemVoicesScanning_ = false;
    std::vector<TtsVoiceOption> geminiDiscoveredVoices_;
    std::string geminiVoicesCacheKey_;
    std::string activeDemoLangCode_;
    uint64_t activePreviewGen_ = 0;
    bool previewPlaying_ = false;
    bool previewLoading_ = false;
    std::string previewVoiceId_;
    std::wstring previewErrorText_;

    Tab activeTab_ = Tab::General;
    settings_ui::DropdownOverlay dropdown_;

    std::vector<InstalledModel> installedModels_;
    uint64_t totalStorageBytes_ = 0;
    DownloadStateSnapshot dlSnap_;
    HardwareAccelInventory hwInv_;

    AiProvider activeProvider_ = AiProvider::BuiltinLocal;
    CloudApiMode cloudApiMode_ = CloudApiMode::OpenAiOfficial;
    std::string selectedVisionId_, selectedTranslateId_, selectedSpeechId_, selectedTtsId_;
    bool extVisionOn_ = true;
    bool cloudVisionOn_ = true;
    bool cloudFastPipeline_ = false;

    std::wstring builtinStatusText_, externalStatusText_, cloudStatusText_;
    int builtinStatusKind_ = 0, externalStatusKind_ = 0, cloudStatusKind_ = 0;

    int shortcutIdx_ = 0, paraDragIdx_ = 0, paraShortcutIdx_ = 0, captionShortcutIdx_ = 0;
    int themeIdx_ = 0, capTransFontIdx_ = 0, capTransBgIdx_ = 0;
    int uiLangIdx_ = 0, targetLangIdx_ = 0, ttsAccentIdx_ = 0, ttsProviderIdx_ = 0, geminiTransIdx_ = 0;
    int extAsrModeIdx_ = 0, extTtsModeIdx_ = 0;
    platform::TouchpadCapabilities touchpadCaps_{};
    std::string trackpadLookupGesture_ = "quicklook";
    std::vector<std::string> sourceLanguages_;
    bool paraEnabled_ = true, launchAtStartup_ = false, startMinimized_ = false, runAsAdmin_ = false;
    bool historyEnabled_ = true, highlightWord_ = true, autoCheckUpdates_ = true;
    bool autoRead_ = false, autoDismiss_ = true;
    std::vector<DictItem> dicts_;
    int selectedDictIdx_ = -1;
    int dictMatchModeIdx_ = 1; // 0 = "first", 1 = "all"

    std::wstring footerNotice_;
    int footerNoticeKind_ = 0;
    bool suppressEditChange_ = false;
    bool deletedActiveModel_ = false;
    bool userPickedBuiltinModel_ = false;
    mutable bool dirtyCacheValid_ = false;
    mutable bool cachedHasPendingChanges_ = false;
    mutable bool cachedHasPendingAiChanges_ = false;
    mutable std::wstring cachedSelectedPipelineW_;
    mutable std::wstring cachedSavedPipelineW_;

    bool dark_ = true;
    bool inDpiChange_ = false;
    float dpiScale_ = 1.0f, clientW_ = 940.0f, clientH_ = 672.0f, sidebarW_ = 204.0f;
    float bodyContentH_ = 0.0f;
    ui::SmoothScroller scroll_;
    POINT lastMouseClientPx_{ -99999, -99999 };
    platform::win32::WindowFrameDriver frameDriver_;

    std::vector<ClickTarget> targets_;
    int hoveredTargetIdx_ = -1;

    HWND edHoldMs_ = nullptr, edExtEndpoint_ = nullptr, edExtModel_ = nullptr;
    HWND edExtTransEp_ = nullptr, edExtTransModel_ = nullptr, edExtApiKey_ = nullptr;
    HWND edExtAsrEp_ = nullptr, edExtAsrModel_ = nullptr;
    HWND edExtTtsEp_ = nullptr, edExtTtsModel_ = nullptr, edExtTtsVoice_ = nullptr;
    HWND edCloudEndpoint_ = nullptr, edCloudModel_ = nullptr, edCloudApiKey_ = nullptr;
    HWND edCloudTransModel_ = nullptr, edCloudDecisionModel_ = nullptr;
    HWND edTtsCloudModel_ = nullptr, edTtsCloudVoice_ = nullptr;

    RectF rHeaderTitleArea_{}, rFooterTextArea_{};
    AiLayout aiLay_;
    GeneralLayout genLay_;
    LanguagesLayout langLay_;
    DictLayout dictLay_;
    AboutLayout aboutLay_;

    ui::D2DSurface surface_;
};

} // namespace hoverdict
