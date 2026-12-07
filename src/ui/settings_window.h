#pragma once

#include "ai/model_manager.h"
#include "common/types.h"
#include "ui/design_system.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace hoverdict {

class SettingsWindow {
public:
    using ApplyCallback = std::function<void(const AppConfig& newCfg)>;
    // Called right before deleting a model's files so HoverDictApp can stop llama-server file locks
    using BeforeDeleteCallback = std::function<void(const InstalledModel& model)>;

    SettingsWindow() = default;
    ~SettingsWindow();

    void show(HINSTANCE hInst,
              HWND owner,
              const AppConfig& currentCfg,
              ModelManager* modelMgr,
              ApplyCallback onApply,
              BeforeDeleteCallback onBeforeDelete = nullptr);
    void close();
    bool isOpen() const { return hwnd_ != nullptr; }
    HWND hwnd() const { return hwnd_; }

    // For QA automation / navigation
    void selectTab(int tabIndex);
    void openAdvancedModalForQa(bool open);

private:
    enum class Tab {
        AiModels = 0,
        Library = 1,
        General = 2,
        Dictionaries = 3
    };

    enum class ModalKind {
        None = 0,
        Advanced = 1,
        AddManual = 2,
        ConfirmDelete = 3
    };

    enum class DropdownKind {
        None = 0,
        VisionModel = 1,
        TranslateModel = 2,
        Shortcut = 3,
        TargetLang = 4
    };

    struct ClickTarget {
        int kind = 0;       // Action kind enum (in .cpp)
        int index = -1;     // Card / list / quant index
        std::string strArg; // Model ID or repo ID
        RectF rect{};       // In scrolled body coords (or window coords when sticky=true)
        bool sticky = false;// True for sidebar, header, footer, dropdown, modal rects
    };

    struct DropdownItem {
        std::string id;
        std::wstring title;
        std::wstring subtitle;
        bool selected = false;
    };

    struct AsyncMsg {
        enum class Type {
            AutoDetect,
            TestConn,
            MarketSearch,
            MarketInspect,
            DownloadUpdate
        } type = Type::TestConn;

        bool ok = false;
        std::string text;
        std::string endpoint;
        std::string suggestedModel;
        std::vector<MarketSearchHit> searchHits;
        MarketRepoInspect inspect;
        DownloadStateSnapshot dlSnap;
    };

