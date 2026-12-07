#include "dict/mdx_reader.h"
#include "dict/hdict_reader.h"
#include "common/log.h"
#include "common/utf8.h"

#include <miniz.h>
#include <algorithm>
#include <cstring>
#include <fstream>

namespace hoverdict {

namespace {

uint16_t be16(const uint8_t* p) {
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}
uint32_t be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |
           static_cast<uint32_t>(p[3]);
}
uint64_t be64(const uint8_t* p) {
    return (static_cast<uint64_t>(be32(p)) << 32) | be32(p + 4);
}
uint32_t le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

// Minimal self-contained RIPEMD-128 for MDict v2.0 Encrypted="2" key-block index decryption
inline uint32_t rol32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

void ripemd128(const uint8_t* msg, size_t len, uint8_t out[16]) {
    uint32_t h0 = 0x67452301u, h1 = 0xEFCDAB89u, h2 = 0x98BADCFEu, h3 = 0x10325476u;

    std::vector<uint8_t> buf(msg, msg + len);
    buf.push_back(0x80);
    while ((buf.size() % 64) != 56) buf.push_back(0);
    uint64_t bits = static_cast<uint64_t>(len) * 8;
    for (int i = 0; i < 8; ++i) buf.push_back(static_cast<uint8_t>((bits >> (i * 8)) & 0xFF));

    static constexpr int rl[64] = {
        0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,
        7,4,13,1,10,6,15,3,12,0,9,5,2,14,11,8,
        3,10,14,4,9,15,8,1,2,7,0,6,13,11,5,12,
        1,9,11,10,0,8,12,4,13,3,7,15,14,5,6,2
    };
    static constexpr int rr[64] = {
        5,14,7,0,9,2,11,4,13,6,15,8,1,10,3,12,
        6,11,3,7,0,13,5,10,14,15,8,12,4,9,1,2,
        15,5,1,3,7,14,6,9,11,8,12,2,10,0,4,13,
        8,6,4,1,3,11,15,0,5,12,2,13,9,7,10,14
    };
    static constexpr int sl[64] = {
        11,14,15,12,5,8,7,9,11,13,14,15,6,7,9,8,
        7,6,8,13,11,9,7,15,7,12,15,9,11,7,13,12,
        11,13,6,7,14,9,13,15,14,8,13,6,5,12,7,5,
        11,12,14,15,14,15,9,8,9,14,5,6,8,6,5,12
    };
    static constexpr int sr[64] = {
        8,9,9,11,13,15,15,5,7,7,8,11,14,14,12,6,
        9,13,15,7,12,8,9,11,7,7,12,7,6,15,13,11,
        9,7,15,11,8,6,6,14,12,13,5,14,13,13,7,5,
        15,5,8,11,14,14,6,14,6,9,12,9,12,5,15,8
    };

    for (size_t off = 0; off < buf.size(); off += 64) {
        uint32_t x[16];
        for (int i = 0; i < 16; ++i) x[i] = le32(buf.data() + off + i * 4);

        uint32_t al = h0, bl = h1, cl = h2, dl = h3;
        uint32_t ar = h0, br = h1, cr = h2, dr = h3;

        for (int j = 0; j < 64; ++j) {
            uint32_t fl, kl, fr, kr;
            if (j < 16) {
                fl = bl ^ cl ^ dl; kl = 0x00000000u;
                fr = (br & dr) | (cr & ~dr); kr = 0x50A28BE6u;
            } else if (j < 32) {
                fl = (bl & cl) | (~bl & dl); kl = 0x5A827999u;
                fr = (br | ~cr) ^ dr; kr = 0x5C4DD124u;
            } else if (j < 48) {
                fl = (bl | ~cl) ^ dl; kl = 0x6ED9EBA1u;
                fr = (br & cr) | (~br & dr); kr = 0x6D703EF3u;
            } else {
                fl = (bl & dl) | (cl & ~dl); kl = 0x8F1BBCDCu;
                fr = br ^ cr ^ dr; kr = 0x00000000u;
            }
            uint32_t tl = rol32(al + fl + x[rl[j]] + kl, sl[j]);
            al = dl; dl = cl; cl = bl; bl = tl;

            uint32_t tr = rol32(ar + fr + x[rr[j]] + kr, sr[j]);
            ar = dr; dr = cr; cr = br; br = tr;
        }

        uint32_t t = h1 + cl + dr;
        h1 = h2 + dl + ar;
        h2 = h3 + al + br;
        h3 = h0 + bl + cr;
        h0 = t;
    }

    uint32_t hs[4] = { h0, h1, h2, h3 };
    for (int i = 0; i < 4; ++i) {
        out[i * 4 + 0] = static_cast<uint8_t>(hs[i] & 0xFF);
        out[i * 4 + 1] = static_cast<uint8_t>((hs[i] >> 8) & 0xFF);
        out[i * 4 + 2] = static_cast<uint8_t>((hs[i] >> 16) & 0xFF);
        out[i * 4 + 3] = static_cast<uint8_t>((hs[i] >> 24) & 0xFF);
    }
}

void fastDecrypt(uint8_t* data, size_t len, const uint8_t key[16]) {
    uint8_t prev = 0x36;
    for (size_t i = 0; i < len; ++i) {
        uint8_t b = data[i];
        uint8_t t = static_cast<uint8_t>(((b >> 4) | (b << 4)) & 0xFF);
        t = static_cast<uint8_t>(t ^ prev ^ (i & 0xFF) ^ key[i % 16]);
        prev = b;
        data[i] = t;
    }
}

bool decompressMdxBlock(const uint8_t* data, size_t compSize, size_t expectedDecompSize,
                        std::vector<uint8_t>& out) {
    if (compSize < 8) return false;
    uint32_t compType = be32(data);
    // Bytes 4..8 are Adler32 checksum
    const uint8_t* payload = data + 8;
    size_t payloadLen = compSize - 8;

    if (compType == 0x00000000u) {
        out.assign(payload, payload + payloadLen);
        return true;
    }
    if (compType == 0x02000000u) {
        out.resize(expectedDecompSize > 0 ? expectedDecompSize : payloadLen * 4);
        mz_ulong dstLen = static_cast<mz_ulong>(out.size());
        int ret = mz_uncompress(out.data(), &dstLen, payload, static_cast<mz_ulong>(payloadLen));
        if (ret != MZ_OK) return false;
        out.resize(dstLen);
        return true;
    }
    // LZO (0x01000000) is rare in modern MDX 2.0
    logWarn("Unsupported MDX compression type: " + std::to_string(compType));
    return false;
}

std::string parseXmlAttr(const std::string& xml, const std::string& attrName) {
    std::string needle = attrName + "=\"";
    size_t p = xml.find(needle);
    if (p == std::string::npos) return {};
    p += needle.size();
    size_t e = xml.find('"', p);
    if (e == std::string::npos) return {};
    return xml.substr(p, e - p);
}

std::string stripMdxHtml(const std::string& html) {
    std::string out;
    out.reserve(std::min<size_t>(html.size(), 4096));
    bool inTag = false;
    bool skipBlock = false;
    std::string tagBuf;

    for (size_t i = 0; i < html.size(); ++i) {
        char c = html[i];
        if (c == '<') {
            inTag = true;
            tagBuf.clear();
            continue;
        }
        if (inTag) {
            if (c == '>') {
                inTag = false;
                std::string low = toLowerAscii(trimAscii(tagBuf));
                size_t sp = low.find_first_of(" \t\r\n/");
                std::string name = (sp == std::string::npos) ? low : low.substr(0, sp);
                if (!low.empty() && low[0] == '/') {
                    std::string closeName = low.substr(1);
                    if (closeName == "style" || closeName == "script") skipBlock = false;
                    if (closeName == "div" || closeName == "p" || closeName == "li" ||
                        closeName == "tr" || closeName == "h1" || closeName == "h2" || closeName == "h3") {
                        if (!out.empty() && out.back() != '\n') out.push_back('\n');
                    }
                } else {
                    if (name == "style" || name == "script") skipBlock = true;
                    else if (name == "br" || name == "hr") {
                        if (!out.empty() && out.back() != '\n') out.push_back('\n');
                    }
                }
            } else if (tagBuf.size() < 24) {
                tagBuf.push_back(c);
            }
            continue;
        }
        if (skipBlock) continue;

        if (c == '&') {
            if (html.compare(i, 4, "&lt;") == 0) { out.push_back('<'); i += 3; continue; }
            if (html.compare(i, 4, "&gt;") == 0) { out.push_back('>'); i += 3; continue; }
            if (html.compare(i, 5, "&amp;") == 0) { out.push_back('&'); i += 4; continue; }
            if (html.compare(i, 6, "&quot;") == 0) { out.push_back('"'); i += 5; continue; }
            if (html.compare(i, 6, "&nbsp;") == 0) { out.push_back(' '); i += 5; continue; }
            if (html.compare(i, 5, "&#39;") == 0) { out.push_back('\''); i += 4; continue; }
        }
        if (c == '\r') continue;
        out.push_back(c);
    }

    // Collapse excessive blank lines and trim
    std::string clean;
    clean.reserve(out.size());
    int nlRun = 0;
    for (char c : out) {
        if (c == '\n') {
            if (++nlRun <= 1 && !clean.empty()) clean.push_back('\n');
        } else {
            nlRun = 0;
            clean.push_back(c);
        }
    }
    return trimAscii(clean);
}

} // namespace

