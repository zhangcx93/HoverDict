#pragma once

#include "ai/model_manager.h"
#include "common/cancel_signal.h"
#include "common/i18n.h"
#include "common/types.h"
#include "ui/win/settings/model_dialogs.h"
#include "ui/win/settings/native_modal_dialog.h"
#include "ui/win/settings/settings_widgets.h"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace hoverdict {

// Real native Win32 modal popup for the Model Library (launched from AI Setup -> Built-in Local).
class ModelLibraryDialog : public NativeModalDialogBase {
public:
    using ModelsChangedCallback = std::function<void(const std::string& deletedModelId)>;
    using MirrorChangedCallback = std::function<void(const std::string& mirrorUrl)>;
    using BeforeDeleteCallback  = std::function<void(const InstalledModel& model)>;

    ~ModelLibraryDialog() override;

    bool show(HINSTANCE hInst,
              HWND owner,
              bool dark,
              UiLang uiLang,
              ModelManager* modelMgr,
              const AppConfig& savedCfg,
              const std::string& hfMirrorUrl,
              const std::string& hfToken,
              ModelsChangedCallback onModelsChanged,
              MirrorChangedCallback onMirrorChanged,
              BeforeDeleteCallback onBeforeDelete,
              ClosedCallback onClosed,
              ModelsChangedCallback onBackgroundDeleteDone = {});

    void waitForBackgroundTasks();
    settings_ui::JoinableTaskGroup& taskGroup() { return asyncTasks_; }
    void selectSubTabForQa(int subTab);

private:
    enum ModelLibAct : int {
        MLACT_ADD_LOCAL = 1,
        MLACT_OPEN_FOLDER,
        MLACT_SUBTAB,
        MLACT_MIRROR_SEG,
        MLACT_INSTALLED_DELETE,
        MLACT_CATALOG_FILTER,
        MLACT_CATALOG_DOWNLOAD,
        MLACT_CATALOG_CANCEL_DL,
        MLACT_MARKET_LOOKUP,
        MLACT_MARKET_INSPECT_HIT,
        MLACT_MARKET_SELECT_QUANT,
        MLACT_MARKET_DOWNLOAD,
        MLACT_DONE
    };

    struct AsyncMsg {
        enum class Type {
            InstalledScan, MarketSearch, MarketInspect, DownloadUpdate, DeleteDone
        } type = Type::DownloadUpdate;

        bool ok = false;
        uint64_t reqGen = 0;
        std::string text;
        std::string deletedModelId;
        std::string deletedDisplayName;
        uint64_t freedBytes = 0;
        bool deletedFilesOnDisk = false;
        settings_ui::InstalledModelScanResult scan;
        std::vector<MarketSearchHit> searchHits;
        MarketRepoInspect inspect;
        DownloadStateSnapshot dlSnap;
    };

    struct InstalledRowLayout {
        int installedIdx = 0;
        RectF rowRect{}, deleteBtnRect{};
        bool isInUseVision = false, isInUseTranslate = false, isInUseSpeech = false, isInUseTts = false;
    };

    struct CatalogCardLayout {
        int catalogIdx = 0;
        RectF cardRect{}, actionBtnRect{}, progressBarRect{};
        bool isInstalled = false, isDownloading = false, isInUseVision = false, isInUseTranslate = false, isInUseSpeech = false, isInUseTts = false;
        uint64_t installedBytes = 0;
    };

    struct MarketRowLayout {
        int index = 0;
        RectF rowRect{}, btnRect{};
    };

    void onCreateControls() override;
    void onDestroyControls() override;
    void onComputeLayout() override;
    void onPositionEdits() override;
    void onRender(const ui::UiPainter& p) override;
    void onClickTarget(const ClickTarget& ct) override;
    bool onClickEditFrame(float x, float y) override;
    void onEditEnter(HWND editHwnd) override;
    void onMouseWheel(int delta) override;
    void onAsyncWake() override;

    void refreshInstalledModels();
    const InstalledModel* findInstalledById(const std::string& id) const;
    void openAddManualDialog();
    void openConfirmDeleteDialog(const InstalledModel& model);
    void startAsyncModelDelete(const InstalledModel& model, bool deleteFilesOnDisk);
    void startOfficialDownload(const OfficialModelSpec& spec);
    void startMarketLookup();
    void startMarketInspect(const std::string& repoId, const std::string& quantHint);
    void startMarketDownload();

    ModelManager* modelMgr_ = nullptr;
    AppConfig savedCfg_;
    std::string hfMirrorUrl_;
    std::string hfToken_;
    int mirrorIdx_ = 0; // 0 = Hugging Face, 1 = hf-mirror.com

    ModelsChangedCallback onModelsChanged_;
    MirrorChangedCallback onMirrorChanged_;
    BeforeDeleteCallback onBeforeDelete_;
    ModelsChangedCallback onBackgroundDeleteDone_;

    std::shared_ptr<settings_ui::AsyncMailbox<AsyncMsg>> mailbox_;
    std::unique_ptr<AddManualModelDialog> manualDlg_;
    std::unique_ptr<ConfirmDeleteDialog> deleteDlg_;

    int subTab_ = 0; // 0 = Installed, 1 = Official Catalog, 2 = Hugging Face
    int catalogFilter_ = 0; // 0 = All, 1 = Vision, 2 = Translators, 3 = Speech, 4 = Voice (TTS)

    std::vector<InstalledModel> installedModels_;
    uint64_t totalStorageBytes_ = 0;
    uint64_t freeDiskBytes_ = 0;
    DownloadStateSnapshot dlSnap_;

    bool marketBusy_ = false;
    std::wstring marketStatus_;
    int marketStatusKind_ = 0;
    std::vector<MarketSearchHit> marketSearchHits_;
    MarketRepoInspect marketInspect_;
    int selectedQuantIdx_ = 0;

    std::wstring noticeText_;
    int noticeKind_ = 0;

    float scrollY_ = 0.0f;
    float maxScrollY_ = 0.0f;
    float bodyContentH_ = 0.0f;

    HWND edMarketQuery_ = nullptr;

    RectF rHeaderStorage_{}, rBodyView_{}, rFooterNotice_{};
    RectF rInstalledCard_{}, rInstalledSecRow_{}, rInstalledNote_{}, rInstalledEmpty_{};
    RectF rCatalogHdrRow_{}, rCatalogFilterSeg_{};
    RectF rMarketCard_{}, rMarketSec_{}, rMarketSub_{}, rEdMarketQuery_{}, rMarketStatus_{};
    RectF rMarketInspectHdr_{}, rMarketDownloadBtn_{};
    RectF rMarketLookupBtn_{}, rMarketCancelDlBtn_{};
    std::vector<InstalledRowLayout> installedRows_;
    std::vector<CatalogCardLayout> catalogCards_;
    std::vector<MarketRowLayout> marketHitRows_, marketQuantRows_;

    uint64_t modelObsToken_ = 0;
    LatestCancelSlot marketReqSlot_;
    std::shared_ptr<std::atomic<bool>> deleteBusy_ = std::make_shared<std::atomic<bool>>(false);
    settings_ui::JoinableTaskGroup asyncTasks_;
};

} // namespace hoverdict
