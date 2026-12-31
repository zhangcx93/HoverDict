#pragma once

#include "ai/model_manager.h"
#include "audio/tts_engine.h"
#include "common/types.h"
#include "common/updater.h"
#include "dict/dict_downloader.h"

#include <functional>
#include <memory>

namespace hoverdict {

class MacSettingsWindow {
public:
    using ApplyCallback = std::function<void(const AppConfig&)>;
    using BeforeDeleteModelCallback = std::function<void(const InstalledModel&)>;
    using OpenOnboardingCallback = std::function<void()>;
    using ApplyUpdateRestartCallback = std::function<void()>;
    using PreviewTtsCallback = std::function<uint64_t(const TtsPreviewRequest&, TtsEngine::PreviewCallback)>;
    using CancelPreviewTtsCallback = std::function<void()>;

    MacSettingsWindow();
    ~MacSettingsWindow();

    void setTtsPreviewCallbacks(PreviewTtsCallback onPreview, CancelPreviewTtsCallback onCancel);

    void show(const AppConfig& currentCfg,
              ModelManager* modelMgr,
              ApplyCallback onApply,
              BeforeDeleteModelCallback onBeforeDelete,
              DictDownloader* dictDownloader,
              OpenOnboardingCallback onOpenOnboarding,
              UpdateManager* updateMgr = nullptr,
              ApplyUpdateRestartCallback onApplyUpdateAndRestart = nullptr,
              int initialTab = -1);

    void close();
    void syncRuntimeState(const AppConfig& liveCfg);
    void setClosedCallback(std::function<void()> cb);
    bool isOpen() const;
    bool isVisible() const;
    bool isMinimized() const;
    void bringToFront();

    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

} // namespace hoverdict
