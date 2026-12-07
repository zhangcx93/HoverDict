#include "dict/stardict_reader.h"
#include "dict/hdict_reader.h"
#include "common/log.h"
#include "common/utf8.h"

#include <miniz.h>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <sstream>

namespace hoverdict {

namespace {

uint32_t readBE32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |
           static_cast<uint32_t>(p[3]);
}

uint64_t readBE64(const uint8_t* p) {
    return (static_cast<uint64_t>(readBE32(p)) << 32) | readBE32(p + 4);
}

uint16_t readLE16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

bool readFileAll(const std::wstring& path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f.is_open()) return false;
    std::streamsize sz = f.tellg();
    if (sz < 0) return false;
    out.resize(static_cast<size_t>(sz));
    f.seekg(0, std::ios::beg);
    return sz == 0 || f.read(reinterpret_cast<char*>(out.data()), sz).good();
}

bool inflateGzipBuffer(const uint8_t* data, size_t len, std::vector<uint8_t>& out) {
    if (len < 18 || data[0] != 0x1F || data[1] != 0x8B || data[2] != 8) return false;
    uint8_t flg = data[3];
    size_t pos = 10;
    if (flg & 0x04) { // FEXTRA
        if (pos + 2 > len) return false;
        uint16_t xlen = readLE16(data + pos);
        pos += 2 + xlen;
    }
    if (flg & 0x08) { // FNAME
        while (pos < len && data[pos] != 0) ++pos;
        ++pos;
    }
    if (flg & 0x10) { // FCOMMENT
        while (pos < len && data[pos] != 0) ++pos;
        ++pos;
    }
    if (flg & 0x02) pos += 2; // FHCRC
    if (pos >= len) return false;

    mz_stream strm{};
    if (mz_inflateInit2(&strm, -MZ_DEFAULT_WINDOW_BITS) != MZ_OK) return false;
    strm.next_in = data + pos;
    strm.avail_in = static_cast<unsigned int>(len - pos);

    out.clear();
    uint8_t chunk[16384];
    int ret = MZ_OK;
    while (ret == MZ_OK) {
        strm.next_out = chunk;
        strm.avail_out = sizeof(chunk);
        ret = mz_inflate(&strm, MZ_NO_FLUSH);
        size_t have = sizeof(chunk) - strm.avail_out;
        if (have > 0) out.insert(out.end(), chunk, chunk + have);
    }
    mz_inflateEnd(&strm);
    return ret == MZ_STREAM_END;
}

std::string stripBasicHtml(const std::string& html) {
    std::string out;
    out.reserve(html.size());
    bool inTag = false;
    std::string tagName;
    for (size_t i = 0; i < html.size(); ++i) {
        char c = html[i];
        if (c == '<') {
            inTag = true;
            tagName.clear();
            continue;
        }
        if (inTag) {
            if (c == '>') {
                inTag = false;
                std::string low = toLowerAscii(tagName);
                if (low == "br" || low == "br/" || low == "/p" || low == "/div" || low == "/li" || low == "tr") {
                    if (!out.empty() && out.back() != '\n') out.push_back('\n');
                }
            } else if (tagName.size() < 12 && c != ' ') {
                tagName.push_back(c);
            }
            continue;
        }
        if (c == '&') {
            if (html.compare(i, 4, "&lt;") == 0) { out.push_back('<'); i += 3; continue; }
            if (html.compare(i, 4, "&gt;") == 0) { out.push_back('>'); i += 3; continue; }
            if (html.compare(i, 5, "&amp;") == 0) { out.push_back('&'); i += 4; continue; }
            if (html.compare(i, 6, "&quot;") == 0) { out.push_back('"'); i += 5; continue; }
            if (html.compare(i, 6, "&nbsp;") == 0) { out.push_back(' '); i += 5; continue; }
        }
        out.push_back(c);
    }
    return trimAscii(out);
}

bool fileExistsW(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

} // namespace

bool StarDictReader::open(const std::wstring& ifoPath) {
    loaded_ = false;
    entries_.clear();
    hasRaChunks_ = false;
    dzChunkSizes_.clear();
    dzChunkOffsets_.clear();
    plainFallbackBuf_.clear();

    std::ifstream f(ifoPath);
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
        if (!initDictZip(dzPath)) return false;
    } else if (fileExistsW(rawDictPath)) {
        dictPath_ = rawDictPath;
        isDictZip_ = false;
    } else {
        return false;
    }

    entries_.reserve(expectedWords > 0 ? expectedWords : 1024);
    if (!loadIdx(idxPath, idxGz, offsetBits)) return false;

    std::sort(entries_.begin(), entries_.end(), [](const EntryRef& a, const EntryRef& b) {
        return a.keyLower < b.keyLower;
    });

    loaded_ = true;
    logInfo("Loaded StarDict '" + bookName_ + "' (" + std::to_string(entries_.size()) + " entries)");
    return true;
}

