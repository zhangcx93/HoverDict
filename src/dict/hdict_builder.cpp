#include "dict/dict_downloader.h"
#include "dict/dict_codec.h"
#include "dict/hdict_reader.h"
#include "dict/phonetic_utils.h"
#include "common/utf8.h"

#include <windows.h>
#include <miniz.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_map>

namespace fs = std::filesystem;

namespace hoverdict {

namespace {

std::string replaceLiteralNewlines(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size() && s[i + 1] == 'n') { out.push_back('\n'); ++i; }
        else if (s[i] == '\r') { if (i + 1 < s.size() && s[i + 1] == '\n') ++i; out.push_back('\n'); }
        else out.push_back(s[i]);
    }
    return trimAscii(out);
}

std::string formatEcdictTags(const std::string& tagStr, const std::string& oxford) {
    static constexpr std::pair<const char*, const char*> kMap[] = {
        { "zk", "中考" }, { "gk", "高考" }, { "cet4", "CET4" }, { "cet6", "CET6" },
        { "ky", "考研" }, { "toefl", "TOEFL" }, { "ielts", "IELTS" }, { "gre", "GRE" }
    };
    std::vector<std::string> parts;
    std::istringstream iss(tagStr);
    std::string tok;
    while (iss >> tok) {
        std::string low = toLowerAscii(tok);
        for (const auto& kv : kMap) {
            if (low == kv.first) {
                if (std::find(parts.begin(), parts.end(), kv.second) == parts.end()) parts.push_back(kv.second);
                break;
            }
        }
    }
    if (trimAscii(oxford) == "1" && std::find(parts.begin(), parts.end(), "Oxford") == parts.end()) {
        parts.push_back("Oxford");
    }
    std::string out;
    for (size_t i = 0; i < parts.size() && i < 3; ++i) {
        if (!out.empty()) out += " · ";
        out += parts[i];
    }
    return out;
}

std::string parseEcdictLemma(const std::string& exchange) {
    size_t start = 0;
    while (start < exchange.size()) {
        size_t slash = exchange.find('/', start);
        if (slash == std::string::npos) slash = exchange.size();
        if (slash - start > 2 && exchange[start] == '0' && exchange[start + 1] == ':') {
            return trimAscii(exchange.substr(start + 2, slash - start - 2));
        }
        start = slash + 1;
    }
    return {};
}

bool readCsvRecord(std::istream& in, std::vector<std::string>& fields) {
    fields.clear();
    if (!in.good()) return false;
    std::string cur;
    bool inQuotes = false, anyChar = false;
    char ch = 0;
    while (in.get(ch)) {
        anyChar = true;
        if (inQuotes) {
            if (ch == '"') {
                if (in.peek() == '"') { in.get(); cur.push_back('"'); }
                else inQuotes = false;
            } else cur.push_back(ch);
        } else if (ch == '"') {
            inQuotes = true;
        } else if (ch == ',') {
            fields.push_back(std::move(cur)); cur.clear();
        } else if (ch == '\r' || ch == '\n') {
            if (ch == '\r' && in.peek() == '\n') in.get();
            fields.push_back(std::move(cur));
            return true;
        } else {
            cur.push_back(ch);
        }
    }
    if (anyChar) { fields.push_back(std::move(cur)); return true; }
    return false;
}

void appendPackStr(std::vector<uint8_t>& buf, const std::string& s) {
    uint16_t len = static_cast<uint16_t>(std::min<size_t>(s.size(), 65535));
    buf.push_back(static_cast<uint8_t>(len & 0xFF));
    buf.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));
    if (len > 0) buf.insert(buf.end(), reinterpret_cast<const uint8_t*>(s.data()),
                            reinterpret_cast<const uint8_t*>(s.data()) + len);
}

} // namespace

