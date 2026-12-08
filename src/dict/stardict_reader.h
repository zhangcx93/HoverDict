#pragma once

#include "common/types.h"
#include "dict/dict_codec.h"
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace hoverdict {

// Native StarDict (.ifo + .idx/.idx.gz + .dict/.dict.dz) reader with random-access dictzip support.
class StarDictReader : public IDictReader {
public:
    StarDictReader() = default;
    ~StarDictReader() override = default;

    bool open(const std::wstring& ifoPath);
    bool isOpen() const { return loaded_; }
    const std::string& name() const override { return bookName_; }
    size_t entryCount() const override { return entries_.size(); }

    bool lookupExact(const std::string& lowerKey, DictEntry& outEntry) const override;

private:
    struct EntryRef {
        std::string keyLower;
        std::string headword;
        uint64_t offset = 0;
        uint32_t size = 0;
    };

    bool loadIdx(const std::wstring& idxPath, bool isGzip, int offsetBits);
    bool initDictZip(const std::wstring& dzPath);
    bool readRawRecord(uint64_t offset, uint32_t size, std::string& outData) const;

    bool loaded_ = false;
    std::string bookName_ = "StarDict";
    std::string sameTypeSeq_;
    std::vector<EntryRef> entries_;

    std::wstring dictPath_;
    bool isDictZip_ = false;

    // DictZip RFC 1952 'RA' random-access metadata
    bool hasRaChunks_ = false;
    uint32_t dzChunkLen_ = 0;
    uint64_t dzDataStart_ = 0;
    std::vector<uint32_t> dzChunkSizes_;
    std::vector<uint64_t> dzChunkOffsets_;
    std::vector<uint8_t> plainFallbackBuf_; // Only used if .dict.dz lacks RA header

    mutable std::mutex ioMu_;
};

} // namespace hoverdict
