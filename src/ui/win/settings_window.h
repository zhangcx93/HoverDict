#pragma once

#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "common/i18n.h"
#include "common/types.h"
#include "dict/dict_downloader.h"
#include "ui/win/d2d_widgets.h"
#include "ui/win/settings/settings_widgets.h"
#include "ui/win/tray_icon.h"
#include "ui/win/window_chrome.h"

#include <windows.h>

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace hoverdict {

namespace settings_ui {
constexpr UINT WM_APP_SETTINGS_ASYNC = WM_APP + 52;
}

class AdvancedSettingsDialog;
class AddManualModelDialog;
class ConfirmDeleteDialog;
class DictCatalogDialog;

class SettingsWindow {
public:
    using ApplyCallback = std::function<void(const AppConfig& newCfg)>;
    // Called right before deleting a model's files so HoverDictApp can stop llama-server file locks
    using BeforeDeleteCallback = std::function<void(const InstalledModel& model)>;
    using OpenOnboardingCallback = std::function<void()>;

    SettingsWindow();
    ~SettingsWindow();

    void show(HINSTANCE hInst,
              HWND owner,
              const AppConfig& currentCfg,
              ModelManager* modelMgr,
              ApplyCallback onApply,
              BeforeDeleteCallback onBeforeDelete = nullptr,
              DictDownloader* dictDownloader = nullptr,
              OpenOnboardingCallback onOpenOnboarding = nullptr);
    void close();
    void waitForBackgroundTasks();
    bool isOpen() const { return hwnd_ != nullptr; }
    HWND hwnd() const { return hwnd_; }
    HWND advancedDialogHwnd() const;
    HWND dictCatalogDialogHwnd() const;

    // For QA automation / navigation
    void selectTab(int tabIndex);
    void selectLibrarySubTabForQa(int subTab);
    void selectProviderForQa(int providerIndex);
    void openAdvancedModalForQa(bool open);
    void openDictCatalogModalForQa(bool open);
    bool hasPendingChanges() const;
    bool clickSaveForQa();
    void toggleAutoReadForQa();
    void toggleLaunchAtStartupForQa();
    void toggleStartMinimizedForQa();

private:
    enum class Tab { AiSetup = 0, Library = 1, General = 2, Dictionaries = 3 };
    enum class DropdownKind {
        None = 0, VisionModel = 1, TranslateModel = 2, Shortcut = 3,
        TargetLang = 4, UiLang = 5, ParaDrag = 6, ParaShortcut = 7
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
            MarketSearch, MarketInspect, DownloadUpdate, DictDownloadUpdate, DeleteDone
        } type = Type::TestConn;

        bool ok = false;
        int connTarget = 0; // 0=builtin, 1=external, 2=cloud
        std::string text;
        std::string endpoint;
        std::string suggestedModel;
        std::string deletedModelId;
        std::string deletedDisplayName;
        uint64_t freedBytes = 0;
        bool deletedFilesOnDisk = false;
        HardwareAccelInventory hwInv;
        std::vector<MarketSearchHit> searchHits;
        MarketRepoInspect inspect;
        DownloadStateSnapshot dlSnap;
        DictDownloadSnapshot dictDlSnap;
    };

    struct LayoutMetrics {
        float contentX = 0.0f, cardLeft = 0.0f, cardW = 0.0f;
        float ix = 0.0f, innerW = 0.0f, footerTop = 0.0f;
    };

    struct CatalogCardLayout {
        int catalogIdx = 0;
        RectF cardRect{}, actionBtnRect{}, progressBarRect{};
        bool isInstalled = false, isDownloading = false, isInUseVision = false, isInUseTranslate = false;
        uint64_t installedBytes = 0;
    };

    struct InstalledRowLayout {
        int installedIdx = 0;
        RectF rowRect{}, deleteBtnRect{};
        bool isInUseVision = false, isInUseTranslate = false;
    };

    struct MarketRowLayout {
        int index = 0;
        RectF rowRect{}, btnRect{};
    };

    struct AiLayout {
        RectF effectiveBanner{}, providerCard{}, provSecHdr{}, providerTiles[4]{};
        RectF configCard{}, cfgSecHdr{}, accelHwLine{}, offlineDesc{};
        ui::LabeledField fVisionPicker{}, fTranslatePicker{}, fAccelSeg{};
        ui::LabeledField fExtEndpoint{}, fExtModel{}, fExtTransEp{}, fExtTransModel{}, fExtApiKey{};
        ui::LabeledField fCloudEndpoint{}, fCloudModel{}, fCloudApiKey{};
    };

    struct LibraryLayout {
        RectF storageCard{}, storageSec{}, storageMetricRow{}, subTabs{};
        RectF installedCard{}, installedSecRow{}, installedNote{}, installedEmpty{}, catalogHdrRow{};
        RectF marketCard{}, marketSec{}, marketSub{}, marketStatus{}, marketInspectHdr{};
        RectF edMarketQuery{}, marketDownloadBtn{}, marketVisionToggle{}, marketMtToggle{};
        std::vector<CatalogCardLayout> catalogCards;
        std::vector<InstalledRowLayout> installedRows;
        std::vector<MarketRowLayout> marketHitRows, marketQuantRows;
    };

    struct GeneralLayout {
        RectF card1{}, sec1{}, cardPara{}, secPara{}, paraNote{}, cardStartup{}, secStartup{}, card2{}, sec2{};
        RectF themeRow{}, uiLangRow{}, targetLangRow{}, sourceLangsHdr{}, sourceLangsHint{};
        RectF uiLangBtn{}, targetLangBtn{}, sourceLangsBox{};
        RectF card3{}, sec3{}, ttsAccentRow{}, setupGuideBtn{};
        ui::LabeledField fShortcut{}, fHoldMs{}, fParaDrag{}, fParaShortcut{};
    };

    struct DictLayout {
        RectF card{}, sec1{}, box{}, downloadCard{}, sec2{}, desc2{}, dlArea{};
    };

    // Win32 window plumbing & dialogs (settings_window.cpp)
    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    void updateThemeVisuals();
    void createEditControls();
    void updateEditCueBanners();
    void destroyEditControls();
    void relayoutAndRepaint();
    void openAdvancedDialog();
    void openAddManualDialog();
    void openConfirmDeleteDialog(const InstalledModel& model);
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
    float layoutAiSetupTab(const LayoutMetrics& m, float y);
    void renderAiSetupTab(const ui::UiPainter& p, const LayoutMetrics& m) const;
    bool handleAiSetupAction(const ClickTarget& ct);

    float layoutLibraryTab(const LayoutMetrics& m, float y);
    void renderLibraryTab(const ui::UiPainter& p, const LayoutMetrics& m) const;
    bool handleLibraryAction(const ClickTarget& ct);

    float layoutGeneralTab(const LayoutMetrics& m, float y);
    void renderGeneralTab(const ui::UiPainter& p, const LayoutMetrics& m) const;
    float layoutDictionariesTab(const LayoutMetrics& m, float y);
    void renderDictionariesTab(const ui::UiPainter& p, const LayoutMetrics& m) const;
    bool handleGeneralOrDictAction(const ClickTarget& ct);

    // Config & draft state (settings_config.cpp)
    void populateFromConfig(const AppConfig& cfg);
    void refreshInstalledModels();
    bool addDictionaryPath(const std::string& rawPath);
    std::vector<std::string> dictPaths() const;
    void syncExternalEditsFromConfig();
    void saveExternalEditsToConfig();
    void syncCloudEditsFromConfig();
    void saveCloudEditsToConfig();
    void applyBuiltinSelectionToWorkingConfig();
    AppConfig buildDraftConfig() const;
    AppConfig buildFinalConfig();
    const InstalledModel* findInstalledById(const std::string& id) const;
    std::string describePipelineUtf8(const AppConfig& cfg, bool isDraft = false) const;
    std::string currentSelectedPipelineUtf8() const;
    bool hasPendingAiChanges() const;

    // Background async operations (settings_async.cpp)
    void rebindDictDownloaderObserver();
    void startAsyncModelDelete(const InstalledModel& model, bool deleteFilesOnDisk);
    void startHardwareProbe();
    void triggerExternalAutoDetect();
    void triggerProviderTestConnection();
    void startMarketLookup();
    void startMarketInspect(const std::string& repoId, const std::string& quantHint);
    void startOfficialDownload(const OfficialModelSpec& spec);
    void startMarketDownload();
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
    std::shared_ptr<settings_ui::AsyncMailbox<AsyncMsg>> mailbox_;

    std::unique_ptr<AdvancedSettingsDialog> advDlg_;
    std::unique_ptr<AddManualModelDialog> manualDlg_;
    std::unique_ptr<ConfirmDeleteDialog> deleteDlg_;
    std::unique_ptr<DictCatalogDialog> dictDlg_;

    AppConfig savedCfg_, workingCfg_;
    UiLang uiLang_ = UiLang::En;
    ApplyCallback onApply_;
    BeforeDeleteCallback onBeforeDelete_;
    OpenOnboardingCallback onOpenOnboarding_;

    Tab activeTab_ = Tab::AiSetup;
    int librarySubTab_ = 0; // 0=Installed, 1=Official Catalog, 2=Hugging Face
    settings_ui::DropdownOverlay dropdown_;

    std::vector<InstalledModel> installedModels_;
    uint64_t totalStorageBytes_ = 0;
    uint64_t freeDiskBytes_ = 0;
    int catalogFilter_ = 0;
    DownloadStateSnapshot dlSnap_;
    HardwareAccelInventory hwInv_;

    AiProvider activeProvider_ = AiProvider::BuiltinLocal;
    std::string selectedVisionId_, selectedTranslateId_;
    int accelIdx_ = 0;

    std::wstring builtinStatusText_, externalStatusText_, cloudStatusText_;
    int builtinStatusKind_ = 0, externalStatusKind_ = 0, cloudStatusKind_ = 0;

    int shortcutIdx_ = 0, paraDragIdx_ = 0, paraShortcutIdx_ = 0;
    int themeIdx_ = 0, uiLangIdx_ = 0, targetLangIdx_ = 0, ttsAccentIdx_ = 0;
    std::vector<std::string> sourceLanguages_;
    bool prefetchOn_ = true, paraEnabled_ = true, launchAtStartup_ = false, startMinimized_ = false;
    bool autoRead_ = false, autoDismiss_ = true;
    std::vector<DictItem> dicts_;
    int selectedDictIdx_ = -1;
    std::atomic<bool> deleteBusy_{ false };
    std::thread deleteThread_;

    bool marketBusy_ = false;
    std::wstring marketStatus_;
    int marketStatusKind_ = 0;
    std::vector<MarketSearchHit> marketSearchHits_;
    MarketRepoInspect marketInspect_;
    int selectedQuantIdx_ = 0;
    bool marketIncludeVision_ = true;
    bool marketDedicatedMt_ = false;

    std::wstring footerNotice_;
    int footerNoticeKind_ = 0;
    bool suppressEditChange_ = false;
    bool deletedActiveModel_ = false;

    bool dark_ = true;
    float dpiScale_ = 1.0f, clientW_ = 940.0f, clientH_ = 672.0f, sidebarW_ = 204.0f;
    float scrollY_ = 0.0f, maxScrollY_ = 0.0f, bodyContentH_ = 0.0f;

    std::vector<ClickTarget> targets_;
    int hoveredTargetIdx_ = -1;

    HWND edHoldMs_ = nullptr, edExtEndpoint_ = nullptr, edExtModel_ = nullptr;
    HWND edExtTransEp_ = nullptr, edExtTransModel_ = nullptr, edExtApiKey_ = nullptr;
    HWND edCloudEndpoint_ = nullptr, edCloudModel_ = nullptr, edCloudApiKey_ = nullptr;
    HWND edMarketQuery_ = nullptr;

    RectF rSidebarStorage_{}, rHeaderTitleArea_{}, rFooterTextArea_{};
    AiLayout aiLay_;
    LibraryLayout libLay_;
    GeneralLayout genLay_;
    DictLayout dictLay_;

    ui::D2DSurface surface_;
};

} // namespace hoverdict
