#pragma once

#include "common/json_lite.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace hoverdict {

// Converts UTF-8 / wide path strings into std::filesystem::path safely across Windows (UTF-16) and macOS/POSIX (UTF-8).
inline std::filesystem::path fsPathFromUtf8(const std::string& p) {
    if (p.empty()) return {};
#ifdef _WIN32
    return std::filesystem::path(utf8ToWide(p));
#else
    return std::filesystem::path(p);
#endif
}

inline std::filesystem::path fsPathFromWide(const std::wstring& p) {
    if (p.empty()) return {};
#ifdef _WIN32
    return std::filesystem::path(p);
#else
    return std::filesystem::path(wideToUtf8(p));
#endif
}

inline std::string pathToUtf8(const std::filesystem::path& p) {
#ifdef _WIN32
    return wideToUtf8(p.wstring());
#else
    return p.string();
#endif
}

inline std::wstring pathToWide(const std::filesystem::path& p) {
#ifdef _WIN32
    return p.wstring();
#else
    return utf8ToWide(p.string());
#endif
}

inline bool fileExistsUtf8(const std::string& p) {
    if (p.empty()) return false;
    std::error_code ec;
    return std::filesystem::is_regular_file(fsPathFromUtf8(p), ec);
}

inline bool fileExistsW(const std::wstring& p) {
    if (p.empty()) return false;
    std::error_code ec;
    return std::filesystem::is_regular_file(fsPathFromWide(p), ec);
}

inline bool dirExistsUtf8(const std::string& p) {
    if (p.empty()) return false;
    std::error_code ec;
    return std::filesystem::is_directory(fsPathFromUtf8(p), ec);
}

inline bool dirExistsW(const std::wstring& p) {
    if (p.empty()) return false;
    std::error_code ec;
    return std::filesystem::is_directory(fsPathFromWide(p), ec);
}

inline uint64_t getFileSize64Utf8(const std::string& p) {
    if (p.empty()) return 0;
    std::error_code ec;
    auto fp = fsPathFromUtf8(p);
    if (!std::filesystem::is_regular_file(fp, ec)) return 0;
    auto sz = std::filesystem::file_size(fp, ec);
    return ec ? 0 : static_cast<uint64_t>(sz);
}

inline uint64_t getFileSize64W(const std::wstring& p) {
    if (p.empty()) return 0;
    std::error_code ec;
    auto fp = fsPathFromWide(p);
    if (!std::filesystem::is_regular_file(fp, ec)) return 0;
    auto sz = std::filesystem::file_size(fp, ec);
    return ec ? 0 : static_cast<uint64_t>(sz);
}

inline void ensureDirRecursiveUtf8(const std::string& dir) {
    if (dir.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(fsPathFromUtf8(dir), ec);
}

inline void ensureDirRecursiveW(const std::wstring& dir) {
    if (dir.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(fsPathFromWide(dir), ec);
}

inline bool removeFileIfExistsUtf8(const std::string& p) {
    if (p.empty()) return true;
    std::error_code ec;
    std::filesystem::remove(fsPathFromUtf8(p), ec);
    return !ec;
}

inline bool removeFileIfExistsW(const std::wstring& p) {
    if (p.empty()) return true;
    std::error_code ec;
    std::filesystem::remove(fsPathFromWide(p), ec);
    return !ec;
}

inline bool removeEmptyDirW(const std::wstring& dir) {
    if (dir.empty()) return true;
    std::error_code ec;
    return std::filesystem::remove(fsPathFromWide(dir), ec);
}

inline bool atomicReplaceFileW(const std::wstring& srcPath, const std::wstring& dstPath) {
    std::error_code ec;
    auto src = fsPathFromWide(srcPath);
    auto dst = fsPathFromWide(dstPath);
    std::filesystem::rename(src, dst, ec);
    if (!ec) return true;
    // Windows rename fails if destination already exists; remove destination and retry.
    std::error_code rmEc;
    std::filesystem::remove(dst, rmEc);
    ec.clear();
    std::filesystem::rename(src, dst, ec);
    return !ec;
}

inline std::string toStoredPathUtf8(const std::wstring& absPath) {
    std::string full = wideToUtf8(absPath);
    for (char& c : full) if (c == '\\') c = '/';

    auto tryRel = [&](std::string base) -> std::string {
        for (char& c : base) if (c == '\\') c = '/';
        if (!base.empty() && base.back() != '/') base.push_back('/');
        if (full.size() > base.size() &&
            toLowerAscii(full.substr(0, base.size())) == toLowerAscii(base)) {
            return full.substr(base.size());
        }
        return {};
    };

    if (std::string rel = tryRel(platform::getUserDataDirUtf8()); !rel.empty()) return rel;
    if (std::string rel = tryRel(platform::getResourceDirUtf8()); !rel.empty()) return rel;
    if (std::string rel = tryRel(getExeDirUtf8()); !rel.empty()) return rel;
    return full;
}

inline bool readJsonFileUtf8(const std::string& path, JsonValue& out) {
    std::ifstream f(fsPathFromUtf8(path), std::ios::binary);
    if (!f.is_open()) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    return JsonValue::parse(ss.str(), out);
}

inline bool readJsonFileW(const std::wstring& path, JsonValue& out) {
    std::ifstream f(fsPathFromWide(path), std::ios::binary);
    if (!f.is_open()) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    return JsonValue::parse(ss.str(), out);
}

inline bool writeJsonFileUtf8(const std::string& path, const JsonValue& val, int indent = 2) {
    std::ofstream f(fsPathFromUtf8(path), std::ios::binary | std::ios::trunc);
    if (!f.is_open()) return false;
    std::string out = val.dump(indent) + "\n";
    f.write(out.data(), static_cast<std::streamsize>(out.size()));
    return f.good();
}

inline bool writeJsonFileW(const std::wstring& path, const JsonValue& val, int indent = 2) {
    std::ofstream f(fsPathFromWide(path), std::ios::binary | std::ios::trunc);
    if (!f.is_open()) return false;
    std::string out = val.dump(indent) + "\n";
    f.write(out.data(), static_cast<std::streamsize>(out.size()));
    return f.good();
}

} // namespace hoverdict
