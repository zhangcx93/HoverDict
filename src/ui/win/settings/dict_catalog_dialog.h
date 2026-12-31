#pragma once

#include "common/i18n.h"
#include "dict/dict_downloader.h"
#include "ui/win/settings/native_modal_dialog.h"

#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

namespace hoverdict {

// Native Direct2D modal popup for browsing & downloading 300+ open-source offline dictionaries
// filtered by Source Language -> Target Language + keyword search.
class DictCatalogDialog : public NativeModalDialogBase {
public:
    using DictAddedCallback = std::function<void(const std::string& storedPath)>;

    ~DictCatalogDialog() override;
    void waitForBackgroundTasks();
    settings_ui::JoinableTaskGroup& taskGroup() { return asyncTasks_; }

    bool show(HINSTANCE hInst,
              HWND owner,
              bool dark,
              UiLang uiLang,
              DictDownloader* downloader,
              const std::vector<std::string>& existingDictPaths,
              const std::string& initialSourceLang,
              const std::string& initialTargetLang,
              DictAddedCallback onDictAdded,
              ClosedCallback onClosed = nullptr);

private:
    enum class DropKind { None = 0, Source = 1, Target = 2 };

    struct RowLayout {
        int filteredIdx = -1;
        RectF rowRect{}, btnRect{}, barRect{};
        bool isInstalled = false;
        bool isDownloading = false;
    };

    struct AsyncMsg {
        enum class Type { CatalogLoaded, DownloadUpdate, InstalledSpecsScanned } type = Type::CatalogLoaded;
        bool ok = false;
        std::vector<OfficialDictSpec> catalog;
        std::unordered_set<std::string> installedIds;
        DictDownloadSnapshot dlSnap;
    };

    void onCreateControls() override;
    void onDestroyControls() override;
    void onComputeLayout() override;
    void onPositionEdits() override;
    void onRender(const ui::UiPainter& p) override;
    void onClickTarget(const ClickTarget& ct) override;
    bool onClickEditFrame(float x, float y) override;
    void onAsyncWake() override;
    void onEditChanged(HWND editHwnd) override;
    void onMouseWheel(int delta) override;
    bool onOverlayMouseMove(float x, float y) override;
    bool onOverlayClick(float x, float y) override;
    void onEditInteraction() override { closeDrop(); }
    bool onEscapeKey() override;

    void startLiveCatalogFetch();
    void rebuildFilteredList();
    void refreshInstalledSpecs();
    bool isSpecInstalled(const OfficialDictSpec& spec) const;
    void openDrop(DropKind kind, const RectF& anchor);
    void closeDrop();
    void pickDropItem(int idx);

    DictDownloader* downloader_ = nullptr;
    uint64_t dictObsToken_ = 0;
    std::vector<std::string> existingDicts_;
    std::unordered_set<std::string> installedSpecIds_;
    DictAddedCallback onDictAdded_;
    std::shared_ptr<settings_ui::AsyncMailbox<AsyncMsg>> mailbox_;
    settings_ui::JoinableTaskGroup asyncTasks_;

    std::vector<OfficialDictSpec> fullCatalog_;
    std::vector<OfficialDictSpec> filtered_;
    bool catalogLoading_ = false;
    bool liveCatalogLoaded_ = false;

    std::string sourceFilter_, targetFilter_, searchQuery_;
    DictDownloadSnapshot dlSnap_;
    std::wstring noticeText_;
    int noticeKind_ = 0;

    HWND edSearch_ = nullptr;
    RectF rHeaderRow_{}, rFilterCard_{}, rSwapBtn_{}, rEdSearch_{}, rShowAllBtn_{}, rListView_{}, rFooterNotice_{};
    ui::LabeledField fSourcePicker_{}, fTargetPicker_{};
    std::vector<RowLayout> rows_;
    float scrollY_ = 0.0f, maxScrollY_ = 0.0f, listContentH_ = 0.0f;

    settings_ui::DropdownOverlay dropdown_;
};

} // namespace hoverdict
