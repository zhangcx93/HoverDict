#include "dict/hdict_reader.h"
#include "dict/phonetic_utils.h"
#include "common/log.h"
#include "common/utf8.h"

#include <miniz.h>
#include <algorithm>
#include <cstring>

namespace hoverdict {

namespace {

std::vector<std::string> splitLines(const std::string& s) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start < s.size()) {
        size_t pos = s.find('\n', start);
        if (pos == std::string::npos) pos = s.size();
        std::string line = trimAscii(s.substr(start, pos - start));
        if (!line.empty()) out.push_back(std::move(line));
        start = pos + 1;
    }
    return out;
}

bool isPosPrefix(const std::string& tok) {
    static const char* kPos[] = {
        "n.", "v.", "vt.", "vi.", "a.", "adj.", "ad.", "adv.", "prep.", "conj.",
        "pron.", "int.", "interj.", "art.", "num.", "aux.", "abbr.", "pl.", "na."
    };
    std::string low = toLowerAscii(tok);
    for (const char* p : kPos) {
        if (low == p) return true;
    }
    return false;
}

} // namespace

std::vector<DictSense> parseEcdictSenses(const std::string& zhBlock, const std::string& enBlock) {
    std::vector<DictSense> senses;
    auto zhLines = splitLines(zhBlock);
    auto enLines = splitLines(enBlock);

    for (size_t i = 0; i < zhLines.size(); ++i) {
        std::string line = zhLines[i];
        DictSense s;
        // Detect leading POS token like "n. " or "vt. " or "[计] "
        size_t sp = line.find(' ');
        if (sp != std::string::npos && sp <= 7) {
            std::string first = line.substr(0, sp);
            if (isPosPrefix(first)) {
                s.pos = first;
                s.zh = trimAscii(line.substr(sp + 1));
            }
        }
        if (s.zh.empty()) {
            // Also check POS without space like "n.苹果"
            size_t dot = line.find('.');
            if (dot != std::string::npos && dot > 0 && dot <= 6) {
                std::string cand = line.substr(0, dot + 1);
                if (isPosPrefix(cand)) {
                    s.pos = cand;
                    s.zh = trimAscii(line.substr(dot + 1));
                }
            }
        }
        if (s.zh.empty()) {
            s.zh = line;
        }
        senses.push_back(std::move(s));
    }

    // If Chinese definitions are empty (e.g. English-only entries or enSenses), parse English WordNet lines
    if (senses.empty()) {
        auto mapWordNetPos = [](const std::string& tok) -> std::string {
            if (tok == "n") return "n.";
            if (tok == "v") return "v.";
            if (tok == "a" || tok == "s") return "adj.";
            if (tok == "r") return "adv.";
            return {};
        };
        for (size_t i = 0; i < std::min<size_t>(enLines.size(), 4); ++i) {
            DictSense s;
            std::string line = enLines[i];
            size_t sp = line.find(' ');
            if (sp != std::string::npos && sp <= 7) {
                std::string first = line.substr(0, sp);
                if (isPosPrefix(first)) {
                    s.pos = first;
                    s.zh = trimAscii(line.substr(sp + 1));
                } else {
                    std::string wn = mapWordNetPos(toLowerAscii(first));
                    if (!wn.empty()) {
                        s.pos = wn;
                        s.zh = trimAscii(line.substr(sp + 1));
                    } else {
                        s.zh = line;
                    }
                }
            } else {
                s.zh = line;
            }
            senses.push_back(std::move(s));
        }
    }
    return senses;
}

HdictReader::~HdictReader() {
    close();
}

void HdictReader::close() {
    file_.close();
    view_ = nullptr;
    index_ = nullptr;
    keyPool_ = nullptr;
    blocks_ = nullptr;
    fileSize_ = 0;
    cache_.clear();
}

bool HdictReader::open(const std::wstring& path) {
    close();
    if (!file_.open(wideToUtf8(path)) || file_.size() < sizeof(HdictHeader)) {
        close();
        return false;
    }
    view_ = file_.data();
    fileSize_ = file_.size();

    std::memcpy(&header_, view_, sizeof(HdictHeader));
    if (std::memcmp(header_.magic, "HDICT001", 8) != 0 || header_.version != 1) {
        logErr("Invalid HDICT magic/version");
        close();
        return false;
    }

    uint64_t indexEnd = header_.indexOffset + static_cast<uint64_t>(header_.numEntries) * sizeof(HdictIndexEntry);
    uint64_t blockEnd = header_.blockTableOffset + static_cast<uint64_t>(header_.numBlocks) * sizeof(HdictBlockMeta);
    if (indexEnd > fileSize_ || blockEnd > fileSize_ || header_.keyPoolOffset > fileSize_) {
        logErr("Corrupt HDICT offsets");
        close();
        return false;
    }

    index_ = reinterpret_cast<const HdictIndexEntry*>(view_ + header_.indexOffset);
    keyPool_ = reinterpret_cast<const char*>(view_ + header_.keyPoolOffset);
    blocks_ = reinterpret_cast<const HdictBlockMeta*>(view_ + header_.blockTableOffset);

    if (header_.nameOffset + 2 <= fileSize_) {
        uint16_t nlen = 0;
        std::memcpy(&nlen, view_ + header_.nameOffset, 2);
        if (header_.nameOffset + 2 + nlen <= fileSize_ && nlen > 0) {
            dictName_.assign(reinterpret_cast<const char*>(view_ + header_.nameOffset + 2), nlen);
        }
    }

    logInfo("Loaded HDICT '" + dictName_ + "' (" + std::to_string(header_.numEntries) + " entries)");
    return true;
}

