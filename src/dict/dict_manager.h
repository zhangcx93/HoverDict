#pragma once

#include "common/types.h"
#include "dict/dict_codec.h"

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace hoverdict {

class DictManager {
public:
    DictManager() = default;
    ~DictManager() = default;

    void loadFromPaths(const std::vector<std::string>& paths);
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
        std::unique_ptr<IDictReader> reader;
    };

    using SlotList = std::vector<DictSlot>;
    bool lookupExactAcrossDicts(const SlotList& slots, const std::string& lowerKey, DictEntry& out) const;
    std::shared_ptr<const SlotList> snapshotSlots() const;

    mutable std::mutex mu_;
    std::shared_ptr<const SlotList> dicts_ = std::make_shared<const SlotList>();
};

} // namespace hoverdict
