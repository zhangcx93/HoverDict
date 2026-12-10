#pragma once

#include "common/i18n.h"
#include "common/json_lite.h"
#include "common/types.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace hoverdict {

enum class LookupOrigin : uint8_t {
    HoverPick = 0,
    ManualSearch = 1,
};

struct LookupHistoryItem {
    uint64_t id = 0;
    std::string query;             // Picked word or searched word/sentence
    bool isSentence = false;       // True when multi-word sentence query
    LookupOrigin origin = LookupOrigin::HoverPick;
    int64_t timestampMs = 0;       // Wall-clock Unix epoch ms

    // Pick context ("where it was picked")
    std::string sourceApp;         // Cleaned application / process name (e.g. "Safari", "Chrome")
    std::string sourceWindowTitle; // Window title under cursor when picked
    std::string sourceSentence;    // Raw OCR sentence captured at pick site (if any)

    // Concise 1-line cached preview for fast sidebar rendering without re-querying dictionaries
    std::string summaryPreview;
    std::string targetLanguage;

    // Cached LLM output from where it was picked (never regenerated on history click)
    bool hasAi = false;
    AiExplainResult ai;
};

// Cross-platform lookup history store with cached LLM explanations & pick context.
// Designed for UI-thread ownership + lock-free snapshot serialization onto background disk writers.
class LookupHistoryStore {
public:
    static constexpr size_t kDefaultMaxItems = 200;

    explicit LookupHistoryStore(size_t maxItems = kDefaultMaxItems) : maxItems_(maxItems) {}

    // Default persistence path inside platform::getUserDataDirUtf8()
    static std::string defaultFilePathUtf8();

    // Clean display helper: strips trailing ".exe" and trims whitespace.
    static std::string cleanSourceAppName(const std::string& processName);

    // Concise single-line sidebar preview preferring cached AI context meaning or first offline sense.
    static std::string buildSummaryPreview(const DictEntry* entry,
                                           const AiExplainResult* ai,
                                           const std::string& targetLang);

    // Formats concise relative timestamp ("now", "3m", "2h", "4d") in the given UI language.
    static std::string formatRelativeTime(int64_t timestampMs, int64_t nowMs, UiLang uiLang);

    // Formats concise pick-source label (e.g. "Safari · Nature" or "Chrome").
    static std::string formatPickLocation(const LookupHistoryItem& item);

    // Current wall-clock Unix epoch milliseconds.
    static int64_t nowEpochMs();

    // Builds clean plain-text summary suitable for clipboard Copy action.
    static std::string formatPlainTextForCopy(const std::string& query,
                                              bool isSentence,
                                              const DictEntry& dict,
                                              const AiExplainResult* ai,
                                              const std::string& targetLang);

    // Records or updates a hover word pick when its offline card is presented to the user.
    // Returns the affected item's unique ID (0 if ignored).
    uint64_t recordHoverOffline(uint64_t reqId,
                                const OcrHit& hit,
                                const DictEntry& entry,
                                const ScreenContext& screenCtx,
                                const std::string& targetLang,
                                int64_t timestampMs = 0);

    // Updates the bound hover pick (or creates a new item for Vision Fallback) with cached LLM output.
    // Returns the affected item's unique ID (0 if ignored).
    uint64_t updateHoverAi(uint64_t reqId,
                           const AiExplainResult& ai,
                           const DictEntry* correctedDict,
                           const ScreenContext& fallbackScreenCtx,
                           const std::string& targetLang,
                           int64_t timestampMs = 0);

    // Attaches Phase-2 refined bilingual alignments to a previously cached hover pick.
    // Returns the affected item's unique ID (0 if not found).
    uint64_t updateHoverAlignments(uint64_t reqId, const std::vector<WordAlignment>& alignments);

    // Records or updates a manual search submitted from the Main Window.
    // Returns the affected item's unique ID (0 if ignored).
    uint64_t recordManualSearch(uint64_t reqId,
                                const std::string& query,
                                bool isSentence,
                                const DictEntry* entry,
                                const std::string& targetLang,
                                int64_t timestampMs = 0);

    // Attaches cached LLM output to a manual search request or explicit on-demand item ID.
    // Returns the affected item's unique ID (0 if not found).
    uint64_t updateManualAi(uint64_t reqId,
                            const AiExplainResult& ai,
                            const DictEntry* updatedDict,
                            const std::string& targetLang);

    // Binds an on-demand AI request ID to an existing history item so its cached AI updates in place.
    void bindManualAiRequestToItem(uint64_t reqId, uint64_t itemId);

    // Deletes a single history item by ID. Returns true if removed.
    bool removeById(uint64_t id);

    // Clears all history items.
    void clear();

    const LookupHistoryItem* findById(uint64_t id) const;
    const std::vector<LookupHistoryItem>& items() const { return items_; }
    size_t size() const { return items_.size(); }
    bool empty() const { return items_.empty(); }

    // Serialization / persistence (atomic temp-file write safe for background worker)
    JsonValue serializeToJson() const;
    bool deserializeFromJson(const JsonValue& root);
    bool loadFromFile(const std::string& pathUtf8);
    static bool saveJsonSnapshotAtomic(const std::string& pathUtf8, const JsonValue& snapshot);
    bool saveToFile(const std::string& pathUtf8) const;

private:
    static std::string normalizeTextKey(const std::string& s, size_t maxBytes = 160);
    static std::string computeContextSignature(LookupOrigin origin,
                                               const std::string& sourceSentence,
                                               const std::string& aiSentence,
                                               const std::string& sourceApp,
                                               const std::string& sourceWindowTitle);
    int findDuplicateIndex(LookupOrigin origin,
                           const std::string& query,
                           const std::string& contextSig,
                           uint64_t excludeId = 0) const;
    int findIndexById(uint64_t id) const;
    uint64_t upsertItem(LookupOrigin origin, const std::string& query, bool isSentence,
                        const std::string& sig, int64_t ts,
                        const std::string& app, const std::string& win, const std::string& sent,
                        const DictEntry* entry, const AiExplainResult* ai,
                        const std::string& targetLang,
                        uint64_t reqId, std::unordered_map<uint64_t, uint64_t>& reqMap);
    void moveToFront(size_t idx);
    void trimToCapacity();
    void pruneReqBindings();

    size_t maxItems_ = kDefaultMaxItems;
    uint64_t nextId_ = 1;
    std::vector<LookupHistoryItem> items_; // Newest first
    std::unordered_map<uint64_t, uint64_t> hoverReqToItemId_;
    std::unordered_map<uint64_t, uint64_t> manualReqToItemId_;
};

} // namespace hoverdict
