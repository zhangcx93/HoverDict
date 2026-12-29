#pragma once

#include "common/fs_utils.h"
#include "common/types.h"
#include "common/utf8.h"

#include <miniz.h>
#include <algorithm>
#include <cstdint>
#include <fstream>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace hoverdict {

class IDictReader {
public:
    virtual ~IDictReader() = default;
    virtual const std::string& name() const = 0;
    virtual size_t entryCount() const = 0;
    virtual bool lookupExact(const std::string& lowerKey, DictEntry& outEntry) const = 0;
    // Fast index-only existence probe (O(log N), zero block decompression / HTML parsing for local readers).
    virtual bool containsExact(const std::string& lowerKey) const {
        DictEntry tmp;
        return lookupExact(lowerKey, tmp);
    }
    // Optional multi-dictionary lookup hook (e.g. macOS DictionaryServices returns hits from every active OS dictionary).
    virtual bool lookupAllExact(const std::string& lowerKey, std::vector<DictEntry>& outEntries) const {
        DictEntry single;
        if (!lookupExact(lowerKey, single)) return false;
        outEntries.push_back(std::move(single));
        return true;
    }
};

inline uint16_t readBE16(const uint8_t* p) {
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}
inline uint32_t readBE32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  | static_cast<uint32_t>(p[3]);
}
inline uint64_t readBE64(const uint8_t* p) {
    return (static_cast<uint64_t>(readBE32(p)) << 32) | readBE32(p + 4);
}
inline uint16_t readLE16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}
inline uint32_t readLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline bool readFileBytesW(const std::wstring& path, std::vector<uint8_t>& out) {
    std::ifstream f(fsPathFromWide(path), std::ios::binary | std::ios::ate);
    if (!f.is_open()) return false;
    std::streamsize sz = f.tellg();
    if (sz < 0) return false;
    out.resize(static_cast<size_t>(sz));
    f.seekg(0, std::ios::beg);
    return sz == 0 || f.read(reinterpret_cast<char*>(out.data()), sz).good();
}

inline bool inflateGzipRaw(const uint8_t* data, size_t len, std::vector<uint8_t>& out,
                           std::string* outErr = nullptr) {
    out.clear();
    if (len < 18 || data[0] != 0x1F || data[1] != 0x8B || data[2] != 8) {
        if (outErr) *outErr = "Not a valid gzip archive";
        return false;
    }
    const uint8_t flg = data[3];
    size_t pos = 10;
    if (flg & 0x04) {
        if (pos + 2 > len) { if (outErr) *outErr = "Truncated gzip FEXTRA"; return false; }
        pos += 2 + readLE16(data + pos);
    }
    if (flg & 0x08) { while (pos < len && data[pos] != 0) ++pos; ++pos; }
    if (flg & 0x10) { while (pos < len && data[pos] != 0) ++pos; ++pos; }
    if (flg & 0x02) pos += 2;
    if (pos + 8 > len) {
        if (outErr) *outErr = "Truncated gzip stream";
        return false;
    }

    mz_stream strm{};
    if (mz_inflateInit2(&strm, -MZ_DEFAULT_WINDOW_BITS) != MZ_OK) {
        if (outErr) *outErr = "Gzip inflate init failed";
        return false;
    }
    strm.next_in = data + pos;
    strm.avail_in = static_cast<unsigned int>(len - pos);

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
    if (ret != MZ_STREAM_END) {
        if (outErr) *outErr = "Gzip inflate failed";
        return false;
    }
    return true;
}

