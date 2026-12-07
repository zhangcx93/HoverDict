#pragma once

#include "common/types.h"
#include <windows.h>
#include <cstdint>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>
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
class HdictReader {
public:
    HdictReader() = default;
    ~HdictReader();

    HdictReader(const HdictReader&) = delete;
    HdictReader& operator=(const HdictReader&) = delete;

    bool open(const std::wstring& path);
    void close();
    bool isOpen() const { return view_ != nullptr; }
    const std::string& name() const { return dictName_; }
    uint32_t entryCount() const { return header_.numEntries; }

    // Exact lowercase key lookup (thread-safe).
    bool lookupExact(const std::string& lowerKey, DictEntry& outEntry) const;

private:
    bool readBlock(uint32_t blockIdx, std::vector<uint8_t>& outBlock) const;

    HANDLE file_ = INVALID_HANDLE_VALUE;
    HANDLE mapping_ = nullptr;
    const uint8_t* view_ = nullptr;
    uint64_t fileSize_ = 0;

    HdictHeader header_{};
    const HdictIndexEntry* index_ = nullptr;
    const char* keyPool_ = nullptr;
    const HdictBlockMeta* blocks_ = nullptr;
    std::string dictName_ = "ECDICT";

    // Tiny 16-block LRU cache for decompressed 8KB blocks
    mutable std::mutex cacheMu_;
    mutable std::list<uint32_t> lruOrder_;
    mutable std::unordered_map<uint32_t, std::pair<std::vector<uint8_t>, std::list<uint32_t>::iterator>> cache_;
};

// Helper used by DictManager and HdictReader to parse ECDICT newline-separated translation text
// into structured DictSense rows.
std::vector<DictSense> parseEcdictSenses(const std::string& zhBlock, const std::string& enBlock);

} // namespace hoverdict
