#pragma once

#include "common/i18n.h"
#include "dict/dict_downloader.h"
#include "ui/settings/native_modal_dialog.h"

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace hoverdict {

// Native Direct2D modal popup for browsing & downloading 300+ open-source offline dictionaries
// filtered by Source Language -> Target Language + keyword search.
class DictCatalogDialog : public NativeModalDialogBase {
public:
    using DictAddedCallback = std::function<void(const std::string& storedPath)>;
    using ClosedCallback = std::function<void()>;

    ~DictCatalogDialog() override;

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

    struct DropOption {
        std::string code;   // "" for All Languages
        std::wstring label;
        bool selected = false;
    };

    struct RowLayout {
        int filteredIdx = -1;
        RectF rowRect{};
        RectF btnRect{};
        RectF barRect{};
        bool isInstalled = false;
        bool isDownloading = false;
    };

    struct AsyncMsg {
        enum class Type { CatalogLoaded, DownloadUpdate } type = Type::CatalogLoaded;
        bool ok = false;
        std::vector<OfficialDictSpec> catalog;
        DictDownloadSnapshot dlSnap;
    };

    struct Mailbox {
        std::atomic<bool> cancelled{ false };
        std::atomic<HWND> hwnd{ nullptr };
        std::mutex mu;
        std::deque<AsyncMsg> items;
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
    bool onEscapeKey() override;
    void onDialogClosed() override;

    void startLiveCatalogFetch();
    void rebuildFilteredList();
    bool isSpecInstalled(const OfficialDictSpec& spec) const;
    void openDrop(DropKind kind, const RectF& anchor);
    void closeDrop();
    void pickDropItem(int idx);
    void renderDropOverlay(const ui::UiPainter& p) const;

    UiLang uiLang_ = UiLang::En;
    DictDownloader* downloader_ = nullptr;
    std::vector<std::string> existingDicts_;
    DictAddedCallback onDictAdded_;
    ClosedCallback onClosed_;
    std::shared_ptr<Mailbox> mailbox_;

    std::vector<OfficialDictSpec> fullCatalog_;
    std::vector<OfficialDictSpec> filtered_;
    bool catalogLoading_ = false;
    bool liveCatalogLoaded_ = false;

    std::string sourceFilter_; // "" = All Languages
    std::string targetFilter_; // "" = All Languages
    std::string searchQuery_;
    DictDownloadSnapshot dlSnap_;
    std::wstring noticeText_;
    int noticeKind_ = 0; // 0=neutral, 1=accent, 2=success, 3=warn

    HWND edSearch_ = nullptr;
    RectF rHeaderRow_{};
    RectF rFilterCard_{};
    ui::LabeledField fSourcePicker_{};
    ui::LabeledField fTargetPicker_{};
    RectF rSourcePicker_{};
    RectF rSwapBtn_{};
    RectF rTargetPicker_{};
    RectF rEdSearch_{};
    RectF rShowAllBtn_{};
    RectF rListView_{};
    RectF rFooterNotice_{};
    std::vector<RowLayout> rows_;
    float scrollY_ = 0.0f;
    float maxScrollY_ = 0.0f;
    float listContentH_ = 0.0f;

    DropKind activeDrop_ = DropKind::None;
    std::vector<DropOption> dropOpts_;
    RectF dropRect_{};
    int dropHoverIdx_ = -1;
    float dropScrollY_ = 0.0f;
    float dropMaxScrollY_ = 0.0f;
};

} // namespace hoverdict