inline std::string stripDictHtml(const std::string& html, bool collapseBlankLines = false) {
    std::string out;
    out.reserve(std::min<size_t>(html.size(), 4096));
    bool inTag = false, skipBlock = false;
    std::string tagBuf;
    for (size_t i = 0; i < html.size(); ++i) {
        char c = html[i];
        if (c == '<') { inTag = true; tagBuf.clear(); continue; }
        if (inTag) {
            if (c == '>') {
                inTag = false;
                std::string low = toLowerAscii(trimAscii(tagBuf));
                size_t sp = low.find_first_of(" \t\r\n/");
                std::string name = (sp == std::string::npos) ? low : low.substr(0, sp);
                if (!low.empty() && low[0] == '/') {
                    std::string cn = low.substr(1);
                    if (cn == "style" || cn == "script") skipBlock = false;
                    if (cn == "div" || cn == "p" || cn == "li" || cn == "tr" ||
                        cn == "h1" || cn == "h2" || cn == "h3") {
                        if (!out.empty() && out.back() != '\n') out.push_back('\n');
                    }
                } else if (name == "style" || name == "script") {
                    skipBlock = true;
                } else if (name == "br" || name == "hr" || name == "tr") {
                    if (!out.empty() && out.back() != '\n') out.push_back('\n');
                }
            } else if (tagBuf.size() < 24) {
                tagBuf.push_back(c);
            }
            continue;
        }
        if (skipBlock) continue;
        if (c == '&') {
            size_t semi = std::string::npos;
            for (size_t k = i + 1; k < html.size() && k <= i + 10; ++k) {
                if (html[k] == ';') { semi = k; break; }
                if (html[k] == '&' || html[k] == '<' || html[k] == ' ' || html[k] == '\n') break;
            }
            if (semi != std::string::npos && semi > i + 1) {
                const std::string ent = html.substr(i + 1, semi - (i + 1));
                bool matched = false;
                if (ent[0] == '#' && ent.size() >= 2) {
                    char* endP = nullptr;
                    uint32_t cp = ((ent[1] == 'x' || ent[1] == 'X') && ent.size() >= 3)
                        ? static_cast<uint32_t>(std::strtoul(ent.c_str() + 2, &endP, 16))
                        : static_cast<uint32_t>(std::strtoul(ent.c_str() + 1, &endP, 10));
                    if (endP && *endP == '\0' && cp > 0 && cp <= 0x10FFFFu && !(cp >= 0xD800u && cp <= 0xDFFFu)) {
                        if (cp == 0xA0u) out.push_back(' ');
                        else encodeUtf8Codepoint(cp, out);
                        matched = true;
                    }
                } else {
                    static constexpr struct { const char* name; const char* rep; } kEnts[] = {
                        { "lt", "<" }, { "gt", ">" }, { "amp", "&" }, { "quot", "\"" },
                        { "apos", "'" }, { "nbsp", " " }, { "ndash", "\xE2\x80\x93" },
                        { "mdash", "\xE2\x80\x94" }, { "rsquo", "\xE2\x80\x99" },
                        { "lsquo", "\xE2\x80\x98" }, { "ldquo", "\xE2\x80\x9C" },
                        { "rdquo", "\xE2\x80\x9D" }, { "bull", "\xE2\x80\xA2" },
                        { "middot", "\xC2\xB7" }, { "hellip", "\xE2\x80\xA6" }
                    };
                    for (const auto& e : kEnts) {
                        if (ent == e.name) { out += e.rep; matched = true; break; }
                    }
                }
                if (matched) { i = semi; continue; }
            }
        }
        if (collapseBlankLines && c == '\r') continue;
        out.push_back(c);
    }
    if (!collapseBlankLines) return trimAscii(out);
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

template <typename Key, size_t Capacity>
class BlockLruCache {
public:
    using BlockPtr = std::shared_ptr<const std::vector<uint8_t>>;

    void clear() {
        std::lock_guard<std::mutex> lk(mu_);
        order_.clear();
        map_.clear();
    }

    BlockPtr getShared(const Key& k) const {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = map_.find(k);
        if (it == map_.end()) return nullptr;
        order_.erase(it->second.second);
        order_.push_front(k);
        it->second.second = order_.begin();
        return it->second.first;
    }

    void putShared(const Key& k, BlockPtr data) const {
        if (!data) return;
        std::lock_guard<std::mutex> lk(mu_);
        auto it = map_.find(k);
        if (it != map_.end()) {
            order_.erase(it->second.second);
            order_.push_front(k);
            it->second.second = order_.begin();
            return;
        }
        if (map_.size() >= Capacity && !order_.empty()) {
            map_.erase(order_.back());
            order_.pop_back();
        }
        order_.push_front(k);
        map_[k] = { std::move(data), order_.begin() };
    }

    bool get(const Key& k, std::vector<uint8_t>& out) const {
        BlockPtr ptr = getShared(k);
        if (!ptr) return false;
        out = *ptr;
        return true;
    }

    void put(const Key& k, std::vector<uint8_t> data) const {
        putShared(k, std::make_shared<const std::vector<uint8_t>>(std::move(data)));
    }

private:
    mutable std::mutex mu_;
    mutable std::list<Key> order_;
    mutable std::unordered_map<Key, std::pair<BlockPtr, typename std::list<Key>::iterator>> map_;
};

} // namespace hoverdict
