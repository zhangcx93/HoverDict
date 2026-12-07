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

inline uint32_t decodeUtf8Codepoint(const std::string& s, size_t& pos) {
    if (pos >= s.size()) return 0;
    unsigned char b0 = static_cast<unsigned char>(s[pos]);
    if (b0 < 0x80) {
        ++pos;
        return b0;
    }
    if ((b0 & 0xE0) == 0xC0 && pos + 1 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        if ((b1 & 0xC0) == 0x80) {
            pos += 2;
            return ((static_cast<uint32_t>(b0 & 0x1F) << 6) | (b1 & 0x3F));
        }
    } else if ((b0 & 0xF0) == 0xE0 && pos + 2 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80) {
            pos += 3;
            return ((static_cast<uint32_t>(b0 & 0x0F) << 12) |
                    (static_cast<uint32_t>(b1 & 0x3F) << 6) |
                    (b2 & 0x3F));
        }
    } else if ((b0 & 0xF8) == 0xF0 && pos + 3 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        unsigned char b3 = static_cast<unsigned char>(s[pos + 3]);
        if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 && (b3 & 0xC0) == 0x80) {
            pos += 4;
            return ((static_cast<uint32_t>(b0 & 0x07) << 18) |
                    (static_cast<uint32_t>(b1 & 0x3F) << 12) |
                    (static_cast<uint32_t>(b2 & 0x3F) << 6) |
                    (b3 & 0x3F));
        }
    }
    ++pos;
    return 0xFFFD;
}

inline void encodeUtf8Codepoint(uint32_t cp, std::string& out) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