bool MdxReader::open(const std::wstring& mdxPath) {
    loaded_ = false;
    entries_.clear();
    recordBlocks_.clear();
    cache_.clear();
    lru_.clear();
    path_ = mdxPath;

    std::ifstream f(mdxPath, std::ios::binary);
    if (!f.is_open()) return false;

    uint8_t hdrLenBuf[4]{};
    if (!f.read(reinterpret_cast<char*>(hdrLenBuf), 4)) return false;
    uint32_t hdrLen = be32(hdrLenBuf);
    if (hdrLen == 0 || hdrLen > 1024 * 1024) return false;

    std::vector<uint8_t> hdrRaw(hdrLen);
    if (!f.read(reinterpret_cast<char*>(hdrRaw.data()), hdrLen)) return false;
    f.seekg(4, std::ios::cur); // Skip 4-byte header Adler32

    // Decode UTF-16LE XML header
    std::wstring hdrW(hdrLen / 2, L'\0');
    std::memcpy(hdrW.data(), hdrRaw.data(), (hdrLen / 2) * 2);
    while (!hdrW.empty() && hdrW.back() == L'\0') hdrW.pop_back();
    std::string xml = wideToUtf8(hdrW);

    std::string verStr = parseXmlAttr(xml, "GeneratedByEngineVersion");
    double ver = verStr.empty() ? 2.0 : std::atof(verStr.c_str());
    isV2_ = (ver >= 2.0);

    std::string encStr = toLowerAscii(parseXmlAttr(xml, "Encoding"));
    isUtf16_ = (encStr.find("utf-16") != std::string::npos || encStr.find("utf16") != std::string::npos);

    std::string cryptStr = parseXmlAttr(xml, "Encrypted");
    if (cryptStr == "Yes" || cryptStr == "yes") encrypted_ = 1;
    else if (cryptStr == "No" || cryptStr == "no" || cryptStr.empty()) encrypted_ = 0;
    else encrypted_ = std::atoi(cryptStr.c_str());

    std::string t = parseXmlAttr(xml, "Title");
    if (!t.empty()) title_ = t;

    // Keyword section header
    uint64_t numKeyBlocks = 0, numEntries = 0, keyInfoDecompSize = 0, keyInfoCompSize = 0, keyBlocksTotalSize = 0;
    if (isV2_) {
        uint8_t kh[40]{};
        if (!f.read(reinterpret_cast<char*>(kh), 40)) return false;
        numKeyBlocks       = be64(kh + 0);
        numEntries         = be64(kh + 8);
        keyInfoDecompSize  = be64(kh + 16);
        keyInfoCompSize    = be64(kh + 24);
        keyBlocksTotalSize = be64(kh + 32);
        f.seekg(4, std::ios::cur); // Adler32 checksum
    } else {
        uint8_t kh[16]{};
        if (!f.read(reinterpret_cast<char*>(kh), 16)) return false;
        numKeyBlocks       = be32(kh + 0);
        numEntries         = be32(kh + 4);
        keyInfoCompSize    = be32(kh + 8);
        keyBlocksTotalSize = be32(kh + 12);
    }

    if (numKeyBlocks == 0 || numEntries == 0 || keyInfoCompSize > 64 * 1024 * 1024) {
        return false;
    }

    // Read & decode Key Block Info
    std::vector<uint8_t> keyInfoRaw(static_cast<size_t>(keyInfoCompSize));
    if (!f.read(reinterpret_cast<char*>(keyInfoRaw.data()), static_cast<std::streamsize>(keyInfoCompSize))) {
        return false;
    }

    std::vector<uint8_t> keyInfo;
    if (isV2_) {
        if ((encrypted_ & 2) != 0 && keyInfoRaw.size() > 8) {
            uint8_t seed[8];
            std::memcpy(seed, keyInfoRaw.data() + 4, 4);
            seed[4] = 0x95; seed[5] = 0x36; seed[6] = 0x00; seed[7] = 0x00;
            uint8_t digest[16];
            ripemd128(seed, 8, digest);
            fastDecrypt(keyInfoRaw.data() + 8, keyInfoRaw.size() - 8, digest);
        }
        if (!decompressMdxBlock(keyInfoRaw.data(), keyInfoRaw.size(),
                                static_cast<size_t>(keyInfoDecompSize), keyInfo)) {
            logErr("Failed to decompress MDX v2 key block info");
            return false;
        }
    } else {
        keyInfo = std::move(keyInfoRaw);
    }

    struct KeyBlockMeta {
        uint64_t compSize = 0;
        uint64_t decompSize = 0;
    };
    std::vector<KeyBlockMeta> kbMetas;
    kbMetas.reserve(static_cast<size_t>(numKeyBlocks));

    const size_t charWidth = isUtf16_ ? 2 : 1;
    const size_t nullTermBytes = isV2_ ? charWidth : 0;
    size_t pos = 0;
    for (uint64_t bi = 0; bi < numKeyBlocks; ++bi) {
        if (isV2_) {
            if (pos + 8 > keyInfo.size()) return false;
            pos += 8; // numEntriesInBlock
            if (pos + 2 > keyInfo.size()) return false;
            uint16_t firstLen = be16(keyInfo.data() + pos); pos += 2;
            pos += static_cast<size_t>(firstLen) * charWidth + nullTermBytes;
            if (pos + 2 > keyInfo.size()) return false;
            uint16_t lastLen = be16(keyInfo.data() + pos); pos += 2;
            pos += static_cast<size_t>(lastLen) * charWidth + nullTermBytes;
            if (pos + 16 > keyInfo.size()) return false;
            KeyBlockMeta m;
            m.compSize = be64(keyInfo.data() + pos); pos += 8;
            m.decompSize = be64(keyInfo.data() + pos); pos += 8;
            kbMetas.push_back(m);
        } else {
            if (pos + 4 > keyInfo.size()) return false;
            pos += 4;
            if (pos + 1 > keyInfo.size()) return false;
            uint8_t firstLen = keyInfo[pos++];
            pos += static_cast<size_t>(firstLen) * charWidth;
            if (pos + 1 > keyInfo.size()) return false;
            uint8_t lastLen = keyInfo[pos++];
            pos += static_cast<size_t>(lastLen) * charWidth;
            if (pos + 8 > keyInfo.size()) return false;
            KeyBlockMeta m;
            m.compSize = be32(keyInfo.data() + pos); pos += 4;
            m.decompSize = be32(keyInfo.data() + pos); pos += 4;
            kbMetas.push_back(m);
        }
    }

    // Read all key blocks and populate keyword -> recordOffset table
    std::vector<uint8_t> allKeyBlocks(static_cast<size_t>(keyBlocksTotalSize));
    if (!f.read(reinterpret_cast<char*>(allKeyBlocks.data()), static_cast<std::streamsize>(keyBlocksTotalSize))) {
        return false;
    }

    entries_.reserve(static_cast<size_t>(numEntries));
    size_t kbOff = 0;
    const size_t idBytes = isV2_ ? 8 : 4;
    for (const auto& m : kbMetas) {
        if (kbOff + m.compSize > allKeyBlocks.size()) return false;
        std::vector<uint8_t> decomp;
        if (!decompressMdxBlock(allKeyBlocks.data() + kbOff, static_cast<size_t>(m.compSize),
                                static_cast<size_t>(m.decompSize), decomp)) {
            return false;
        }
        kbOff += static_cast<size_t>(m.compSize);

        size_t p = 0;
        while (p + idBytes < decomp.size()) {
            uint64_t recOff = isV2_ ? be64(decomp.data() + p) : be32(decomp.data() + p);
            p += idBytes;

            std::string word;
            if (isUtf16_) {
                size_t start = p;
                while (p + 1 < decomp.size() && !(decomp[p] == 0 && decomp[p + 1] == 0)) p += 2;
                std::wstring w((p - start) / 2, L'\0');
                if (!w.empty()) std::memcpy(w.data(), decomp.data() + start, w.size() * 2);
                word = wideToUtf8(w);
                p += 2;
            } else {
                size_t start = p;
                while (p < decomp.size() && decomp[p] != 0) ++p;
                word.assign(reinterpret_cast<const char*>(decomp.data() + start), p - start);
                ++p;
            }

            KeyEntry ke;
            ke.headword = std::move(word);
            ke.keyLower = toLowerAscii(ke.headword);
            ke.recordOffset = recOff;
            entries_.push_back(std::move(ke));
        }
    }

    // Read Record Block Section header
    uint64_t numRecBlocks = 0, recEntries = 0, recInfoSize = 0, recTotalSize = 0;
    if (isV2_) {
        uint8_t rh[32]{};
        if (!f.read(reinterpret_cast<char*>(rh), 32)) return false;
        numRecBlocks = be64(rh + 0);
        recEntries   = be64(rh + 8);
        recInfoSize  = be64(rh + 16);
        recTotalSize = be64(rh + 24);
    } else {
        uint8_t rh[16]{};
        if (!f.read(reinterpret_cast<char*>(rh), 16)) return false;
        numRecBlocks = be32(rh + 0);
        recEntries   = be32(rh + 4);
        recInfoSize  = be32(rh + 8);
        recTotalSize = be32(rh + 12);
    }
    (void)recEntries; (void)recTotalSize;

    std::vector<uint8_t> recInfoRaw(static_cast<size_t>(recInfoSize));
    if (!f.read(reinterpret_cast<char*>(recInfoRaw.data()), static_cast<std::streamsize>(recInfoSize))) {
        return false;
    }

    uint64_t compCursor = static_cast<uint64_t>(f.tellg());
    uint64_t decompCursor = 0;
    recordBlocks_.reserve(static_cast<size_t>(numRecBlocks));
    size_t rp = 0;
    for (uint64_t i = 0; i < numRecBlocks; ++i) {
        RecordBlockInfo rbi;
        if (isV2_) {
            if (rp + 16 > recInfoRaw.size()) return false;
            rbi.compSize = be64(recInfoRaw.data() + rp); rp += 8;
            rbi.decompSize = be64(recInfoRaw.data() + rp); rp += 8;
        } else {
            if (rp + 8 > recInfoRaw.size()) return false;
            rbi.compSize = be32(recInfoRaw.data() + rp); rp += 4;
            rbi.decompSize = be32(recInfoRaw.data() + rp); rp += 4;
        }
        rbi.compOffset = compCursor;
        rbi.decompOffset = decompCursor;
        compCursor += rbi.compSize;
        decompCursor += rbi.decompSize;
        recordBlocks_.push_back(rbi);
    }

    // Compute exact record lengths from adjacent offsets before sorting alphabetically
    for (size_t i = 0; i < entries_.size(); ++i) {
        uint64_t nextOff = (i + 1 < entries_.size()) ? entries_[i + 1].recordOffset : decompCursor;
        if (nextOff >= entries_[i].recordOffset) {
            entries_[i].recordLength = static_cast<uint32_t>(
                std::min<uint64_t>(nextOff - entries_[i].recordOffset, 4 * 1024 * 1024));
        }
    }

    std::sort(entries_.begin(), entries_.end(), [](const KeyEntry& a, const KeyEntry& b) {
        return a.keyLower < b.keyLower;
    });

    loaded_ = true;
    logInfo("Loaded MDX '" + title_ + "' (" + std::to_string(entries_.size()) + " entries)");
    return true;
}

