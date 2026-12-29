#pragma once

#include "common/types.h"
#include "dict/dict_codec.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace hoverdict {

class DictManager {
public:
    DictManager() = default;
    ~DictManager() = default;

    void loadFromPaths(const std::vector<std::string>& paths,
                       bool includeSystemDict = false,
                       const std::string& accent = "us",
                       bool firstMatchOnly = false);
    void setFirstMatchOnly(bool firstOnly) { firstMatchOnly_.store(firstOnly, std::memory_order_release); }
    bool firstMatchOnly() const { return firstMatchOnly_.load(std::memory_order_acquire); }
    DictEntry lookup(const std::string& rawWord) const;
    // Fast index-only existence check across loaded dictionaries + lemmatizer (zero block decompression for local readers).
    bool containsWord(const std::string& rawWord) const;
    // Fast O(log N) index-only existence check against local file dictionaries only (skips dynamic OS system dictionaries).
    bool hasLocalOfflineEntry(const std::string& rawWord) const;

    struct LoadedDictInfo {
        std::string name;
        std::string format;
        size_t entries = 0;
        std::string path;
    };
    std::vector<LoadedDictInfo> loadedInfo() const;
    bool hasSystemDictionary() const;

private:
    struct DictSlot {
        std::string format;
        std::string path;
        std::string headwordLang;
        std::unique_ptr<IDictReader> reader;
    };

    using SlotList = std::vector<DictSlot>;
    bool lookupExactAcrossDicts(const SlotList& slots, const std::string& lowerKey, DictEntry& out) const;
    std::shared_ptr<const SlotList> snapshotSlots() const;

    mutable std::mutex mu_;
    std::shared_ptr<const SlotList> dicts_ = std::make_shared<const SlotList>();
    std::atomic<bool> firstMatchOnly_{ false };
};

} // namespace hoverdict