    struct AsyncMailbox {
        std::atomic<bool> cancelled{ false };
        std::atomic<HWND> hwnd{ nullptr };
        std::mutex mu;
        std::deque<AsyncMsg> items;
    };

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK editSubProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                        UINT_PTR uid, DWORD_PTR refData);
    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool initD2D();
    bool ensureBackBuffer(int wPx, int hPx);
    void releaseRenderTarget();
    void updateThemeVisuals();

    void createEditControls();
    void destroyEditControls();
    void populateFromConfig(const AppConfig& cfg);
    void refreshInstalledModels();
    void syncCloudEditsFromConfig();
    void saveCloudEditsToConfig();
    void syncAdvancedEditsFromConfig();
    void saveAdvancedEditsToConfig();
    void applyInstalledSelectionToWorkingConfig();
    AppConfig buildFinalConfig();

    void computeLayout();
    void positionNativeEdits();
    void renderToDC(HDC targetDc);

    void openDropdown(DropdownKind kind, const RectF& anchorDocRect);
    void closeDropdown();
    void openModal(ModalKind kind);
    void closeModal();

    void handleClickTarget(const ClickTarget& ct);
    void handleDropdownPick(int idx);
    void startMarketLookup();
    void startMarketInspect(const std::string& repoId, const std::string& quantHint);
    void startOfficialDownload(const OfficialModelSpec& spec);
    void startMarketDownload();
    void executeManualAdd();
    void executeConfirmedDelete(bool deleteFilesOnDisk);
    void triggerAutoDetect();
    void triggerTestConnection();
    void drainAsyncMailbox();

    // Helpers
    const InstalledModel* findInstalledById(const std::string& id) const;
    std::string activePipelineSummaryUtf8() const;

    HWND hwnd_ = nullptr;
    HINSTANCE hInst_ = nullptr;
    HICON appIcon_ = nullptr;
    HFONT editFont_ = nullptr;
    float editFontDpi_ = 0.0f;
    int editHeightPx_ = 20;
    HBRUSH editBgBrush_ = nullptr;

    ModelManager* modelMgr_ = nullptr;
    std::unique_ptr<ModelManager> ownedModelMgr_;
    std::shared_ptr<AsyncMailbox> mailbox_;

    AppConfig workingCfg_;
    ApplyCallback onApply_;
    BeforeDeleteCallback onBeforeDelete_;

    // Navigation & overlays
    Tab activeTab_ = Tab::AiModels;
    ModalKind activeModal_ = ModalKind::None;
    DropdownKind activeDropdown_ = DropdownKind::None;
    std::vector<DropdownItem> dropItems_;
    RectF dropRect_{}; // Window coordinates
    int dropHoverIdx_ = -1;

    // Installed & catalog UI state
    std::vector<InstalledModel> installedModels_;
    uint64_t totalStorageBytes_ = 0;
    int catalogFilter_ = 0; // 0=All, 1=VLM, 2=Translators
    DownloadStateSnapshot dlSnap_;

    // Selected local pipeline state
    int topAiMode_ = 0; // 0=Local Models, 1=Cloud API, 2=Offline Only
    std::string selectedVisionId_;
    std::string selectedTranslateId_; // Empty = Same as Vision (All-in-One)
    bool useExternalLocal_ = false;   // Toggled in Advanced Config modal

    // General & Dictionary state
    int shortcutIdx_ = 0;
    int themeIdx_ = 0;        // 0=Auto, 1=Dark, 2=Light
    int targetLangIdx_ = 0;
    int ttsAccentIdx_ = 0;    // 0=US, 1=UK
    bool prefetchOn_ = true;
    bool autoRead_ = false;
    bool autoDismiss_ = true;
    bool visionOn_ = true;
    std::vector<std::string> dictList_;
    int selectedDictIdx_ = -1;

    // Market search / inspect state (Model Library tab)
    bool marketBusy_ = false;
    std::wstring marketStatus_;
    int marketStatusKind_ = 0; // 0=muted, 1=info, 2=success, 3=error
    std::vector<MarketSearchHit> marketSearchHits_;
    MarketRepoInspect marketInspect_;
    int selectedQuantIdx_ = 0;
    bool marketIncludeVision_ = true;
    bool marketDedicatedMt_ = false;

    // Advanced modal status
    std::wstring advStatusText_;
    int advStatusKind_ = 0;
    std::wstring cloudStatusText_;
    int cloudStatusKind_ = 0;

    // Manual add modal state
    int manualRoleIdx_ = 0; // 0=VLM, 1=Translator
    bool manualDedicatedMt_ = false;
    std::wstring manualError_;

    // Confirm delete modal state
    InstalledModel pendingDeleteModel_;
    std::wstring deleteError_;

    // Toast / inline feedback banner
    std::wstring footerNotice_;
    int footerNoticeKind_ = 0;

    // Layout & geometry (DIPs)
    bool dark_ = true;
    float dpiScale_ = 1.0f;
    float clientW_ = 940.0f;
    float clientH_ = 670.0f;
    float sidebarW_ = 204.0f;
    float scrollY_ = 0.0f;
    float maxScrollY_ = 0.0f;
    float bodyContentH_ = 0.0f;

    // Dynamic click targets rebuilt on computeLayout()
    std::vector<ClickTarget> targets_;
    int hoveredTargetIdx_ = -1;

    // Modal frame rect (window DIPs)
    RectF modalCardRect_{};

    // Native borderless EDIT controls + their current target frames
    HWND edHoldMs_ = nullptr;
    HWND edCloudEndpoint_ = nullptr;
    HWND edCloudModel_ = nullptr;
    HWND edCloudApiKey_ = nullptr;
    HWND edMarketQuery_ = nullptr;

    // Advanced Config modal EDIT controls
    HWND edAdvEndpoint_ = nullptr;
    HWND edAdvModel_ = nullptr;
    HWND edAdvApiKey_ = nullptr;
    HWND edAdvTransEp_ = nullptr;
    HWND edAdvTransModel_ = nullptr;
    HWND edAdvGpuLayers_ = nullptr;
    HWND edAdvCtxSize_ = nullptr;
    HWND edAdvPort_ = nullptr;
    HWND edAdvTransPort_ = nullptr;
    HWND edAdvHfMirror_ = nullptr;
    HWND edAdvHfToken_ = nullptr;

    // Manual Add modal EDIT controls
    HWND edManualName_ = nullptr;
    HWND edManualModelPath_ = nullptr;
    HWND edManualMmprojPath_ = nullptr;

    // Computed EDIT frame rects (body-doc coords for non-modal, window coords for modal)
    RectF rEdHoldMs_{};
    RectF rEdCloudEndpoint_{};
    RectF rEdCloudModel_{};
    RectF rEdCloudApiKey_{};
    RectF rEdMarketQuery_{};

    RectF rEdAdvEndpoint_{};
    RectF rEdAdvModel_{};
    RectF rEdAdvApiKey_{};
    RectF rEdAdvTransEp_{};
    RectF rEdAdvTransModel_{};
    RectF rEdAdvGpuLayers_{};
    RectF rEdAdvCtxSize_{};
    RectF rEdAdvPort_{};
    RectF rEdAdvTransPort_{};
    RectF rEdAdvHfMirror_{};
    RectF rEdAdvHfToken_{};

    RectF rEdManualName_{};
    RectF rEdManualModelPath_{};
    RectF rEdManualMmprojPath_{};

    // Computed layout geometry for rendering
    RectF rPipelineCard_{};
    RectF rVisionPicker_{};
    RectF rTranslatePicker_{};
    RectF rStorageCard_{};
    RectF rInstalledCard_{};
    RectF rMarketCard_{};
    RectF rGeneralCard1_{};
    RectF rGeneralCard2_{};
    RectF rGeneralCard3_{};
    RectF rShortcutBtn_{};
    RectF rTargetLangBtn_{};
    RectF rDictCard_{};
    RectF rDictBox_{};

    struct CatalogCardLayout {
        int catalogIdx = 0;
        RectF cardRect{};
        RectF actionBtnRect{};
        RectF secondaryBtnRect{};
        RectF progressBarRect{};
        bool isInstalled = false;
        bool isDownloading = false;
        bool isActiveVision = false;
        bool isActiveTranslate = false;
        uint64_t installedBytes = 0;
    };
    std::vector<CatalogCardLayout> catalogCards_;

    struct InstalledRowLayout {
        int installedIdx = 0;
        RectF rowRect{};
        RectF useBtnRect{};
        RectF deleteBtnRect{};
        bool isActiveVision = false;
        bool isActiveTranslate = false;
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

    // Direct2D / DirectWrite resources
    Microsoft::WRL::ComPtr<ID2D1Factory> d2dFactory_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> rt_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_;
    HDC backDc_ = nullptr;
    HBITMAP backBmp_ = nullptr;
    HGDIOBJ backOldBmp_ = nullptr;
    int backW_ = 0;
    int backH_ = 0;

    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtTitle_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtSubtitle_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtSection_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtCardTitle_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtLabel_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtBody_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtBodyWrap_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtSmall_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtSmallNoWrap_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtBadge_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmtBigMetric_;
};

} // namespace hoverdict
