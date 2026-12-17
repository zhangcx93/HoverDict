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

struct LookupContextEntry {
    int64_t timestampMs = 0;       // Most recent encounter timestamp (Unix epoch ms)
    std::string sourceSentence;    // Raw OCR sentence captured at pick site (if any)
    bool hasAi = false;
    AiExplainResult ai;            // Cached LLM output for this specific encounter

    std::string effectiveSentence() const {
        if (hasAi && ai.ok && !ai.sentence.text.empty()) return ai.sentence.text;
        return sourceSentence;
    }

    bool hasContent() const {
        return !sourceSentence.empty() ||
               (hasAi && ai.ok && (!ai.contextMeaning.empty() || ai.hasSentence()));
    }
};

struct LookupHistoryItem {
    uint64_t id = 0;
    std::string query;             // Picked word (corrected if typo/OCR fix) or searched word/sentence
    bool isSentence = false;       // True when multi-word sentence query
    LookupOrigin origin = LookupOrigin::HoverPick;
    int64_t timestampMs = 0;       // Wall-clock Unix epoch ms of latest lookup
    int lookupCount = 1;           // Total times this word/query was looked up

    // Latest encounter mirror (kept synchronized with contexts[0] when contexts is non-empty)
    std::string sourceSentence;
    std::string targetLanguage;
    bool hasAi = false;
    AiExplainResult ai;

    // Distinct contextual encounters for this word, sorted newest-first (latest sentence/meaning on top).
    std::vector<LookupContextEntry> contexts;
};

// Cross-platform lookup history store with per-word deduplication, pickup counts,
// and newest-first distinct contextual encounter lists.
class LookupHistoryStore {
public:
    static constexpr size_t kDefaultMaxItems = 200;
    static constexpr size_t kMaxContextsPerItem = 16;

    explicit LookupHistoryStore(size_t maxItems = kDefaultMaxItems) : maxItems_(maxItems) {}

    // Default persistence path inside platform::getUserDataDirUtf8()
    static std::string defaultFilePathUtf8();

    // Formats concise relative timestamp ("now", "3m", "2h", "4d") in the given UI language.
    static std::string formatRelativeTime(int64_t timestampMs, int64_t nowMs, UiLang uiLang);

    // Returns true when two sentences represent the same/near-duplicate context rather than drastically different ones.
    static bool areSentencesSimilar(const std::string& a, const std::string& b);

    // Returns true when two contextual meanings express the same core sense (used to collapse redundant
    // sentence-less encounters such as standalone picks duplicating a sentence-backed encounter).
    static bool areMeaningsSimilar(const std::string& a, const std::string& b);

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
                                const std::string& targetLang,
                                int64_t timestampMs = 0);

    // Updates the bound hover pick (or creates/merges a corrected or Vision Fallback item) with cached LLM output.
    // Returns the affected item's unique ID (0 if ignored).
    uint64_t updateHoverAi(uint64_t reqId,
                           const AiExplainResult& ai,
                           const DictEntry* correctedDict,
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
    std::vector<LookupHistoryItem> snapshotItems() const { return items_; }
    size_t size() const { return items_.size(); }
    bool empty() const { return items_.empty(); }

    // Serialization / persistence (atomic temp-file write safe for background worker)
    static JsonValue serializeItemsToJson(const std::vector<LookupHistoryItem>& items);
    JsonValue serializeToJson() const;
    bool deserializeFromJson(const JsonValue& root);
    bool loadFromFile(const std::string& pathUtf8);
    static bool saveJsonSnapshotAtomic(const std::string& pathUtf8, const JsonValue& snapshot);
    bool saveToFile(const std::string& pathUtf8) const;

private:
    struct HoverReqBinding {
        uint64_t itemId = 0;
        bool createdNewItem = false;
        int64_t timestampMs = 0;
        std::string rawSentence;
    };

    struct ManualReqBinding {
        uint64_t itemId = 0;
        bool createdNewItem = false;
        int64_t timestampMs = 0;
    };

    static std::string normalizeTextKey(const std::string& s, size_t maxBytes = 160);
    static AiExplainResult sanitizeAiForHistory(const AiExplainResult& ai);
    static void mergeContextEntry(LookupHistoryItem& item, LookupContextEntry incoming);
    static void syncLatestContextFields(LookupHistoryItem& item);

    int findIndexByQuery(const std::string& query, uint64_t excludeId = 0) const;
    int findIndexById(uint64_t id) const;
    uint64_t upsertHistoryItem(const std::string& query, bool isSentence, LookupOrigin origin,
                               int64_t ts, const std::string& targetLang,
                               LookupContextEntry* ctx, bool& outCreated);
    void moveToFront(size_t idx);
    void trimToCapacity();
    void pruneReqBindings();

    size_t maxItems_ = kDefaultMaxItems;
    uint64_t nextId_ = 1;
    std::vector<LookupHistoryItem> items_; // Newest first, unique by normalized query
    std::unordered_map<uint64_t, HoverReqBinding> hoverReqToBinding_;
    std::unordered_map<uint64_t, ManualReqBinding> manualReqToBinding_;
};

} // namespace hoverdict
