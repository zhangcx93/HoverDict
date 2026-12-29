#pragma once

#include "common/types.h"
#include "dict/dict_codec.h"
#include "platform/mapped_file.h"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace hoverdict {

// Native MDict (.mdx v1.2 / v2.0) reader with RIPEMD-128 keyblock decryption,
// zlib record decompression, @@@LINK redirect resolution, and HTML text extraction.
class MdxReader : public IDictReader {
public:
    MdxReader() = default;
    ~MdxReader() override { close(); }

    bool open(const std::wstring& mdxPath, const std::string& accent = "us");
    void close();
    const std::string& name() const override { return title_; }
    size_t entryCount() const override { return entries_.size(); }

    bool lookupExact(const std::string& lowerKey, DictEntry& outEntry) const override;
    bool containsExact(const std::string& lowerKey) const override;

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
    std::shared_ptr<const std::vector<uint8_t>> readRecordBlock(size_t blockIdx) const;
    std::string decodeRecordText(const uint8_t* data, size_t len) const;

    bool loaded_ = false;
    std::wstring path_;
    platform::MappedFile file_;
    std::string title_ = "MDict";
    std::string accent_ = "us";
    bool isV2_ = true;
    bool isUtf16_ = false;
    int encrypted_ = 0;

    std::vector<KeyEntry> entries_;
    std::vector<RecordBlockInfo> recordBlocks_;

    BlockLruCache<size_t, 16> cache_;
};

} // namespace hoverdict
