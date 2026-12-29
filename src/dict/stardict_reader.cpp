#include "dict/stardict_reader.h"
#include "dict/dict_codec.h"
#include "dict/dict_html_parser.h"
#include "dict/hdict_reader.h"
#include "common/fs_utils.h"
#include "common/log.h"
#include "common/utf8.h"

#include <miniz.h>
#include <algorithm>
#include <cstring>
#include <fstream>

namespace hoverdict {

void StarDictReader::close() {
    loaded_ = false;
    dictFile_.close();
    entries_.clear();
    hasRaChunks_ = false;
    dzChunkSizes_.clear();
    dzChunkOffsets_.clear();
    plainFallbackBuf_.clear();
    chunkCache_.clear();
}

bool StarDictReader::open(const std::wstring& ifoPath, const std::string& accent) {
    close();
    accent_ = accent.empty() ? "us" : accent;

    std::ifstream f(fsPathFromWide(ifoPath));
    if (!f.is_open()) return false;

    std::string line;
    int offsetBits = 32;
    size_t expectedWords = 0;
    while (std::getline(f, line)) {
        line = trimAscii(line);
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trimAscii(line.substr(0, eq));
        std::string v = trimAscii(line.substr(eq + 1));
        if (k == "bookname") bookName_ = v;
        else if (k == "wordcount") expectedWords = static_cast<size_t>(std::strtoull(v.c_str(), nullptr, 10));
        else if (k == "idxoffsetbits") offsetBits = std::atoi(v.c_str());
        else if (k == "sametypesequence") sameTypeSeq_ = v;
    }

    // Derive stem from foo.ifo -> foo
    std::wstring stem = ifoPath;
    if (stem.size() >= 4 && stem.substr(stem.size() - 4) == L".ifo") {
        stem.resize(stem.size() - 4);
    }

    std::wstring idxPath = stem + L".idx";
    bool idxGz = false;
    if (!fileExistsW(idxPath)) {
        idxPath = stem + L".idx.gz";
        idxGz = true;
        if (!fileExistsW(idxPath)) return false;
    }

    std::wstring dzPath = stem + L".dict.dz";
    std::wstring rawDictPath = stem + L".dict";
    if (fileExistsW(dzPath)) {
        dictPath_ = dzPath;
        isDictZip_ = true;
        if (!initDictZip(dzPath)) { close(); return false; }
        if (hasRaChunks_ && !dictFile_.open(wideToUtf8(dzPath))) { close(); return false; }
    } else if (fileExistsW(rawDictPath)) {
        dictPath_ = rawDictPath;
        isDictZip_ = false;
        if (getFileSize64W(rawDictPath) > 0 && !dictFile_.open(wideToUtf8(rawDictPath))) {
            close();
            return false;
        }
    } else {
        return false;
    }

    entries_.reserve(expectedWords > 0 ? expectedWords : 1024);
    if (!loadIdx(idxPath, idxGz, offsetBits)) { close(); return false; }

    std::stable_sort(entries_.begin(), entries_.end(), [](const EntryRef& a, const EntryRef& b) {
        return a.keyLower < b.keyLower;
    });

    loaded_ = true;
    logInfo("Loaded StarDict '" + bookName_ + "' (" + std::to_string(entries_.size()) + " entries)");
    return true;
}

bool StarDictReader::loadIdx(const std::wstring& idxPath, bool isGzip, int offsetBits) {
    std::vector<uint8_t> raw;
    if (!readFileBytesW(idxPath, raw)) return false;
    std::vector<uint8_t> idx;
    if (isGzip) {
        if (!inflateGzipRaw(raw.data(), raw.size(), idx)) return false;
    } else {
        idx = std::move(raw);
    }

    const size_t offBytes = (offsetBits == 64) ? 8 : 4;
    size_t pos = 0;
    while (pos < idx.size()) {
        size_t nul = pos;
        while (nul < idx.size() && idx[nul] != 0) ++nul;
        if (nul + 1 + offBytes + 4 > idx.size()) break;

        EntryRef ref;
        ref.headword.assign(reinterpret_cast<const char*>(idx.data() + pos), nul - pos);
        ref.keyLower = toLowerUtf8(ref.headword, hasTurkishSpecificChars(ref.headword));
        const uint8_t* meta = idx.data() + nul + 1;
        ref.offset = (offBytes == 8) ? readBE64(meta) : readBE32(meta);
        ref.size = readBE32(meta + offBytes);
        entries_.push_back(std::move(ref));

        pos = nul + 1 + offBytes + 4;
    }
    return !entries_.empty();
}

bool StarDictReader::initDictZip(const std::wstring& dzPath) {
    std::ifstream f(fsPathFromWide(dzPath), std::ios::binary);
    if (!f.is_open()) return false;

    uint8_t hdr[10]{};
    if (!f.read(reinterpret_cast<char*>(hdr), 10)) return false;
    if (hdr[0] != 0x1F || hdr[1] != 0x8B || hdr[2] != 8) return false;

    uint8_t flg = hdr[3];
    if (flg & 0x04) { // FEXTRA
        uint8_t xl[2]{};
        if (!f.read(reinterpret_cast<char*>(xl), 2)) return false;
        uint16_t xlen = readLE16(xl);
        std::vector<uint8_t> extra(xlen);
        if (!f.read(reinterpret_cast<char*>(extra.data()), xlen)) return false;

        size_t p = 0;
        while (p + 4 <= extra.size()) {
            uint8_t si1 = extra[p];
            uint8_t si2 = extra[p + 1];
            uint16_t slen = readLE16(extra.data() + p + 2);
            p += 4;
            if (p + slen > extra.size()) break;
            if (si1 == 'R' && si2 == 'A' && slen >= 6) {
                uint16_t ver = readLE16(extra.data() + p);
                if (ver == 1) {
                    dzChunkLen_ = readLE16(extra.data() + p + 2);
                    uint16_t chcnt = readLE16(extra.data() + p + 4);
                    if (6 + static_cast<size_t>(chcnt) * 2 <= slen && dzChunkLen_ > 0) {
                        dzChunkSizes_.resize(chcnt);
                        for (uint16_t i = 0; i < chcnt; ++i) {
                            dzChunkSizes_[i] = readLE16(extra.data() + p + 6 + i * 2);
                        }
                        hasRaChunks_ = true;
                    }
                }
            }
            p += slen;
        }
    }
    if (flg & 0x08) { // FNAME
        char c = 1;
        while (f.get(c) && c != 0) {}
    }
    if (flg & 0x10) { // FCOMMENT
        char c = 1;
        while (f.get(c) && c != 0) {}
    }
    if (flg & 0x02) { // FHCRC
        f.seekg(2, std::ios::cur);
    }

    dzDataStart_ = static_cast<uint64_t>(f.tellg());
    if (hasRaChunks_) {
        dzChunkOffsets_.resize(dzChunkSizes_.size());
        uint64_t acc = dzDataStart_;
        for (size_t i = 0; i < dzChunkSizes_.size(); ++i) {
            dzChunkOffsets_[i] = acc;
            acc += dzChunkSizes_[i];
        }
        return true;
    }

    // Fallback: plain gzip without RA random-access table
    std::vector<uint8_t> raw;
    if (!readFileBytesW(dzPath, raw)) return false;
    return inflateGzipRaw(raw.data(), raw.size(), plainFallbackBuf_);
}

std::shared_ptr<const std::vector<uint8_t>> StarDictReader::readDzChunk(size_t ci) const {
    if (ci >= dzChunkSizes_.size() || !dictFile_.isOpen()) return nullptr;
    if (auto cached = chunkCache_.getShared(ci)) return cached;

    const uint64_t off = dzChunkOffsets_[ci];
    const uint32_t csize = dzChunkSizes_[ci];
    if (off + csize > dictFile_.size()) return nullptr;

    mz_stream strm{};
    if (mz_inflateInit2(&strm, -MZ_DEFAULT_WINDOW_BITS) != MZ_OK) return nullptr;
    strm.next_in = dictFile_.data() + off;
    strm.avail_in = csize;

    auto decomp = std::make_shared<std::vector<uint8_t>>(dzChunkLen_ + 64);
    strm.next_out = decomp->data();
    strm.avail_out = static_cast<unsigned int>(decomp->size());
    int ret = mz_inflate(&strm, MZ_SYNC_FLUSH);
    size_t have = decomp->size() - strm.avail_out;
    mz_inflateEnd(&strm);
    if (ret != MZ_OK && ret != MZ_STREAM_END && ret != MZ_BUF_ERROR) return nullptr;
    decomp->resize(have);

    std::shared_ptr<const std::vector<uint8_t>> cptr = std::move(decomp);
    chunkCache_.putShared(ci, cptr);
    return cptr;
}

bool StarDictReader::readRawRecord(uint64_t offset, uint32_t size, std::string& outData) const {
    if (size == 0 || size > 4 * 1024 * 1024) return false;

    if (!isDictZip_) {
        if (!dictFile_.isOpen() || offset + size > dictFile_.size()) return false;
        outData.assign(reinterpret_cast<const char*>(dictFile_.data() + offset), size);
        return true;
    }

    if (!hasRaChunks_) {
        if (offset + size > plainFallbackBuf_.size()) return false;
        outData.assign(reinterpret_cast<const char*>(plainFallbackBuf_.data() + offset), size);
        return true;
    }

    // Random-access DictZip read: decompress only the chunk(s) overlapping [offset, offset+size)
    size_t firstChunk = static_cast<size_t>(offset / dzChunkLen_);
    size_t lastChunk  = static_cast<size_t>((offset + size - 1) / dzChunkLen_);
    if (lastChunk >= dzChunkSizes_.size()) return false;

    size_t rel = static_cast<size_t>(offset - static_cast<uint64_t>(firstChunk) * dzChunkLen_);
    if (firstChunk == lastChunk) {
        auto chunk = readDzChunk(firstChunk);
        if (!chunk || rel + size > chunk->size()) return false;
        outData.assign(reinterpret_cast<const char*>(chunk->data() + rel), size);
        return true;
    }

    std::vector<uint8_t> combined;
    combined.reserve((lastChunk - firstChunk + 1) * dzChunkLen_);
    for (size_t ci = firstChunk; ci <= lastChunk; ++ci) {
        auto chunk = readDzChunk(ci);
        if (!chunk) return false;
        combined.insert(combined.end(), chunk->begin(), chunk->end());
    }
    if (rel + size > combined.size()) return false;
    outData.assign(reinterpret_cast<const char*>(combined.data() + rel), size);
    return true;
}

bool StarDictReader::containsExact(const std::string& lowerKey) const {
    if (!loaded_ || lowerKey.empty()) return false;
    auto it = std::lower_bound(entries_.begin(), entries_.end(), lowerKey,
        [](const EntryRef& a, const std::string& k) { return a.keyLower < k; });
    return it != entries_.end() && it->keyLower == lowerKey && it->size > 0;
}

bool StarDictReader::lookupExact(const std::string& lowerKey, DictEntry& outEntry) const {
    if (!loaded_ || lowerKey.empty()) return false;

    auto it = std::lower_bound(entries_.begin(), entries_.end(), lowerKey,
        [](const EntryRef& a, const std::string& k) { return a.keyLower < k; });
    if (it == entries_.end() || it->keyLower != lowerKey) return false;

    std::string raw;
    if (!readRawRecord(it->offset, it->size, raw)) return false;

    // Extract text or rich HTML/XDXF payload based on sametypesequence (or fallback raw text)
    std::string text;
    std::string richMarkup;
    std::string explicitPhonetic;
    if (!sameTypeSeq_.empty()) {
        size_t pos = 0;
        for (size_t ti = 0; ti < sameTypeSeq_.size() && pos < raw.size(); ++ti) {
            char t = sameTypeSeq_[ti];
            bool isLast = (ti + 1 == sameTypeSeq_.size());
            std::string field;
            if (isLast) {
                field = raw.substr(pos);
                pos = raw.size();
            } else {
                size_t nul = raw.find('\0', pos);
                if (nul == std::string::npos) nul = raw.size();
                field = raw.substr(pos, nul - pos);
                pos = nul + 1;
            }
            if (t == 't' || t == 'y') {
                if (explicitPhonetic.empty()) explicitPhonetic = trimAscii(field);
            } else if (t == 'm' || t == 'l') {
                if (!text.empty()) text += "\n";
                text += field;
            } else if (t == 'g' || t == 'h' || t == 'x') {
                if (!richMarkup.empty()) richMarkup += "\n";
                richMarkup += field;
            }
        }
    } else if (raw.find('<') != std::string::npos) {
        richMarkup = raw;
    } else {
        text = raw;
    }

    if (!richMarkup.empty() &&
        parseRichDictHtml(lowerKey, it->headword, bookName_, richMarkup, accent_, outEntry)) {
        if (outEntry.phonetic.empty() && !explicitPhonetic.empty()) {
            outEntry.phonetic = explicitPhonetic;
            for (auto& blk : outEntry.dictBlocks) {
                if (blk.phonetic.empty()) blk.phonetic = explicitPhonetic;
            }
        }
        return true;
    }
    if (text.empty() && !richMarkup.empty()) {
        text = stripDictHtml(richMarkup, false);
    }

    outEntry = DictEntry{};
    outEntry.found = true;
    outEntry.headword = it->headword;
    outEntry.phonetic = std::move(explicitPhonetic);
    outEntry.source = bookName_;
    outEntry.senses = parseEcdictSenses(text, "");
    if (outEntry.senses.empty()) {
        outEntry.rawFallback = trimAscii(text);
    }
    return true;
}

} // namespace hoverdict