std::shared_ptr<const std::vector<uint8_t>> HdictReader::readBlock(uint32_t blockIdx) const {
    if (blockIdx >= header_.numBlocks) return nullptr;
    if (auto cached = cache_.getShared(blockIdx)) return cached;

    const HdictBlockMeta& meta = blocks_[blockIdx];
    if (meta.fileOffset + meta.compressedSize > fileSize_) return nullptr;

    auto raw = std::make_shared<std::vector<uint8_t>>(meta.uncompressedSize);
    mz_ulong dstLen = meta.uncompressedSize;
    if (mz_uncompress(raw->data(), &dstLen, view_ + meta.fileOffset, meta.compressedSize) != MZ_OK ||
        dstLen != meta.uncompressedSize) {
        return nullptr;
    }

    std::shared_ptr<const std::vector<uint8_t>> cptr = std::move(raw);
    cache_.putShared(blockIdx, cptr);
    return cptr;
}

const HdictIndexEntry* HdictReader::findIndexEntry(const std::string& lowerKey) const {
    if (!view_ || header_.numEntries == 0 || lowerKey.empty()) return nullptr;

    // Binary search sorted index
    uint32_t lo = 0;
    uint32_t hi = header_.numEntries;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const HdictIndexEntry& e = index_[mid];
        if (static_cast<uint64_t>(header_.keyPoolOffset) + e.keyOffset + e.keyLen > fileSize_) return nullptr;
        const char* k = keyPool_ + e.keyOffset;
        size_t minLen = std::min<size_t>(e.keyLen, lowerKey.size());
        int cmp = std::memcmp(k, lowerKey.data(), minLen);
        if (cmp == 0) {
            if (e.keyLen < lowerKey.size()) cmp = -1;
            else if (e.keyLen > lowerKey.size()) cmp = 1;
        }
        if (cmp < 0) lo = mid + 1;
        else hi = mid;
    }

    if (lo >= header_.numEntries) return nullptr;
    const HdictIndexEntry& hit = index_[lo];
    if (static_cast<uint64_t>(header_.keyPoolOffset) + hit.keyOffset + hit.keyLen > fileSize_) return nullptr;
    if (hit.keyLen != lowerKey.size() ||
        std::memcmp(keyPool_ + hit.keyOffset, lowerKey.data(), lowerKey.size()) != 0) {
        return nullptr;
    }
    return &hit;
}

bool HdictReader::containsExact(const std::string& lowerKey) const {
    return findIndexEntry(lowerKey) != nullptr;
}

bool HdictReader::lookupExact(const std::string& lowerKey, DictEntry& outEntry) const {
    const HdictIndexEntry* hit = findIndexEntry(lowerKey);
    if (!hit) return false;

    auto blockPtr = readBlock(hit->blockIdx);
    if (!blockPtr) return false;
    const auto& block = *blockPtr;

    size_t pos = hit->offsetInBlock;
    auto readStr = [&](std::string& dst) -> bool {
        if (pos + 2 > block.size()) return false;
        uint16_t len = 0;
        std::memcpy(&len, block.data() + pos, 2);
        pos += 2;
        if (pos + len > block.size()) return false;
        dst.assign(reinterpret_cast<const char*>(block.data() + pos), len);
        pos += len;
        return true;
    };

    std::string headword, phonetic, tags, lemma, zh, en;
    if (!readStr(headword) || !readStr(phonetic) || !readStr(tags) ||
        !readStr(lemma) || !readStr(zh) || !readStr(en)) {
        return false;
    }

    outEntry = DictEntry{};
    outEntry.found = true;
    outEntry.headword = headword.empty() ? lowerKey : headword;
    const bool isCedict = (dictName_ == "CC-CEDICT");
    if (isCedict) {
        outEntry.phonetic = convertNumberedPinyinToToneMarks(phonetic, true);
        if (zh.find('[') != std::string::npos) zh = convertInlineBracketedPinyin(zh);
        if (en.find('[') != std::string::npos) en = convertInlineBracketedPinyin(en);
    } else {
        outEntry.phonetic = normalizePhoneticForWord(outEntry.headword, phonetic);
    }
    outEntry.tags = std::move(tags);
    outEntry.lemma = std::move(lemma);
    outEntry.source = dictName_;
    outEntry.senses = parseEcdictSenses(zh, en);
    if (!en.empty() && !zh.empty()) {
        outEntry.enSenses = parseEcdictSenses("", en);
    }
    if (outEntry.senses.empty() && !zh.empty()) {
        outEntry.rawFallback = zh;
    }
    return true;
}

} // namespace hoverdict