bool MdxReader::readRecordBlock(size_t blockIdx, std::vector<uint8_t>& outBlock) const {
    if (blockIdx >= recordBlocks_.size()) return false;
    std::lock_guard<std::mutex> lock(ioMu_);

    auto it = cache_.find(blockIdx);
    if (it != cache_.end()) {
        lru_.erase(it->second.second);
        lru_.push_front(blockIdx);
        it->second.second = lru_.begin();
        outBlock = it->second.first;
        return true;
    }

    const auto& rbi = recordBlocks_[blockIdx];
    std::ifstream f(path_, std::ios::binary);
    if (!f.is_open()) return false;
    f.seekg(static_cast<std::streamoff>(rbi.compOffset), std::ios::beg);
    std::vector<uint8_t> comp(static_cast<size_t>(rbi.compSize));
    if (!f.read(reinterpret_cast<char*>(comp.data()), static_cast<std::streamsize>(comp.size()))) {
        return false;
    }

    std::vector<uint8_t> decomp;
    if (!decompressMdxBlock(comp.data(), comp.size(), static_cast<size_t>(rbi.decompSize), decomp)) {
        return false;
    }

    if (cache_.size() >= 8 && !lru_.empty()) {
        size_t evict = lru_.back();
        lru_.pop_back();
        cache_.erase(evict);
    }
    lru_.push_front(blockIdx);
    cache_[blockIdx] = { decomp, lru_.begin() };
    outBlock = std::move(decomp);
    return true;
}

