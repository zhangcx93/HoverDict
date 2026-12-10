#pragma once

#include "common/types.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace hoverdict {

class MacMainWindow {
public:
    struct Callbacks {
        std::function<DictEntry(const std::string&)> onOfflineLookup;
        std::function<void(uint64_t reqId, const std::string& query)> onAiQuery;
        std::function<uint64_t(const std::string&)> onSpeak;
        std::function<void()> onStopSpeak;
        std::function<void()> onOpenSettings;
        std::function<void()> onOpenOnboarding;
        std::function<void()> onToggleHoverEnabled;
        std::function<void()> onPreviewPopup;
        std::function<void()> onStartSnip;
    };

    MacMainWindow();
    ~MacMainWindow();

    void init(const AppConfig& cfg, size_t totalDictEntries, Callbacks cbs, bool hasSystemDict = false);
    void showAndFocus();
    void close();
    bool isVisible() const;

    void updateConfig(const AppConfig& cfg, size_t totalDictEntries, bool hasSystemDict = false);
    void setAiServerStatus(const std::string& statusText, bool ready);
    void applyAiResult(uint64_t reqId, const AiExplainResult& ai);
    void onTtsStateChanged(uint64_t gen, bool speaking);
    void refreshPermissionsBanner();

    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

} // namespace hoverdict