bool writeHdictFile(const std::wstring& outPath, const std::string& dictName,
                    std::vector<HdictRawEntry> entries, std::string& outError) {
    if (entries.empty()) { outError = "No dictionary entries to pack"; return false; }

    std::unordered_map<std::string, size_t> seen;
    seen.reserve(entries.size());
    std::vector<HdictRawEntry> unique;
    unique.reserve(entries.size());
    for (auto& e : entries) {
        if (e.key.empty()) continue;
        auto it = seen.find(e.key);
        if (it == seen.end()) {
            seen[e.key] = unique.size();
            unique.push_back(std::move(e));
        } else {
            auto& prev = unique[it->second];
            if (prev.zh.empty() && !e.zh.empty()) prev = std::move(e);
            else if (prev.en.empty() && !e.en.empty()) prev.en = std::move(e.en);
        }
    }

    std::sort(unique.begin(), unique.end(), [](const HdictRawEntry& a, const HdictRawEntry& b) {
        size_t n = std::min(a.key.size(), b.key.size());
        int cmp = std::memcmp(a.key.data(), b.key.data(), n);
        return (cmp != 0) ? (cmp < 0) : (a.key.size() < b.key.size());
    });

    constexpr uint32_t kBlockSize = 8192;
    std::vector<std::vector<uint8_t>> compBlocks;
    std::vector<uint32_t> uncompSizes;
    std::vector<HdictIndexEntry> indexEntries;
    indexEntries.reserve(unique.size());
    std::string keyPool;
    keyPool.reserve(unique.size() * 12);
    std::vector<uint8_t> curBlock, recBuf;
    curBlock.reserve(kBlockSize + 2048);
    recBuf.reserve(512);

    auto flushBlock = [&]() -> bool {
        if (curBlock.empty()) return true;
        mz_ulong destLen = mz_compressBound(static_cast<mz_ulong>(curBlock.size()));
        std::vector<uint8_t> compressed(destLen);
        if (mz_compress2(compressed.data(), &destLen, curBlock.data(),
                         static_cast<mz_ulong>(curBlock.size()), MZ_DEFAULT_LEVEL) != MZ_OK) {
            outError = "miniz compression failed";
            return false;
        }
        compressed.resize(destLen);
        uncompSizes.push_back(static_cast<uint32_t>(curBlock.size()));
        compBlocks.push_back(std::move(compressed));
        curBlock.clear();
        return true;
    };

    for (const auto& e : unique) {
        recBuf.clear();
        appendPackStr(recBuf, e.headword);
        appendPackStr(recBuf, e.phonetic);
        appendPackStr(recBuf, e.tags);
        appendPackStr(recBuf, e.lemma);
        appendPackStr(recBuf, e.zh);
        appendPackStr(recBuf, e.en);
        if (!curBlock.empty() && curBlock.size() + recBuf.size() > kBlockSize && !flushBlock()) return false;

        indexEntries.push_back({
            static_cast<uint32_t>(keyPool.size()), static_cast<uint32_t>(e.key.size()),
            static_cast<uint32_t>(compBlocks.size()), static_cast<uint32_t>(curBlock.size())
        });
        keyPool.append(e.key);
        curBlock.insert(curBlock.end(), recBuf.begin(), recBuf.end());
    }
    if (!flushBlock()) return false;

    std::error_code ec;
    fs::path targetPath(outPath);
    if (targetPath.has_parent_path()) fs::create_directories(targetPath.parent_path(), ec);

    std::wstring tmpPath = outPath + L".tmp";
    std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) { outError = "Cannot create output dictionary file"; return false; }

    HdictHeader hdr{};
    std::memcpy(hdr.magic, "HDICT001", 8);
    hdr.version = 1;
    hdr.numEntries = static_cast<uint32_t>(indexEntries.size());
    hdr.numBlocks = static_cast<uint32_t>(compBlocks.size());
    hdr.blockSize = kBlockSize;
    ofs.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));

    std::vector<HdictBlockMeta> metas;
    metas.reserve(compBlocks.size());
    uint64_t offset = sizeof(HdictHeader);
    for (size_t i = 0; i < compBlocks.size(); ++i) {
        metas.push_back({ offset, static_cast<uint32_t>(compBlocks[i].size()), uncompSizes[i] });
        ofs.write(reinterpret_cast<const char*>(compBlocks[i].data()),
                  static_cast<std::streamsize>(compBlocks[i].size()));
        offset += compBlocks[i].size();
    }

    hdr.indexOffset = offset;
    ofs.write(reinterpret_cast<const char*>(indexEntries.data()),
              static_cast<std::streamsize>(indexEntries.size() * sizeof(HdictIndexEntry)));
    offset += indexEntries.size() * sizeof(HdictIndexEntry);

    hdr.keyPoolOffset = offset;
    ofs.write(keyPool.data(), static_cast<std::streamsize>(keyPool.size()));
    offset += keyPool.size();

    hdr.blockTableOffset = offset;
    ofs.write(reinterpret_cast<const char*>(metas.data()),
              static_cast<std::streamsize>(metas.size() * sizeof(HdictBlockMeta)));
    offset += metas.size() * sizeof(HdictBlockMeta);

    hdr.nameOffset = offset;
    uint16_t nameLen = static_cast<uint16_t>(std::min<size_t>(dictName.size(), 255));
    ofs.write(reinterpret_cast<const char*>(&nameLen), 2);
    if (nameLen > 0) ofs.write(dictName.data(), nameLen);

    ofs.seekp(0);
    ofs.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    ofs.flush();
    bool good = ofs.good();
    ofs.close();
    if (!good) {
        DeleteFileW(tmpPath.c_str());
        outError = "Failed while writing HDICT file";
        return false;
    }
    if (!MoveFileExW(tmpPath.c_str(), outPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmpPath.c_str());
        outError = "Failed to finalize HDICT file";
        return false;
    }
    return true;
}

