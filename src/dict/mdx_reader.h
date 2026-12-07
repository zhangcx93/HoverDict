#pragma once

#include "common/types.h"
#include <cstdint>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace hoverdict {

// Native MDict (.mdx v1.2 / v2.0) reader with RIPEMD-128 keyblock decryption,
// zlib record decompression, @@@LINK redirect resolution, and HTML text extraction.
class MdxReader {
public:
    MdxReader() = default;
    ~MdxReader() = default;

    bool open(const std::wstring& mdxPath);
    bool isOpen() const { return loaded_; }
    const std::string& name() const { return title_; }
    size_t entryCount() const { return entries_.size(); }

    bool lookupExact(const std::string& lowerKey, DictEntry& outEntry) const;

private:
    struct KeyEntry {
        std::string keyLower;
        std::string headword;
        uint64_t recordOffset = 0;
        uint32_t recordLength = 0;
    };

    struct RecordBlockInfo {
        uint64_t compOffset = 0;
        uint64_t compSize = 0;
        uint64_t decompOffset = 0;
        uint64_t decompSize = 0;
    };

    bool lookupInternal(const std::string& lowerKey, DictEntry& outEntry, int depth) const;
    bool readRecordBlock(size_t blockIdx, std::vector<uint8_t>& outBlock) const;
    std::string decodeRecordText(const uint8_t* data, size_t len) const;

    bool loaded_ = false;
    std::wstring path_;
    std::string title_ = "MDict";
    bool isV2_ = true;
    bool isUtf16_ = false;
    int encrypted_ = 0;

    std::vector<KeyEntry> entries_;
    std::vector<RecordBlockInfo> recordBlocks_;

    mutable std::mutex ioMu_;
    mutable std::list<size_t> lru_;
    mutable std::unordered_map<size_t, std::pair<std::vector<uint8_t>, std::list<size_t>::iterator>> cache_;
};

} // namespace hoverdict