std::string MdxReader::decodeRecordText(const uint8_t* data, size_t len) const {
    if (isUtf16_) {
        size_t chars = len / 2;
        std::wstring w(chars, L'\0');
        if (chars > 0) std::memcpy(w.data(), data, chars * 2);
        while (!w.empty() && w.back() == L'\0') w.pop_back();
        return wideToUtf8(w);
    }
    while (len > 0 && data[len - 1] == 0) --len;
    return std::string(reinterpret_cast<const char*>(data), len);
}

bool MdxReader::lookupInternal(const std::string& lowerKey, DictEntry& outEntry, int depth) const {
    if (!loaded_ || lowerKey.empty() || depth > 4) return false;

    auto it = std::lower_bound(entries_.begin(), entries_.end(), lowerKey,
        [](const KeyEntry& a, const std::string& k) { return a.keyLower < k; });
    if (it == entries_.end() || it->keyLower != lowerKey) return false;

    // Locate the record block containing recordOffset
    auto rbIt = std::upper_bound(recordBlocks_.begin(), recordBlocks_.end(), it->recordOffset,
        [](uint64_t off, const RecordBlockInfo& b) { return off < b.decompOffset; });
    if (rbIt == recordBlocks_.begin()) return false;
    --rbIt;
    size_t blockIdx = static_cast<size_t>(rbIt - recordBlocks_.begin());

    std::vector<uint8_t> block;
    if (!readRecordBlock(blockIdx, block)) return false;

    size_t rel = static_cast<size_t>(it->recordOffset - rbIt->decompOffset);
    if (rel >= block.size()) return false;
    size_t avail = std::min<size_t>(it->recordLength, block.size() - rel);
    std::string raw = decodeRecordText(block.data() + rel, avail);

    // Follow MDict @@@LINK= redirects
    if (raw.rfind("@@@LINK=", 0) == 0) {
        std::string target = toLowerAscii(trimAscii(raw.substr(8)));
        if (!target.empty() && target != lowerKey) {
            return lookupInternal(target, outEntry, depth + 1);
        }
    }

    std::string plain = stripMdxHtml(raw);
    if (plain.empty()) return false;

    // Keep popup concise even for huge encyclopedic MDX HTML entries
    if (plain.size() > 1200) {
        size_t cut = plain.find('\n', 900);
        if (cut == std::string::npos || cut > 1200) cut = 1100;
        plain = plain.substr(0, cut) + "...";
    }

    outEntry = DictEntry{};
    outEntry.found = true;
    outEntry.headword = it->headword;
    outEntry.source = title_;
    outEntry.senses = parseEcdictSenses(plain, "");
    if (outEntry.senses.empty()) {
        outEntry.rawFallback = plain;
    }
    return true;
}

bool MdxReader::lookupExact(const std::string& lowerKey, DictEntry& outEntry) const {
    return lookupInternal(lowerKey, outEntry, 0);
}

} // namespace hoverdict