bool buildHdictFromEcdictCsv(const std::wstring& csvPath, const std::wstring& outHdictPath,
                             bool compact, const std::atomic<bool>* cancelFlag, std::string& outError) {
    std::ifstream ifs(csvPath, std::ios::binary);
    if (!ifs.is_open()) { outError = "Cannot open downloaded ECDICT CSV"; return false; }

    std::vector<std::string> header;
    if (!readCsvRecord(ifs, header) || header.empty()) { outError = "Invalid ECDICT CSV header"; return false; }
    if (header[0].size() >= 3 && static_cast<unsigned char>(header[0][0]) == 0xEF &&
        static_cast<unsigned char>(header[0][1]) == 0xBB && static_cast<unsigned char>(header[0][2]) == 0xBF) {
        header[0].erase(0, 3);
    }

    auto findCol = [&](const char* name) -> int {
        for (size_t i = 0; i < header.size(); ++i)
            if (toLowerAscii(trimAscii(header[i])) == name) return static_cast<int>(i);
        return -1;
    };
    const int colWord = findCol("word"), colPhon = findCol("phonetic"), colDef = findCol("definition"),
              colTr = findCol("translation"), colColl = findCol("collins"), colOx = findCol("oxford"),
              colTag = findCol("tag"), colBnc = findCol("bnc"), colFrq = findCol("frq"), colEx = findCol("exchange");
    if (colWord < 0 || (colTr < 0 && colDef < 0)) { outError = "ECDICT CSV missing required columns"; return false; }

    auto getField = [](const std::vector<std::string>& row, int idx) -> std::string {
        return (idx >= 0 && static_cast<size_t>(idx) < row.size()) ? row[static_cast<size_t>(idx)] : std::string{};
    };

    std::vector<HdictRawEntry> entries;
    entries.reserve(compact ? 120000 : 780000);
    std::vector<std::string> row;
    size_t rowNum = 0;
    while (readCsvRecord(ifs, row)) {
        if ((++rowNum & 0x3FF) == 0 && cancelFlag && cancelFlag->load()) { outError = "Cancelled"; return false; }
        std::string word = trimAscii(getField(row, colWord));
        if (word.empty()) continue;
        std::string zh = replaceLiteralNewlines(getField(row, colTr));
        std::string en = replaceLiteralNewlines(getField(row, colDef));
        if (zh.empty() && en.empty()) continue;

        if (compact) {
            auto nonZero = [&](int col) { std::string v = trimAscii(getField(row, col)); return !v.empty() && v != "0"; };
            bool hasMeta = !trimAscii(getField(row, colTag)).empty() || nonZero(colColl) ||
                           trimAscii(getField(row, colOx)) == "1" || nonZero(colBnc) || nonZero(colFrq);
            if (!hasMeta && (word.find(' ') != std::string::npos || zh.empty())) continue;
        }
        entries.push_back({
            toLowerUtf8(word), std::move(word), trimAscii(getField(row, colPhon)),
            formatEcdictTags(getField(row, colTag), getField(row, colOx)),
            parseEcdictLemma(getField(row, colEx)), std::move(zh), std::move(en)
        });
    }
    return writeHdictFile(outHdictPath, compact ? "ECDICT Core" : "ECDICT", std::move(entries), outError);
}

