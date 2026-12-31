#pragma once

#include "ai/model_manager.h"
#include "common/types.h"
#include "dict/dict_downloader.h"

#include <functional>
#include <memory>

namespace hoverdict {

// macOS 4-step Onboarding & Permissions Wizard:
//   1. Languages (UI, reading languages, translate-to target)
//   2. macOS Permissions (Accessibility first = instant, Screen Recording second = quick relaunch with auto-resume)
//   3. Dictionaries (macOS System Dictionary ready out of box + optional ECDICT) & AI Provider
//   4. Ready to Hover cheatsheet (Trackpad 3-finger tap, Option hold, Option+LeftDrag snip)
class MacOnboardingWindow {
public:
    using FinishCallback = std::function<void(const AppConfig& updatedCfg, bool openSettingsAfter)>;
    using ProgressCallback = std::function<void(const AppConfig& draftCfg)>;

    MacOnboardingWindow();
    ~MacOnboardingWindow();

    void show(const AppConfig& currentCfg,
              DictDownloader* dictDownloader,
              ModelManager* modelMgr,
              FinishCallback onFinish,
              std::function<void()> onPermissionsGranted = nullptr,
              ProgressCallback onSaveProgress = nullptr);
    void close();
    void syncRuntimeState(const AppConfig& liveCfg);
    void setClosedCallback(std::function<void()> cb);
    bool isOpen() const;
    bool isVisible() const;
    void refreshPermissions();

    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

} // namespace hoverdict