inline bool isAsciiLetterCp(uint32_t cp) {
    return (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z');
}

inline bool isLatinExtendedLetterCp(uint32_t cp) {
    return (cp >= 0x00C0 && cp <= 0x024F && cp != 0x00D7 && cp != 0x00F7) ||
           (cp >= 0x1E00 && cp <= 0x1EFF);
}

inline bool isLatinLetterCp(uint32_t cp) {
    return isAsciiLetterCp(cp) || isLatinExtendedLetterCp(cp);
}

inline bool isTurkishSpecialCp(uint32_t cp) {
    return cp == 0x011E || cp == 0x011F || // Ğ ğ
           cp == 0x0130 || cp == 0x0131 || // İ ı
           cp == 0x015E || cp == 0x015F;   // Ş ş
}

inline bool isTurkishLetterCp(uint32_t cp) {
    return isAsciiLetterCp(cp) || isTurkishSpecialCp(cp) ||
           cp == 0x00C7 || cp == 0x00E7 || // Ç ç
           cp == 0x00D6 || cp == 0x00F6 || // Ö ö
           cp == 0x00DC || cp == 0x00FC || // Ü ü
           cp == 0x00C2 || cp == 0x00E2 || // Â â
           cp == 0x00CE || cp == 0x00EE || // Î î
           cp == 0x00DB || cp == 0x00FB;   // Û û
}

inline bool isCjkIdeographCp(uint32_t cp) {
    return (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0x3400 && cp <= 0x4DBF) ||
           (cp >= 0xF900 && cp <= 0xFAFF) ||
           (cp >= 0x20000 && cp <= 0x2A6DF);
}

inline bool isKanaCp(uint32_t cp) {
    return (cp >= 0x3040 && cp <= 0x30FF) || (cp >= 0x31F0 && cp <= 0x31FF);
}

inline bool isHangulCp(uint32_t cp) {
    return (cp >= 0xAC00 && cp <= 0xD7AF) ||
           (cp >= 0x1100 && cp <= 0x11FF) ||
           (cp >= 0x3130 && cp <= 0x318F);
}

inline bool isCyrillicCp(uint32_t cp) {
    return (cp >= 0x0400 && cp <= 0x04FF) || (cp >= 0x0500 && cp <= 0x052F);
}

inline bool isArabicCp(uint32_t cp) {
    return (cp >= 0x0600 && cp <= 0x06FF) ||
           (cp >= 0x0750 && cp <= 0x077F) ||
           (cp >= 0x08A0 && cp <= 0x08FF) ||
           (cp >= 0xFB50 && cp <= 0xFDFF) ||
           (cp >= 0xFE70 && cp <= 0xFEFF);
}

inline bool isGreekCp(uint32_t cp) {
    return (cp >= 0x0370 && cp <= 0x03FF);
}

inline bool isUnicodeLetterCp(uint32_t cp) {
    return isLatinLetterCp(cp) || isCjkIdeographCp(cp) || isKanaCp(cp) ||
           isHangulCp(cp) || isCyrillicCp(cp) || isArabicCp(cp) || isGreekCp(cp);
}

inline bool isUnicodeUpperCp(uint32_t cp) {
    if (cp >= 'A' && cp <= 'Z') return true;
    if (cp >= 0x00C0 && cp <= 0x00DE && cp != 0x00D7) return true;
    if (cp == 0x0130 || cp == 0x011E || cp == 0x015E || cp == 0x0178) return true;
    if (cp >= 0x0100 && cp <= 0x017E && (cp % 2 == 0) && cp != 0x0130 && cp != 0x0138) return true;
    if (cp >= 0x0410 && cp <= 0x042F) return true;
    if (cp == 0x0401) return true;
    if (cp >= 0x0391 && cp <= 0x03A9) return true;
    return false;
}

inline uint32_t toLowerCodepoint(uint32_t cp, bool turkishMode = false) {
    if (turkishMode && cp == 'I') return 0x0131; // Turkish I -> ı
    if (cp == 0x0130) return 'i';                // Turkish İ -> i
    if (cp >= 'A' && cp <= 'Z') return cp - 'A' + 'a';
    if (cp >= 0x00C0 && cp <= 0x00DE && cp != 0x00D7) return cp + 0x20;
    if (cp == 0x0178) return 0x00FF;             // Ÿ -> ÿ
    if (cp == 0x011E) return 0x011F;             // Ğ -> ğ
    if (cp == 0x015E) return 0x015F;             // Ş -> ş
    // Latin Extended-A standard even->odd pairs (0x0100..0x012E, 0x0132..0x0136, 0x014A..0x0176)
    if ((cp >= 0x0100 && cp <= 0x012E && (cp % 2 == 0)) ||
        (cp >= 0x0132 && cp <= 0x0136 && (cp % 2 == 0)) ||
        (cp >= 0x014A && cp <= 0x0176 && (cp % 2 == 0))) {
        return cp + 1;
    }
    // Latin Extended-A odd->even pairs (0x0139..0x0147, 0x0179..0x017D)
    if ((cp >= 0x0139 && cp <= 0x0147 && (cp % 2 == 1)) ||
        (cp >= 0x0179 && cp <= 0x017D && (cp % 2 == 1))) {
        return cp + 1;
    }
    if (cp >= 0x0410 && cp <= 0x042F) return cp + 0x20; // Cyrillic А-Я -> а-я
    if (cp == 0x0401) return 0x0451;                    // Ё -> ё
    if (cp >= 0x0391 && cp <= 0x03A9 && cp != 0x03A2) return cp + 0x20; // Greek Α-Ω -> α-ω
    return cp;
}

inline std::string toLowerUtf8(const std::string& s, bool turkishMode = false) {
    std::string out;
    out.reserve(s.size() + 4);
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        // Handle decomposed İ (I + U+0307 combining dot above)
        if (cp == 'I' && pos + 1 < s.size() &&
            static_cast<unsigned char>(s[pos]) == 0xCC &&
            static_cast<unsigned char>(s[pos + 1]) == 0x87) {
            pos += 2;
            out.push_back('i');
            continue;
        }
        encodeUtf8Codepoint(toLowerCodepoint(cp, turkishMode), out);
    }
    return out;
}

inline bool isCjkDominantUtf8(const std::string& s) {
    int cjk = 0;
    int other = 0;
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp)) ++cjk;
        else if (isLatinLetterCp(cp) || isCyrillicCp(cp) || isArabicCp(cp)) ++other;
    }
    return cjk > 0 && cjk * 2 >= other;
}

inline bool hasTurkishSpecificChars(const std::string& s) {
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (isTurkishSpecialCp(cp)) return true;
    }
    return false;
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