bool buildHdictFromCedictText(const std::string& utf8Text, const std::wstring& outHdictPath,
                              const std::atomic<bool>* cancelFlag, std::string& outError) {
    std::vector<HdictRawEntry> entries;
    entries.reserve(150000);
    size_t pos = 0, lineCount = 0;
    while (pos < utf8Text.size()) {
        if ((++lineCount & 0x3FF) == 0 && cancelFlag && cancelFlag->load()) { outError = "Cancelled"; return false; }
        size_t nl = utf8Text.find('\n', pos);
        if (nl == std::string::npos) nl = utf8Text.size();
        std::string line = trimAscii(utf8Text.substr(pos, nl - pos));
        pos = nl + 1;

        if (line.empty() || line[0] == '#') continue;
        size_t sp1 = line.find(' ');
        size_t sp2 = (sp1 != std::string::npos) ? line.find(' ', sp1 + 1) : std::string::npos;
        size_t lb  = (sp2 != std::string::npos) ? line.find('[', sp2) : std::string::npos;
        size_t rb  = (lb  != std::string::npos) ? line.find(']', lb + 1) : std::string::npos;
        size_t sl  = (rb  != std::string::npos) ? line.find('/', rb + 1) : std::string::npos;
        if (sl == std::string::npos) continue;

        std::string trad = line.substr(0, sp1);
        std::string simp = line.substr(sp1 + 1, sp2 - sp1 - 1);
        std::string pinyin = convertNumberedPinyinToToneMarks(trimAscii(line.substr(lb + 1, rb - lb - 1)), true);

        std::string defs;
        size_t dpos = sl + 1;
        for (int defCount = 0; dpos < line.size() && defCount < 6; ) {
            size_t nextSl = line.find('/', dpos);
            if (nextSl == std::string::npos) break;
            std::string seg = trimAscii(line.substr(dpos, nextSl - dpos));
            dpos = nextSl + 1;
            if (seg.empty()) continue;
            seg = convertInlineBracketedPinyin(seg);
            if (!defs.empty()) defs += "\n";
            defs += seg;
            ++defCount;
        }
        if (defs.empty()) continue;

        auto pushEntry = [&](const std::string& hw, const std::string& altTag) {
            if (!hw.empty()) entries.push_back({ toLowerUtf8(hw), hw, pinyin, altTag, "", defs, defs });
        };
        pushEntry(simp, (trad != simp) ? trad : "");
        if (trad != simp) pushEntry(trad, simp);
    }
    return writeHdictFile(outHdictPath, "CC-CEDICT", std::move(entries), outError);
}

bool decompressGzipBuffer(const std::vector<uint8_t>& gzData, std::string& outText, std::string& outError) {
    outText.clear();
    std::vector<uint8_t> raw;
    if (!inflateGzipRaw(gzData.data(), gzData.size(), raw, &outError)) return false;
    outText.assign(reinterpret_cast<const char*>(raw.data()), raw.size());
    return true;
}

} // namespace hoverdict
