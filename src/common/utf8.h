#pragma once

#include <windows.h>
#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace hoverdict {

inline std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

inline std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

inline std::string trimAscii(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && static_cast<unsigned char>(s[a]) <= 0x20) ++a;
    size_t b = s.size();
    while (b > a && static_cast<unsigned char>(s[b - 1]) <= 0x20) --b;
    return s.substr(a, b - a);
}

inline std::string toLowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

inline bool isAsciiAlpha(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

inline bool isWordChar(char c) {
    return isAsciiAlpha(c) || c == '\'' || c == '-';
}

inline std::string getExeDirUtf8() {
    wchar_t buf[MAX_PATH * 4]{};
    DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (n == 0) return ".";
    std::wstring path(buf, n);
    size_t pos = path.find_last_of(L"\\/");
    if (pos != std::wstring::npos) path.resize(pos);
    return wideToUtf8(path);
}

inline std::wstring resolvePathW(const std::string& pathUtf8) {
    if (pathUtf8.empty()) return {};
    std::wstring w = utf8ToWide(pathUtf8);
    // Check if absolute (drive letter or UNC)
    if ((w.size() >= 2 && w[1] == L':') || (w.size() >= 2 && w[0] == L'\\' && w[1] == L'\\')) {
        return w;
    }
    std::wstring base = utf8ToWide(getExeDirUtf8());
    return base + L"\\" + w;
}

// Convert UTF-8 byte offset/length to UTF-16 code unit offset/length (for DirectWrite)
inline void utf8SpanToUtf16Span(const std::string& utf8, size_t byteStart, size_t byteLen,
                                uint32_t& outStart16, uint32_t& outLen16) {
    if (byteStart > utf8.size()) byteStart = utf8.size();
    if (byteStart + byteLen > utf8.size()) byteLen = utf8.size() - byteStart;
    outStart16 = (byteStart == 0)
        ? 0u
        : static_cast<uint32_t>(MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(byteStart), nullptr, 0));
    outLen16 = (byteLen == 0)
        ? 0u
        : static_cast<uint32_t>(MultiByteToWideChar(CP_UTF8, 0, utf8.data() + byteStart, static_cast<int>(byteLen), nullptr, 0));
}

inline std::string base64Encode(const uint8_t* data, size_t len) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= len) {
        uint32_t n = (static_cast<uint32_t>(data[i]) << 16) |
                     (static_cast<uint32_t>(data[i + 1]) << 8) |
                     static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTable[(n >> 18) & 63]);
        out.push_back(kTable[(n >> 12) & 63]);
        out.push_back(kTable[(n >> 6) & 63]);
        out.push_back(kTable[n & 63]);
        i += 3;
    }
    if (i < len) {
        uint32_t n = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) n |= static_cast<uint32_t>(data[i + 1]) << 8;
        out.push_back(kTable[(n >> 18) & 63]);
        out.push_back(kTable[(n >> 12) & 63]);
        out.push_back((i + 1 < len) ? kTable[(n >> 6) & 63] : '=');
        out.push_back('=');
    }
    return out;
}

} // namespace hoverdict
