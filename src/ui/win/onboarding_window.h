#pragma once

#include "ai/model_manager.h"
#include "common/i18n.h"
#include "common/types.h"
#include "dict/dict_downloader.h"
#include "platform/win/window_driver_win.h"
#include "ui/win/d2d_widgets.h"
#include "ui/win/settings/dict_catalog_dialog.h"
#include "ui/win/settings/settings_widgets.h"
#include "ui/win/tray_icon.h"
#include "ui/win/window_chrome.h"

#include <windows.h>

#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

namespace hoverdict {

class OnboardingWindow {
public:
    using CompleteCallback = std::function<void(const AppConfig& updatedCfg, bool openSettingsAfter)>;

    OnboardingWindow();
    ~OnboardingWindow();

    bool show(HINSTANCE hInst,
              const AppConfig& currentCfg,
              DictDownloader* dictDownloader,
              ModelManager* modelManager,
              CompleteCallback onComplete);

    void close();
    void syncRuntimeState(const AppConfig& liveCfg);
    bool isOpen() const { return hwnd_ != nullptr && IsWindowVisible(hwnd_); }
    HWND hwnd() const { return hwnd_; }
    float dpiScale() const { return dpiScale_; }

    void setStep(int step);
    bool saveSnapshotPng(const std::wstring& path);

private:
    enum class HitKind {
        None = 0, StepPill, SourceLangChip, TargetLangPicker, TargetLangItem,
        DictDownloadBtn, DictCancelBtn, DictImportBtn, DictBrowseAllBtn,
        CloudModeGemini, CloudModeBailian, CloudModeOpenAi, CloudTestBtn,
        ModelDownloadBtn, ModelCancelBtn, ModelAltCloudBtn, ModelAltOfflineBtn,
        BackBtn, SkipBtn, NextOrFinishBtn
    };

    struct HitRegion {
        RectF rect{};
        HitKind kind = HitKind::None;
        int index = -1;
        std::string id;
        bool inViewport = false;
    };

    struct AsyncMsg {
        enum class Type { DictProgress, ModelProgress, StorageScan, CloudTest } type = Type::DictProgress;
        bool ok = false;
        uint64_t reqGen = 0;
        std::string text;
        DictDownloadSnapshot dictSnap;
        DownloadStateSnapshot modelSnap;
        std::vector<InstalledModel> models;
        std::unordered_set<std::string> installedDictIds;
        std::vector<std::string> discoveredDictPaths;
    };

    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    bool tickAnimation(const ui::FrameTime& ft);
    const HitRegion* findHit(float x, float y, bool forClick) const;
    bool isHov(HitKind k, int idx = -1, const std::string& id = "") const;

    void syncMetricsFromWindow();
    void updateScrollBounds();
    void createCloudKeyEdit();
    void updateCloudKeyCue();
    void positionNativeEdits();
    void applyOfficialCloudKeyFromEdit();
    void triggerOfficialCloudTest();
    void toggleSourceLang(const std::string& code);
    bool isSourceLangSelected(const std::string& code) const;
    void addDictPathUnique(const std::string& storedPath);
    bool isDictConfiguredOrInstalled(const OfficialDictSpec& spec) const;
    bool isModelInstalled(const std::string& modelId) const;
    void refreshInstalledAssetsAsync();
    void drainAsyncMailbox();
    void handleClick(const HitRegion& hit);
    void openDictCatalogDialog();
    void rebindDictDownloaderObserver();
    void finishWizard(bool openSettingsAfter);

    // Implemented in onboarding_steps.cpp
    void render(HDC targetDc = nullptr, bool isOffscreenCapture = false);
    void drawDownloadBanner(ui::VStack& page, const ui::UiPainter& p,
                            bool active, bool finished, bool ok,
                            const std::string& stageText, uint64_t downloaded, uint64_t total,
                            double bps, float fallbackFrac, HitKind cancelHit);
    void drawCatalogActionCard(ui::VStack& page, const ui::UiPainter& p,
                               float cardH, float gapBefore, float dlBtnW,
                               const std::wstring& nameW, const std::wstring& meta,
                               const std::wstring& summary, bool installed,
                               bool busy, bool thisBusy, bool primaryBtn,
                               HitKind dlKind, int hitIdx, const std::string& itemId);
    void renderStepLanguages(ui::VStack& page, const ui::UiPainter& p, float contentW, float bodyTop, float bodyBottom);
    void renderStepDicts(ui::VStack& page, const ui::UiPainter& p, float contentW);
    void renderStepModels(ui::VStack& page, const ui::UiPainter& p, float contentW);
    void renderStepReady(ui::VStack& page, const ui::UiPainter& p);

    HINSTANCE hInst_ = nullptr;
    HWND hwnd_ = nullptr;
    AppIconHandles appIcons_;
    float dpiScale_ = 1.0f;
    bool inDpiChange_ = false;
    float clientW_ = 700.0f;
    float clientH_ = 580.0f;

    ui::D2DSurface surf_;
    ui::CustomWindowChrome chrome_{ ui::kTitleBarH };
    settings_ui::NativeEditHost editHost_;
    HWND edCloudKey_ = nullptr;

    AppConfig workingCfg_;
    UiLang uiLang_ = UiLang::En;
    bool dark_ = true;
    bool hasTouchpad_ = false;
    int step_ = 0;

    CloudApiMode cloudOfficialMode_ = CloudApiMode::GeminiOfficial;
    bool suppressKeyChange_ = false;
    RectF cloudKeyFieldRect_{};
    std::wstring cloudTestStatus_;
    int cloudTestStatusKind_ = 0;
    LatestCancelSlot cloudTestSlot_;

    DictDownloader* dictDownloader_ = nullptr;
    ModelManager* modelManager_ = nullptr;
    uint64_t dictObsToken_ = 0;
    uint64_t modelObsToken_ = 0;
    std::shared_ptr<settings_ui::AsyncMailbox<AsyncMsg>> mailbox_;
    settings_ui::JoinableTaskGroup asyncTasks_;
    std::unique_ptr<DictCatalogDialog> dictDlg_;
    CompleteCallback onComplete_;
    bool completedFired_ = false;
    bool openSettingsAfter_ = false;

    std::vector<InstalledModel> installedModels_;
    std::unordered_set<std::string> installedDictIds_;
    std::vector<std::string> discoveredDictPaths_;
    DictDownloadSnapshot dictDlSnap_;
    DownloadStateSnapshot modelDlSnap_;

    bool targetDropOpen_ = false;
    RectF targetDropRect_{};
    int targetDropHover_ = -1;

    float docHeight_ = 0.0f;
    ui::SmoothScroller scroll_;
    platform::win32::WindowFrameDriver frameDriver_;
    std::vector<HitRegion> hits_;
    HitKind hoverKind_ = HitKind::None;
    int hoverIndex_ = -1;
    std::string hoverId_;
    bool trackingMouse_ = false;
    std::wstring statusNotice_;
};

} // namespace hoverdict
