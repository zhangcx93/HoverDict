#pragma once

#include "ai/model_manager.h"
#include "common/types.h"
#include "dict/dict_downloader.h"

#include <functional>
#include <memory>

namespace hoverdict {

class MacSettingsWindow {
public:
    using ApplyCallback = std::function<void(const AppConfig&)>;
    using BeforeDeleteModelCallback = std::function<void(const InstalledModel&)>;
    using OpenOnboardingCallback = std::function<void()>;

    MacSettingsWindow();
    ~MacSettingsWindow();

    void show(const AppConfig& currentCfg,
              ModelManager* modelMgr,
              ApplyCallback onApply,
              BeforeDeleteModelCallback onBeforeDelete,
              DictDownloader* dictDownloader,
              OpenOnboardingCallback onOpenOnboarding);

    void close();

    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

} // namespace hoverdict