bool StarDictReader::loadIdx(const std::wstring& idxPath, bool isGzip, int offsetBits) {
    std::vector<uint8_t> raw;
    if (!readFileAll(idxPath, raw)) return false;
    std::vector<uint8_t> idx;
    if (isGzip) {
        if (!inflateGzipBuffer(raw.data(), raw.size(), idx)) return false;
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
        ref.keyLower = toLowerAscii(ref.headword);
        const uint8_t* meta = idx.data() + nul + 1;
        ref.offset = (offBytes == 8) ? readBE64(meta) : readBE32(meta);
        ref.size = readBE32(meta + offBytes);
        entries_.push_back(std::move(ref));

        pos = nul + 1 + offBytes + 4;
    }
    return !entries_.empty();
}

bool StarDictReader::initDictZip(const std::wstring& dzPath) {
    std::ifstream f(dzPath, std::ios::binary);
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
    if (!readFileAll(dzPath, raw)) return false;
    return inflateGzipBuffer(raw.data(), raw.size(), plainFallbackBuf_);
}

bool StarDictReader::readRawRecord(uint64_t offset, uint32_t size, std::string& outData) const {
    if (size == 0 || size > 4 * 1024 * 1024) return false;
    std::lock_guard<std::mutex> lock(ioMu_);

    if (!isDictZip_) {
        std::ifstream f(dictPath_, std::ios::binary);
        if (!f.is_open()) return false;
        f.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        outData.resize(size);
        return f.read(outData.data(), size).good();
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

    std::ifstream f(dictPath_, std::ios::binary);
    if (!f.is_open()) return false;

    std::vector<uint8_t> combined;
    combined.reserve((lastChunk - firstChunk + 1) * dzChunkLen_);

    for (size_t ci = firstChunk; ci <= lastChunk; ++ci) {
        std::vector<uint8_t> comp(dzChunkSizes_[ci]);
        f.seekg(static_cast<std::streamoff>(dzChunkOffsets_[ci]), std::ios::beg);
        if (!f.read(reinterpret_cast<char*>(comp.data()), static_cast<std::streamsize>(comp.size()))) {
            return false;
        }
        mz_stream strm{};
        if (mz_inflateInit2(&strm, -MZ_DEFAULT_WINDOW_BITS) != MZ_OK) return false;
        strm.next_in = comp.data();
        strm.avail_in = static_cast<unsigned int>(comp.size());

        std::vector<uint8_t> decomp(dzChunkLen_ + 64);
        strm.next_out = decomp.data();
        strm.avail_out = static_cast<unsigned int>(decomp.size());
        int ret = mz_inflate(&strm, MZ_SYNC_FLUSH);
        size_t have = decomp.size() - strm.avail_out;
        mz_inflateEnd(&strm);
        if (ret != MZ_OK && ret != MZ_STREAM_END && ret != MZ_BUF_ERROR) return false;
        combined.insert(combined.end(), decomp.begin(), decomp.begin() + have);
    }

    size_t rel = static_cast<size_t>(offset - static_cast<uint64_t>(firstChunk) * dzChunkLen_);
    if (rel + size > combined.size()) return false;
    outData.assign(reinterpret_cast<const char*>(combined.data() + rel), size);
    return true;
}

bool StarDictReader::lookupExact(const std::string& lowerKey, DictEntry& outEntry) const {
    if (!loaded_ || lowerKey.empty()) return false;

    auto it = std::lower_bound(entries_.begin(), entries_.end(), lowerKey,
        [](const EntryRef& a, const std::string& k) { return a.keyLower < k; });
    if (it == entries_.end() || it->keyLower != lowerKey) return false;

    std::string raw;
    if (!readRawRecord(it->offset, it->size, raw)) return false;

    // Extract text payload based on sametypesequence (or fallback raw text)
    std::string text;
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
            if (t == 'm' || t == 'l' || t == 't') {
                if (!text.empty()) text += "\n";
                text += field;
            } else if (t == 'g' || t == 'h' || t == 'x') {
                if (!text.empty()) text += "\n";
                text += stripBasicHtml(field);
            }
        }
    } else {
        text = stripBasicHtml(raw);
    }

    outEntry = DictEntry{};
    outEntry.found = true;
    outEntry.headword = it->headword;
    outEntry.source = bookName_;
    outEntry.senses = parseEcdictSenses(text, "");
    if (outEntry.senses.empty()) {
        outEntry.rawFallback = trimAscii(text);
    }
    return true;
}

} // namespace hoverdict
