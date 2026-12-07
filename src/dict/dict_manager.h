#pragma once

#include "common/types.h"
#include "dict/hdict_reader.h"
#include "dict/stardict_reader.h"
#include "dict/mdx_reader.h"

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace hoverdict {

class DictManager {
public:
    DictManager() = default;
    ~DictManager() = default;

    // Loads dictionaries from config list (auto-detects .hdict, .ifo StarDict, .mdx MDict).
    void loadFromPaths(const std::vector<std::string>& paths);

    // Instant local dictionary lookup with morphological lemmatization (<0.2ms).
    DictEntry lookup(const std::string& rawWord) const;

    struct LoadedDictInfo {
        std::string name;
        std::string format;
        size_t entries = 0;
        std::string path;
    };
    std::vector<LoadedDictInfo> loadedInfo() const;

private:
    struct DictSlot {
        std::string format;
        std::string path;
        std::unique_ptr<HdictReader> hdict;
        std::unique_ptr<StarDictReader> stardict;
        std::unique_ptr<MdxReader> mdx;
    };

    using SlotList = std::vector<DictSlot>;
    bool lookupExactAcrossDicts(const SlotList& slots, const std::string& lowerKey, DictEntry& out) const;
    std::shared_ptr<const SlotList> snapshotSlots() const;

    mutable std::mutex mu_;
    std::shared_ptr<const SlotList> dicts_ = std::make_shared<const SlotList>();
};

} // namespace hoverdict
