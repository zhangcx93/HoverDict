#pragma once

#include "ai/model_manager.h"
#include "common/i18n.h"
#include "common/types.h"
#include "dict/dict_downloader.h"
#include "ui/d2d_widgets.h"
#include "ui/settings/dict_catalog_dialog.h"
#include "ui/tray_icon.h"
#include "ui/window_chrome.h"

#include <windows.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace hoverdict {

class OnboardingWindow {
public:
    // Invoked when the user finishes or closes the onboarding tutorial.
    // `openSettingsAfter` is true if the user chose to configure Cloud API / Ollama in Settings immediately.
    using CompleteCallback = std::function<void(const AppConfig& updatedCfg, bool openSettingsAfter)>;

    OnboardingWindow();
    ~OnboardingWindow();

    bool show(HINSTANCE hInst,
              const AppConfig& currentCfg,
              DictDownloader* dictDownloader,
              ModelManager* modelManager,
              CompleteCallback onComplete);

    void close();
    bool isOpen() const { return hwnd_ != nullptr && IsWindowVisible(hwnd_); }
    HWND hwnd() const { return hwnd_; }

    // QA / screenshot helpers
    void setStep(int step);
    int currentStep() const { return step_; }
    bool saveSnapshotPng(const std::wstring& path);

private:
    enum class HitKind {
        None = 0,
        StepPill,
        SourceLangChip,
        TargetLangPicker,
        TargetLangItem,
        DictDownloadBtn,
        DictCancelBtn,
        DictImportBtn,
        DictBrowseAllBtn,
        ModelDownloadBtn,
        ModelCancelBtn,
        ModelAltCloudBtn,
        ModelAltOfflineBtn,
        BackBtn,
        SkipBtn,
        NextOrFinishBtn
    };

    struct HitRegion {
        RectF rect{};
        HitKind kind = HitKind::None;
        int index = -1;
        std::string id;
        bool inViewport = false; // true = fixed header/footer/dropdown coords; false = scrollable doc coords
    };

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    void render(HDC targetDc = nullptr);
    void updateScrollBounds();
    void toggleSourceLang(const std::string& code);
    bool isSourceLangSelected(const std::string& code) const;
    void addDictPathUnique(const std::string& storedPath);
    bool isDictConfiguredOrInstalled(const OfficialDictSpec& spec) const;
    bool isModelInstalled(const std::string& modelId) const;
    void refreshInstalledModels();
    void handleClick(const HitRegion& hit);
    void openDictCatalogDialog();
    void rebindDictDownloaderObserver();
    void finishWizard(bool openSettingsAfter);

    HINSTANCE hInst_ = nullptr;
    HWND hwnd_ = nullptr;
    AppIconHandles appIcons_;
    float dpiScale_ = 1.0f;
    float clientW_ = 700.0f;
    float clientH_ = 580.0f;

    ui::D2DSurface surf_;
    ui::CustomWindowChrome chrome_{ ui::kTitleBarH };

    AppConfig workingCfg_;
    UiLang uiLang_ = UiLang::En;
    bool dark_ = true;
    int step_ = 0; // 0..3

    DictDownloader* dictDownloader_ = nullptr;
    ModelManager* modelManager_ = nullptr;
    std::unique_ptr<DictCatalogDialog> dictDlg_;
    CompleteCallback onComplete_;
    bool completedFired_ = false;
    bool openSettingsAfter_ = false;

    std::vector<InstalledModel> installedModels_;
    DictDownloadSnapshot dictDlSnap_;
    DownloadStateSnapshot modelDlSnap_;

    // Dropdown overlay for Step 1 "Translate To"
    bool targetDropOpen_ = false;
    RectF targetDropRect_{};
    int targetDropHover_ = -1;

    // Scroll & hover state
    float scrollY_ = 0.0f;
    float maxScrollY_ = 0.0f;
    float docHeight_ = 0.0f;
    std::vector<HitRegion> hits_;
    HitKind hoverKind_ = HitKind::None;
    int hoverIndex_ = -1;
    std::string hoverId_;
    bool trackingMouse_ = false;
    std::wstring statusNotice_;
};

} // namespace hoverdict
