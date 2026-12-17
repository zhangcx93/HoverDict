#pragma once

#include "common/types.h"
#include "dict/dict_codec.h"
#include "platform/mapped_file.h"
#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict {

#pragma pack(push, 1)
struct HdictHeader {
    char     magic[8];          // "HDICT001"
    uint32_t version;           // 1
    uint32_t numEntries;
    uint32_t numBlocks;
    uint32_t blockSize;
    uint64_t indexOffset;
    uint64_t keyPoolOffset;
    uint64_t blockTableOffset;
    uint64_t nameOffset;
};

struct HdictIndexEntry {
    uint32_t keyOffset;
    uint32_t keyLen;
    uint32_t blockIdx;
    uint32_t offsetInBlock;
};

struct HdictBlockMeta {
    uint64_t fileOffset;
    uint32_t compressedSize;
    uint32_t uncompressedSize;
};
#pragma pack(pop)

// Memory-mapped, block-compressed binary dictionary reader (<0.05ms lookup).
class HdictReader : public IDictReader {
public:
    HdictReader() = default;
    ~HdictReader() override;

    HdictReader(const HdictReader&) = delete;
    HdictReader& operator=(const HdictReader&) = delete;

    bool open(const std::wstring& path);
    void close();
    bool isOpen() const { return file_.isOpen(); }
    const std::string& name() const override { return dictName_; }
    size_t entryCount() const override { return header_.numEntries; }

    // Exact lowercase key lookup (thread-safe).
    bool lookupExact(const std::string& lowerKey, DictEntry& outEntry) const override;
    bool containsExact(const std::string& lowerKey) const override;

private:
    const HdictIndexEntry* findIndexEntry(const std::string& lowerKey) const;
    std::shared_ptr<const std::vector<uint8_t>> readBlock(uint32_t blockIdx) const;

    platform::MappedFile file_;
    const uint8_t* view_ = nullptr;
    uint64_t fileSize_ = 0;

    HdictHeader header_{};
    const HdictIndexEntry* index_ = nullptr;
    const char* keyPool_ = nullptr;
    const HdictBlockMeta* blocks_ = nullptr;
    std::string dictName_ = "ECDICT";

    // 24-block LRU cache for decompressed 8KB blocks
    BlockLruCache<uint32_t, 24> cache_;
};

// Helper used by DictManager and HdictReader to parse ECDICT newline-separated translation text
// into structured DictSense rows.
std::vector<DictSense> parseEcdictSenses(const std::string& zhBlock, const std::string& enBlock);

} // namespace hoverdict
