#pragma once

#include "common/json_lite.h"
#include "common/utf8.h"

#include <windows.h>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>

namespace hoverdict {

inline bool fileExistsW(const std::wstring& p) {
    if (p.empty()) return false;
    DWORD attr = GetFileAttributesW(p.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

inline uint64_t getFileSize64W(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &data)) return 0;
    if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return 0;
    return (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
}

inline void ensureDirRecursiveW(const std::wstring& dir) {
    if (dir.empty()) return;
    DWORD attr = GetFileAttributesW(dir.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) return;
    size_t slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos && slash > 0) {
        std::wstring parent = dir.substr(0, slash);
        if (parent.size() >= 2 && !(parent.size() == 2 && parent[1] == L':')) {
            ensureDirRecursiveW(parent);
        }
    }
    CreateDirectoryW(dir.c_str(), nullptr);
}

inline std::string toStoredPathUtf8(const std::wstring& absPath) {
    std::string full = wideToUtf8(absPath);
    for (char& c : full) if (c == '\\') c = '/';
    std::string base = getExeDirUtf8();
    for (char& c : base) if (c == '\\') c = '/';
    if (!base.empty() && base.back() != '/') base.push_back('/');
    if (full.size() > base.size() &&
        toLowerAscii(full.substr(0, base.size())) == toLowerAscii(base)) {
        return full.substr(base.size());
    }
    return full;
}

inline bool readJsonFileW(const std::wstring& path, JsonValue& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    return JsonValue::parse(ss.str(), out);
}

inline bool writeJsonFileW(const std::wstring& path, const JsonValue& val, int indent = 2) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f.is_open()) return false;
    std::string out = val.dump(indent) + "\n";
    f.write(out.data(), static_cast<std::streamsize>(out.size()));
    return f.good();
}

} // namespace hoverdict
