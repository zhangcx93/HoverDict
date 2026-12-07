#pragma once

#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "common/i18n.h"
#include "common/types.h"
#include "dict/dict_downloader.h"
#include "ui/d2d_widgets.h"
#include "ui/tray_icon.h"
#include "ui/window_chrome.h"
#include "ui/settings/advanced_settings_dialog.h"
#include "ui/settings/dict_catalog_dialog.h"
#include "ui/settings/model_dialogs.h"

#include <windows.h>

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hoverdict {

class SettingsWindow {
public:
    using ApplyCallback = std::function<void(const AppConfig& newCfg)>;
    // Called right before deleting a model's files so HoverDictApp can stop llama-server file locks
    using BeforeDeleteCallback = std::function<void(const InstalledModel& model)>;
    using OpenOnboardingCallback = std::function<void()>;

    SettingsWindow() = default;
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
    HWND advancedDialogHwnd() const { return advDlg_ ? advDlg_->hwnd() : nullptr; }
    HWND dictCatalogDialogHwnd() const { return dictDlg_ ? dictDlg_->hwnd() : nullptr; }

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
    enum class Tab {
        AiSetup = 0,
        Library = 1,
        General = 2,
        Dictionaries = 3
    };

    enum class DropdownKind {
        None = 0,
        VisionModel = 1,
        TranslateModel = 2,
        Shortcut = 3,
        TargetLang = 4,
        UiLang = 5
    };

    struct ClickTarget {
        int kind = 0;
        int index = -1;
        std::string strArg;
        RectF rect{};
        bool sticky = false;
    };

    struct DropdownItem {
        std::string id;
        std::wstring title;
        std::wstring subtitle;
        bool selected = false;
    };

    struct AsyncMsg {
        enum class Type {
            AutoDetectExternal,
            TestConn,
            HwProbe,
            MarketSearch,
            MarketInspect,
            DownloadUpdate,
            DictDownloadUpdate,
            DeleteDone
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

    struct AsyncMailbox {
        std::atomic<bool> cancelled{ false };
        std::atomic<HWND> hwnd{ nullptr };
        std::mutex mu;
        std::deque<AsyncMsg> items;
    };

    struct LayoutMetrics {
        float contentX = 0.0f;
        float cardLeft = 0.0f;
        float cardW = 0.0f;
        float ix = 0.0f;
        float innerW = 0.0f;
        float footerTop = 0.0f;
    };

    // Win32 window plumbing (settings_window.cpp)
    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK editSubProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                        UINT_PTR uid, DWORD_PTR refData);
    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    void updateThemeVisuals();
    void createEditControls();
    void updateEditCueBanners();
    void destroyEditControls();
    void computeLayout();
    void positionNativeEdits();
    void renderToDC(HDC targetDc);
    void renderSidebar(const ui::UiPainter& p) const;
    void renderHeader(const ui::UiPainter& p, const LayoutMetrics& m) const;
    void renderFooter(const ui::UiPainter& p, const LayoutMetrics& m) const;
    void renderDropdown(const ui::UiPainter& p) const;
    void openDropdown(DropdownKind kind, const RectF& anchorDocRect);
    void closeDropdown();
    void openAdvancedDialog();
    void openAddManualDialog();
    void openConfirmDeleteDialog(const InstalledModel& model);
    void openDictCatalogDialog();
    void rebindDictDownloaderObserver();
    void closeAllChildDialogs();
    void handleClickTarget(const ClickTarget& ct);
    void handleDropdownPick(int idx);

    // Target & measurement helpers shared across tab files
    void addTarget(int kind, const RectF& r, bool sticky = false, int idx = -1, std::string arg = {});
    bool isTargetEnabled(const ClickTarget& ct) const;
    bool isTargetHovered(int kind, int idx = -1, const std::string& arg = "") const;
    std::vector<ui::SegmentItem> collectSegments(int actionKind, int count) const;
    float measureTextW(const std::wstring& s, ui::TextStyle style, float maxW = 420.0f) const;
    float measureBtnW(const std::wstring& s, float minW = 80.0f, float padX = 16.0f) const;
    float measureBtnW(StrId sid, float minW = 80.0f, float padX = 16.0f) const;

    // Tab-specific layout / render / actions
    // AI Setup tab (settings_tab_ai.cpp)
    float layoutAiSetupTab(const LayoutMetrics& m, float y);
    void renderAiSetupTab(const ui::UiPainter& p, const LayoutMetrics& m) const;
    bool handleAiSetupAction(const ClickTarget& ct);

    // Model Library tab (settings_tab_library.cpp)
    float layoutLibraryTab(const LayoutMetrics& m, float y);
    void renderLibraryTab(const ui::UiPainter& p, const LayoutMetrics& m) const;
    bool handleLibraryAction(const ClickTarget& ct);

    // General & Dictionaries tabs (settings_tab_general.cpp)
    float layoutGeneralTab(const LayoutMetrics& m, float y);
    void renderGeneralTab(const ui::UiPainter& p, const LayoutMetrics& m) const;
    float layoutDictionariesTab(const LayoutMetrics& m, float y);
    void renderDictionariesTab(const ui::UiPainter& p, const LayoutMetrics& m) const;
    bool handleGeneralOrDictAction(const ClickTarget& ct);

    // Config state & async operations (settings_config.cpp)
    void populateFromConfig(const AppConfig& cfg);
    void refreshInstalledModels();
    void refreshDictFileSizes();
    void startAsyncModelDelete(const InstalledModel& model, bool deleteFilesOnDisk);
    void syncExternalEditsFromConfig();
    void saveExternalEditsToConfig();
    void syncCloudEditsFromConfig();
    void saveCloudEditsToConfig();
    void applyBuiltinSelectionToWorkingConfig();
    AppConfig buildFinalConfig();
    const InstalledModel* findInstalledById(const std::string& id) const;
    std::string describePipelineUtf8(const AppConfig& cfg) const;
    std::string currentSelectedPipelineUtf8() const;
    bool hasPendingAiChanges() const;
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
    HFONT editFont_ = nullptr;
    float editFontDpi_ = 0.0f;
    UiLang editFontLang_ = UiLang::En;
    int editHeightPx_ = 20;
    HBRUSH editBgBrush_ = nullptr;
    ui::CustomWindowChrome chrome_{ 40.0f };
    bool trackingMouseLeave_ = false;

    ModelManager* modelMgr_ = nullptr;
    std::unique_ptr<ModelManager> ownedModelMgr_;
    DictDownloader* dictDownloader_ = nullptr;
    DictDownloadSnapshot dictDlSnap_;
    std::shared_ptr<AsyncMailbox> mailbox_;

    std::unique_ptr<AdvancedSettingsDialog> advDlg_;
    std::unique_ptr<AddManualModelDialog> manualDlg_;
    std::unique_ptr<ConfirmDeleteDialog> deleteDlg_;
    std::unique_ptr<DictCatalogDialog> dictDlg_;

    AppConfig savedCfg_;
    AppConfig workingCfg_;
    UiLang uiLang_ = UiLang::En;
    ApplyCallback onApply_;
    BeforeDeleteCallback onBeforeDelete_;
    OpenOnboardingCallback onOpenOnboarding_;

    Tab activeTab_ = Tab::AiSetup;
    int librarySubTab_ = 0; // 0=Installed, 1=Official Catalog, 2=Hugging Face
    DropdownKind activeDropdown_ = DropdownKind::None;
    std::vector<DropdownItem> dropItems_;
    RectF dropRect_{};
    int dropHoverIdx_ = -1;
    float dropScrollY_ = 0.0f;
    float dropMaxScrollY_ = 0.0f;

    std::vector<InstalledModel> installedModels_;
    uint64_t totalStorageBytes_ = 0;
    uint64_t freeDiskBytes_ = 0;
    int catalogFilter_ = 0;
    DownloadStateSnapshot dlSnap_;
    HardwareAccelInventory hwInv_;

    AiProvider activeProvider_ = AiProvider::BuiltinLocal;
    std::string selectedVisionId_;
    std::string selectedTranslateId_;
    int accelIdx_ = 0;

    std::wstring builtinStatusText_;
    int builtinStatusKind_ = 0;
    std::wstring externalStatusText_;
    int externalStatusKind_ = 0;
    std::wstring cloudStatusText_;
    int cloudStatusKind_ = 0;

    int shortcutIdx_ = 0;
    int themeIdx_ = 0;
    int uiLangIdx_ = 0;
    std::vector<std::string> sourceLanguages_;
    int targetLangIdx_ = 0;
    int ttsAccentIdx_ = 0;
    bool prefetchOn_ = true;
    bool launchAtStartup_ = false;
    bool startMinimized_ = false;
    bool autoRead_ = false;
    bool autoDismiss_ = true;
    std::vector<std::string> dictList_;
    std::vector<uint64_t> dictFileSizes_;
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
    float dpiScale_ = 1.0f;
    float clientW_ = 940.0f;
    float clientH_ = 672.0f;
    float sidebarW_ = 204.0f;
    float scrollY_ = 0.0f;
    float maxScrollY_ = 0.0f;
    float bodyContentH_ = 0.0f;

    std::vector<ClickTarget> targets_;
    int hoveredTargetIdx_ = -1;

    HWND edHoldMs_ = nullptr;
    HWND edExtEndpoint_ = nullptr;
    HWND edExtModel_ = nullptr;
    HWND edExtTransEp_ = nullptr;
    HWND edExtTransModel_ = nullptr;
    HWND edExtApiKey_ = nullptr;
    HWND edCloudEndpoint_ = nullptr;
    HWND edCloudModel_ = nullptr;
    HWND edCloudApiKey_ = nullptr;
    HWND edMarketQuery_ = nullptr;

    RectF rEdHoldMs_{};
    RectF rEdExtEndpoint_{};
    RectF rEdExtModel_{};
    RectF rEdExtTransEp_{};
    RectF rEdExtTransModel_{};
    RectF rEdExtApiKey_{};
    RectF rEdCloudEndpoint_{};
    RectF rEdCloudModel_{};
    RectF rEdCloudApiKey_{};
    RectF rEdMarketQuery_{};

    // Single-source-of-truth layout geometry populated by layout*() and consumed by render*()
    RectF rSidebarStorage_{};
    RectF rHeaderTitleArea_{};
    RectF rFooterTextArea_{};

    RectF rEffectiveBanner_{};
    RectF rProviderCard_{};
    RectF rProvSecHdr_{};
    RectF rProviderTiles_[4]{};
    RectF rConfigCard_{};
    RectF rCfgSecHdr_{};
    ui::LabeledField fVisionPicker_{};
    ui::LabeledField fTranslatePicker_{};
    ui::LabeledField fAccelSeg_{};
    RectF rAccelHwLine_{};
    RectF rOfflineDesc_{};
    ui::LabeledField fExtEndpoint_{};
    ui::LabeledField fExtModel_{};
    ui::LabeledField fExtTransEp_{};
    ui::LabeledField fExtTransModel_{};
    ui::LabeledField fExtApiKey_{};
    ui::LabeledField fCloudEndpoint_{};
    ui::LabeledField fCloudModel_{};
    ui::LabeledField fCloudApiKey_{};
    RectF rVisionPicker_{};
    RectF rTranslatePicker_{};

    RectF rStorageCard_{};
    RectF rStorageSec_{};
    RectF rStorageMetricRow_{};
    RectF rLibrarySubTabs_{};
    RectF rInstalledCard_{};
    RectF rInstalledSecRow_{};
    RectF rInstalledNote_{};
    RectF rInstalledEmpty_{};
    RectF rCatalogHdrRow_{};
    RectF rMarketCard_{};
    RectF rMarketSec_{};
    RectF rMarketSub_{};
    RectF rMarketStatus_{};
    RectF rMarketInspectHdr_{};

    RectF rGeneralCard1_{};
    RectF rGenSec1_{};
    ui::LabeledField fShortcut_{};
    ui::LabeledField fHoldMs_{};
    RectF rGeneralCardStartup_{};
    RectF rGenSecStartup_{};
    RectF rGeneralCard2_{};
    RectF rGenSec2_{};
    RectF rThemeRow_{};
    RectF rUiLangRow_{};
    RectF rTargetLangRow_{};
    RectF rSourceLangsHdr_{};
    RectF rSourceLangsHint_{};
    RectF rGeneralCard3_{};
    RectF rGenSec3_{};
    RectF rTtsAccentRow_{};
    RectF rShortcutBtn_{};
    RectF rUiLangBtn_{};
    RectF rSourceLangsBox_{};
    RectF rTargetLangBtn_{};
    RectF rSetupGuideBtn_{};

    RectF rDictCard_{};
    RectF rDictSec1_{};
    RectF rDictBox_{};
    RectF rDictDownloadCard_{};
    RectF rDictSec2_{};
    RectF rDictDesc2_{};
    RectF rDictDlArea_{};

    struct DictCatalogRowLayout {
        int catalogIdx = 0;
        RectF rowRect{};
        RectF btnRect{};
        RectF barRect{};
        bool isInstalled = false;
        bool isDownloading = false;
    };
    std::vector<DictCatalogRowLayout> dictCatalogRows_;

    struct CatalogCardLayout {
        int catalogIdx = 0;
        RectF cardRect{};
        RectF actionBtnRect{};
        RectF progressBarRect{};
        bool isInstalled = false;
        bool isDownloading = false;
        bool isInUseVision = false;
        bool isInUseTranslate = false;
        uint64_t installedBytes = 0;
    };
    std::vector<CatalogCardLayout> catalogCards_;

    struct InstalledRowLayout {
        int installedIdx = 0;
        RectF rowRect{};
        RectF deleteBtnRect{};
        bool isInUseVision = false;
        bool isInUseTranslate = false;
    };
    std::vector<InstalledRowLayout> installedRows_;

    struct MarketRowLayout {
        int index = 0;
        RectF rowRect{};
        RectF btnRect{};
    };
    std::vector<MarketRowLayout> marketHitRows_;
    std::vector<MarketRowLayout> marketQuantRows_;
    RectF rMarketDownloadBtn_{};
    RectF rMarketVisionToggle_{};
    RectF rMarketMtToggle_{};

    ui::D2DSurface surface_;
};

} // namespace hoverdict
