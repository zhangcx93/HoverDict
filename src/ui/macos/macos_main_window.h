#pragma once

#include "app/lookup_history.h"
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
        std::function<uint64_t(const std::string&, const std::string&)> onSpeak;
        std::function<void()> onStopSpeak;
        std::function<void()> onOpenSettings;
        std::function<void()> onOpenOnboarding;
        std::function<void()> onToggleHoverEnabled;
        std::function<void()> onStartSnip;
        std::function<void()> onToggleLiveCaption;
        std::function<uint64_t(uint64_t reqId, const std::string& query, bool isSentence, const DictEntry* dict)> onRecordManualSearch;
        std::function<void(uint64_t reqId, uint64_t itemId)> onBindManualAiToItem;
        std::function<void(uint64_t id)> onDeleteHistory;
        std::function<void()> onClearHistory;
        std::function<void()> onWindowClosed;
    };

    MacMainWindow();
    ~MacMainWindow();

    void init(const AppConfig& cfg, size_t totalDictEntries, const LookupHistoryStore* history,
              Callbacks cbs, bool hasSystemDict = false);
    void showAndFocus();
    void close();
    bool isOpen() const;
    bool isVisible() const;
    bool isMinimized() const;
    bool isHistoryRailVisible() const;

    void updateConfig(const AppConfig& cfg, size_t totalDictEntries, bool hasSystemDict = false);
    void setAiServerStatus(const std::string& statusText, bool ready);
    void applyAiResult(uint64_t reqId, const AiExplainResult& ai,
                       const DictEntry* correctedDict = nullptr, uint64_t resolvedHistoryId = 0);
    void cancelPendingAiLoading();
    void onHistoryUpdated(uint64_t affectedId, bool scrollRailToStart);
    void onTtsStateChanged(uint64_t gen, bool speaking);
    void setLiveCaptionActive(bool active);
    void refreshPermissionsBanner();

    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

} // namespace hoverdict
