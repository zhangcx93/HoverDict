#pragma once

#include "platform/platform.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace hoverdict {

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
            uint32_t cp = ((static_cast<uint32_t>(b0 & 0x1F) << 6) | (b1 & 0x3F));
            if (cp >= 0x80) {
                pos += 2;
                return cp;
            }
        }
    } else if ((b0 & 0xF0) == 0xE0 && pos + 2 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80) {
            uint32_t cp = ((static_cast<uint32_t>(b0 & 0x0F) << 12) |
                           (static_cast<uint32_t>(b1 & 0x3F) << 6) |
                           (b2 & 0x3F));
            if (cp >= 0x800 && (cp < 0xD800 || cp > 0xDFFF)) {
                pos += 3;
                return cp;
            }
        }
    } else if ((b0 & 0xF8) == 0xF0 && pos + 3 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        unsigned char b3 = static_cast<unsigned char>(s[pos + 3]);
        if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 && (b3 & 0xC0) == 0x80) {
            uint32_t cp = ((static_cast<uint32_t>(b0 & 0x07) << 18) |
                           (static_cast<uint32_t>(b1 & 0x3F) << 12) |
                           (static_cast<uint32_t>(b2 & 0x3F) << 6) |
                           (b3 & 0x3F));
            if (cp >= 0x10000 && cp <= 0x10FFFF) {
                pos += 4;
                return cp;
            }
        }
    }
    ++pos;
    return 0xFFFD;
}

inline void encodeUtf8Codepoint(uint32_t cp, std::string& out) {
    if ((cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) cp = 0xFFFD;
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// Pure portable UTF-8 <-> std::wstring conversion (UTF-16 on Windows, UTF-32 on macOS/POSIX).
inline std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    std::wstring out;
    out.reserve(s.size());
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        if constexpr (sizeof(wchar_t) == 2) {
            if (cp <= 0xFFFF) {
                out.push_back(static_cast<wchar_t>(cp));
            } else if (cp <= 0x10FFFF) {
                uint32_t v = cp - 0x10000;
                out.push_back(static_cast<wchar_t>(0xD800 + (v >> 10)));
                out.push_back(static_cast<wchar_t>(0xDC00 + (v & 0x3FF)));
            } else {
                out.push_back(static_cast<wchar_t>(0xFFFD));
            }
        } else {
            out.push_back(static_cast<wchar_t>(cp));
        }
    }
    return out;
}

inline std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    std::string out;
    out.reserve(w.size() * 2);
    for (size_t i = 0; i < w.size(); ++i) {
        if constexpr (sizeof(wchar_t) == 2) {
            uint32_t u = static_cast<uint16_t>(w[i]);
            if (u >= 0xD800 && u <= 0xDBFF && i + 1 < w.size()) {
                uint32_t low = static_cast<uint16_t>(w[i + 1]);
                if (low >= 0xDC00 && low <= 0xDFFF) {
                    uint32_t cp = 0x10000 + (((u - 0xD800) << 10) | (low - 0xDC00));
                    encodeUtf8Codepoint(cp, out);
                    ++i;
                    continue;
                }
            }
            encodeUtf8Codepoint(u, out);
        } else {
            encodeUtf8Codepoint(static_cast<uint32_t>(w[i]), out);
        }
    }
    return out;
}

// Explicit binary UTF-16LE <-> UTF-8 helpers (independent of host sizeof(wchar_t)).
inline std::string utf16LeToUtf8(const uint8_t* bytes, size_t byteLen) {
    if (!bytes || byteLen < 2) return {};
    size_t units = byteLen / 2;
    while (units > 0) {
        uint16_t last = static_cast<uint16_t>(bytes[(units - 1) * 2] | (bytes[(units - 1) * 2 + 1] << 8));
        if (last == 0) --units;
        else break;
    }
    std::string out;
    out.reserve(units * 2);
    for (size_t i = 0; i < units; ++i) {
        uint32_t u = static_cast<uint16_t>(bytes[i * 2] | (bytes[i * 2 + 1] << 8));
        if (u >= 0xD800 && u <= 0xDBFF && i + 1 < units) {
            uint32_t low = static_cast<uint16_t>(bytes[(i + 1) * 2] | (bytes[(i + 1) * 2 + 1] << 8));
            if (low >= 0xDC00 && low <= 0xDFFF) {
                uint32_t cp = 0x10000 + (((u - 0xD800) << 10) | (low - 0xDC00));
                encodeUtf8Codepoint(cp, out);
                ++i;
                continue;
            }
        }
        encodeUtf8Codepoint(u, out);
    }
    return out;
}

inline std::vector<uint8_t> utf8ToUtf16LeBytes(const std::string& s) {
    std::vector<uint8_t> out;
    out.reserve(s.size() * 2);
    auto pushU16 = [&](uint16_t u) {
        out.push_back(static_cast<uint8_t>(u & 0xFF));
        out.push_back(static_cast<uint8_t>((u >> 8) & 0xFF));
    };
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (cp <= 0xFFFF) {
            pushU16(static_cast<uint16_t>(cp));
        } else if (cp <= 0x10FFFF) {
            uint32_t v = cp - 0x10000;
            pushU16(static_cast<uint16_t>(0xD800 + (v >> 10)));
            pushU16(static_cast<uint16_t>(0xDC00 + (v & 0x3FF)));
        }
    }
    return out;
}

inline std::string trimAscii(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && static_cast<unsigned char>(s[a]) <= 0x20) ++a;
    size_t b = s.size();
    while (b > a && static_cast<unsigned char>(s[b - 1]) <= 0x20) --b;
    return s.substr(a, b - a);
}

inline std::string collapseSpacesUtf8(const std::string& s, bool collapseNewlines = true, size_t maxRawBytes = 0) {
    std::string out;
    out.reserve(maxRawBytes ? std::min(s.size(), maxRawBytes) : s.size());
    bool prevSpace = true;
    size_t pos = 0;
    while (pos < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[pos]);
        if (c < 0x80) {
            ++pos;
            bool isWs = collapseNewlines ? (c == ' ' || c == '\t' || c == '\r' || c == '\n')
                                         : (c == ' ' || c == '\t');
            if (isWs) {
                if (!prevSpace) {
                    if (maxRawBytes && out.size() + 1 > maxRawBytes) break;
                    out.push_back(' ');
                    prevSpace = true;
                }
            } else {
                if (maxRawBytes && out.size() + 1 > maxRawBytes) break;
                out.push_back(static_cast<char>(c));
                prevSpace = false;
            }
        } else {
            size_t nextPos = pos;
            uint32_t cp = decodeUtf8Codepoint(s, nextPos);
            if (cp == 0xFFFD && (nextPos - pos) != 3) {
                if (maxRawBytes && out.size() + 3 > maxRawBytes) break;
                encodeUtf8Codepoint(cp, out);
            } else {
                size_t len = nextPos - pos;
                if (maxRawBytes && out.size() + len > maxRawBytes) break;
                out.append(s, pos, len);
            }
            prevSpace = false;
            pos = nextPos;
        }
        if (maxRawBytes && out.size() >= maxRawBytes) break;
    }
    return trimAscii(out);
}

inline std::string toLowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

inline bool asciiCaseInsensitiveEquals(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
        char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] - 'A' + 'a') : b[i];
        if (ca != cb) return false;
    }
    return true;
}

inline bool asciiStartsWithIgnoreCase(std::string_view s, std::string_view prefix) {
    if (s.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        char ca = (s[i] >= 'A' && s[i] <= 'Z') ? static_cast<char>(s[i] - 'A' + 'a') : s[i];
        char cb = (prefix[i] >= 'A' && prefix[i] <= 'Z') ? static_cast<char>(prefix[i] - 'A' + 'a') : prefix[i];
        if (ca != cb) return false;
    }
    return true;
}

inline bool isAsciiAlpha(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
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

inline bool isCjkIdeographCp(uint32_t cp) {
    return (cp >= 0x3005 && cp <= 0x3007) || cp == 0x303B || // 々 〆 〇 〻
           (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0x3400 && cp <= 0x4DBF) ||
           (cp >= 0xF900 && cp <= 0xFAFF) ||
           (cp >= 0x20000 && cp <= 0x2EE5F) ||
           (cp >= 0x2F800 && cp <= 0x2FA1F) ||
           (cp >= 0x30000 && cp <= 0x323AF);
}

inline bool isHiraganaCp(uint32_t cp) {
    return (cp >= 0x3040 && cp <= 0x309F) || (cp >= 0x1B001 && cp <= 0x1B11F);
}

inline bool isKatakanaCp(uint32_t cp) {
    return (cp >= 0x30A1 && cp <= 0x30FF && cp != 0x30FB) ||
           (cp >= 0x31F0 && cp <= 0x31FF) ||
           (cp >= 0xFF66 && cp <= 0xFF9F) || cp == 0x1B000 || (cp >= 0x1B120 && cp <= 0x1B16F);
}

inline bool isKanaCp(uint32_t cp) {
    return isHiraganaCp(cp) || isKatakanaCp(cp);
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
    if (cp == 0x060C || cp == 0x061B || cp == 0x061F || cp == 0x06D4) return false; // Arabic/Urdu punct
    return (cp >= 0x0600 && cp <= 0x06FF) ||
           (cp >= 0x0750 && cp <= 0x077F) ||
           (cp >= 0x08A0 && cp <= 0x08FF) ||
           (cp >= 0xFB50 && cp <= 0xFDFF) ||
           (cp >= 0xFE70 && cp <= 0xFEFF);
}

inline bool isHebrewCp(uint32_t cp) {
    if (cp == 0x05BE || cp == 0x05C0 || cp == 0x05C3 || cp == 0x05F3 || cp == 0x05F4) return false;
    return (cp >= 0x0590 && cp <= 0x05FF) || (cp >= 0xFB1D && cp <= 0xFB4F);
}

inline bool isSpacedIndicCp(uint32_t cp) {
    if (cp == 0x0964 || cp == 0x0965) return false; // Devanagari danda / double danda
    return (cp >= 0x0900 && cp <= 0x0DFF);          // Devanagari, Bengali, Gurmukhi, Gujarati, Oriya, Tamil, Telugu, Kannada, Malayalam, Sinhala
}

inline bool isGreekCp(uint32_t cp) {
    return (cp >= 0x0370 && cp <= 0x03FF) || (cp >= 0x1F00 && cp <= 0x1FFF);
}

inline bool isCasedScriptCp(uint32_t cp) {
    return isLatinLetterCp(cp) || isCyrillicCp(cp) || isGreekCp(cp);
}

inline bool isEastAsianWideCp(uint32_t cp) {
    return isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp);
}

// Universal non-spacing combining marks (Latin/Cyrillic/Greek diacritics, Hebrew/Arabic points,
// Indic/Southeast Asian/Tibetan stacked vowels & tone marks).
inline bool isUnicodeCombiningMarkCp(uint32_t cp) {
    return (cp >= 0x0300 && cp <= 0x036F) ||
           (cp >= 0x0483 && cp <= 0x0489) ||
           (cp >= 0x0591 && cp <= 0x05BD) || cp == 0x05BF || cp == 0x05C1 || cp == 0x05C2 ||
           cp == 0x05C4 || cp == 0x05C5 || cp == 0x05C7 ||
           (cp >= 0x064B && cp <= 0x065F) || cp == 0x0670 ||
           (cp >= 0x0900 && cp <= 0x0902) || cp == 0x093A || cp == 0x093C ||
           (cp >= 0x0941 && cp <= 0x0948) || cp == 0x094D || (cp >= 0x0951 && cp <= 0x0957) ||
           (cp >= 0x0962 && cp <= 0x0963) || // Devanagari Mn
           cp == 0x0981 || cp == 0x09BC || (cp >= 0x09C1 && cp <= 0x09C4) || cp == 0x09CD ||
           (cp >= 0x09E2 && cp <= 0x09E3) || // Bengali Mn
           (cp >= 0x0A01 && cp <= 0x0A02) || cp == 0x0A3C || (cp >= 0x0A41 && cp <= 0x0A42) ||
           (cp >= 0x0A47 && cp <= 0x0A48) || (cp >= 0x0A4B && cp <= 0x0A4D) || cp == 0x0A51 ||
           (cp >= 0x0A70 && cp <= 0x0A71) || cp == 0x0A75 || // Gurmukhi Mn
           (cp >= 0x0A81 && cp <= 0x0A82) || cp == 0x0ABC || (cp >= 0x0AC1 && cp <= 0x0AC5) ||
           (cp >= 0x0AC7 && cp <= 0x0AC8) || cp == 0x0ACD || (cp >= 0x0AE2 && cp <= 0x0AE3) || // Gujarati Mn
           cp == 0x0B82 || cp == 0x0BC0 || cp == 0x0BCD ||
           (cp >= 0x0C3E && cp <= 0x0C40) || (cp >= 0x0C46 && cp <= 0x0C48) || (cp >= 0x0C4A && cp <= 0x0C4D) ||
           cp == 0x0CBC || cp == 0x0CCD || (cp >= 0x0D3B && cp <= 0x0D3C) ||
           (cp >= 0x0D41 && cp <= 0x0D44) || cp == 0x0D4D || // South Indic Mn
           cp == 0x0E31 || (cp >= 0x0E34 && cp <= 0x0E3A) || (cp >= 0x0E47 && cp <= 0x0E4E) ||
           cp == 0x0EB1 || (cp >= 0x0EB4 && cp <= 0x0EBC) || (cp >= 0x0EC8 && cp <= 0x0ECD) ||
           (cp >= 0x0F71 && cp <= 0x0F84) || (cp >= 0x0F8D && cp <= 0x0FBC) ||
           (cp >= 0x102D && cp <= 0x103A) || (cp >= 0x17B7 && cp <= 0x17D3) ||
           (cp >= 0x1AB0 && cp <= 0x1AFF) || (cp >= 0x1DC0 && cp <= 0x1DFF) ||
           (cp >= 0x20D0 && cp <= 0x20FF) || cp == 0x3099 || cp == 0x309A ||
           (cp >= 0xFE00 && cp <= 0xFE0F) || (cp >= 0xFE20 && cp <= 0xFE2F) ||
           (cp >= 0xE0100 && cp <= 0xE01EF);
}

// Brahmic/Tibetan scripts written continuously without inter-word ASCII spaces.
inline bool isUnspacedBrahmicCp(uint32_t cp) {
    return (cp >= 0x0E01 && cp <= 0x0E5B) || // Thai
           (cp >= 0x0E81 && cp <= 0x0EFF) || // Lao
           (cp >= 0x0F00 && cp <= 0x0FFF) || // Tibetan
           (cp >= 0x1000 && cp <= 0x109F) || (cp >= 0xAA60 && cp <= 0xAA7F) || // Myanmar
           (cp >= 0x1780 && cp <= 0x17FF) || (cp >= 0x19E0 && cp <= 0x19FF);   // Khmer
}

// Scripts written continuously without inter-word spaces (explicitly excludes space-delimited Hangul).
inline bool isUnspacedScriptCp(uint32_t cp) {
    return isCjkIdeographCp(cp) || isKanaCp(cp) || isUnspacedBrahmicCp(cp);
}

inline bool isUnspacedBrahmicCombiningCp(uint32_t cp) {
    return isUnicodeCombiningMarkCp(cp);
}

inline bool isUnicodePunctOrSymbolCp(uint32_t cp) {
    if (cp < 0x80) return !isAsciiLetterCp(cp) && !(cp >= '0' && cp <= '9');
    if (cp <= 0x00BF || cp == 0x00D7 || cp == 0x00F7) return true;
    if (cp == 0x05BE || cp == 0x05C0 || cp == 0x05C3 || cp == 0x05F3 || cp == 0x05F4) return true; // Hebrew punct
    if (cp == 0x060C || cp == 0x061B || cp == 0x061F || cp == 0x06D4) return true; // Arabic/Urdu punct
    if (cp == 0x0964 || cp == 0x0965) return true; // Devanagari danda / double danda
    if (cp >= 0x2000 && cp <= 0x2BFF) return true; // General punct, spaces, currency, arrows, math, box, symbols, dingbats
    if (cp >= 0x2E00 && cp <= 0x2E7F) return true; // Supplemental punctuation
    if (cp >= 0x3000 && cp <= 0x303F && !(cp >= 0x3005 && cp <= 0x3007) && cp != 0x303B) return true; // CJK punct (keep 々〆〇〻)
    if (cp == 0x30A0 || cp == 0x30FB) return true; // ゠ double hyphen, ・ Katakana middle dot
    if (cp == 0xFEFF || (cp >= 0xFE30 && cp <= 0xFE6F)) return true;
    if ((cp >= 0xFF01 && cp <= 0xFF0F) || (cp >= 0xFF1A && cp <= 0xFF20) ||
        (cp >= 0xFF3B && cp <= 0xFF40) || (cp >= 0xFF5B && cp <= 0xFF65) ||
        (cp >= 0xFFE0 && cp <= 0xFFEE)) return true;
    if ((cp >= 0xD800 && cp <= 0xDFFF) || (cp >= 0xFDD0 && cp <= 0xFDEF) ||
        (cp >= 0xFFFD && cp <= 0xFFFF) || ((cp & 0xFFFFu) >= 0xFFFEu)) return true;
    if ((cp >= 0x1D000 && cp <= 0x1D3FF) || (cp >= 0x1D7CE && cp <= 0x1D7FF) ||
        (cp >= 0x1F000 && cp <= 0x1FFFF) || (cp >= 0xE0000 && cp <= 0xE00FF) ||
        (cp >= 0xF0000 && cp <= 0x10FFFF)) return true;
    return false;
}

// Universal Unicode word-letter / mark test across all human writing systems (no per-script allowlist).
inline bool isUnicodeLetterCp(uint32_t cp) {
    if (cp < 0x80) return isAsciiLetterCp(cp);
    if (cp > 0x10FFFF) return false;
    if (cp >= 0xFF10 && cp <= 0xFF19) return false; // Fullwidth digits
    return !isUnicodePunctOrSymbolCp(cp);
}

inline uint32_t toLowerCodepoint(uint32_t cp, bool turkishMode = false) {
    if (turkishMode && cp == 'I') return 0x0131; // Turkish I -> ı
    if (cp == 0x0130) return 'i';                // Turkish İ -> i
    if (cp >= 'A' && cp <= 'Z') return cp - 'A' + 'a';
    if (cp >= 0x00C0 && cp <= 0x00DE && cp != 0x00D7) return cp + 0x20;
    if (cp == 0x0178) return 0x00FF;             // Ÿ -> ÿ
    if (cp == 0x011E) return 0x011F;             // Ğ -> ğ
    if (cp == 0x015E) return 0x015F;             // Ş -> ş
    if ((cp >= 0x0100 && cp <= 0x012E && (cp % 2 == 0)) ||
        (cp >= 0x0132 && cp <= 0x0136 && (cp % 2 == 0)) ||
        (cp >= 0x014A && cp <= 0x0176 && (cp % 2 == 0))) {
        return cp + 1;
    }
    if ((cp >= 0x0139 && cp <= 0x0147 && (cp % 2 == 1)) ||
        (cp >= 0x0179 && cp <= 0x017D && (cp % 2 == 1))) {
        return cp + 1;
    }
    if (((cp >= 0x1E00 && cp <= 0x1E94) || (cp >= 0x1EA0 && cp <= 0x1EFE)) && (cp % 2 == 0)) {
        return cp + 1;
    }
    if (cp == 0x1E9E) return 0x00DF;                    // ẞ -> ß
    if (cp >= 0x0410 && cp <= 0x042F) return cp + 0x20; // Cyrillic А-Я -> а-я
    if (cp >= 0x0400 && cp <= 0x040F) return cp + 0x50; // Cyrillic Ѐ-Џ (incl. Ё -> ё)
    if (cp >= 0x0391 && cp <= 0x03A9 && cp != 0x03A2) return cp + 0x20; // Greek Α-Ω -> α-ω
    if (cp == 0x0386) return 0x03AC;
    if (cp >= 0x0388 && cp <= 0x038A) return cp + 0x25;
    if (cp == 0x038C) return 0x03CC;
    if (cp == 0x038E || cp == 0x038F) return cp + 0x3F;
    return cp;
}

inline bool isUnicodeUpperCp(uint32_t cp) {
    return toLowerCodepoint(cp, false) != cp;
}

inline std::string toLowerUtf8(const std::string& s, bool turkishMode = false) {
    std::string out;
    out.reserve(s.size() + 4);
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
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

struct ScriptCounts {
    int latin = 0;
    int cjk = 0;
    int kana = 0;
    int hangul = 0;
    int cyrillic = 0;
    int arabic = 0;
    int greek = 0;
    int hebrew = 0;
    int indic = 0;
    int unspacedBrahmic = 0;
    int otherAlpha = 0;
    int cjkAll() const { return cjk + kana + hangul; }
    int unspaced() const { return cjk + kana + unspacedBrahmic; }
    int spaced() const { return latin + hangul + cyrillic + arabic + greek + hebrew + indic + otherAlpha; }
    int nonCjk() const { return latin + cyrillic + arabic + greek + hebrew + indic + unspacedBrahmic + otherAlpha; }
    int total() const { return cjkAll() + nonCjk(); }
};

inline ScriptCounts countScriptsUtf8(const std::string& s) {
    ScriptCounts sc;
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (isCjkIdeographCp(cp)) ++sc.cjk;
        else if (isKanaCp(cp)) ++sc.kana;
        else if (isHangulCp(cp)) ++sc.hangul;
        else if (isLatinLetterCp(cp)) ++sc.latin;
        else if (isCyrillicCp(cp)) ++sc.cyrillic;
        else if (isArabicCp(cp)) ++sc.arabic;
        else if (isGreekCp(cp)) ++sc.greek;
        else if (isHebrewCp(cp)) {
            if (!isUnicodeCombiningMarkCp(cp)) ++sc.hebrew;
        } else if (isSpacedIndicCp(cp)) {
            if (!isUnicodeCombiningMarkCp(cp)) ++sc.indic;
        } else if (isUnspacedBrahmicCp(cp)) {
            if (!isUnicodeCombiningMarkCp(cp)) ++sc.unspacedBrahmic;
        } else if (isUnicodeLetterCp(cp) && !isUnicodeCombiningMarkCp(cp)) {
            ++sc.otherAlpha;
        }
    }
    return sc;
}

// East-Asian wide-script dominance (Hanzi/Kanji + Kana + Hangul); used for typography & glyph-width layout.
inline bool isCjkDominantUtf8(const std::string& s) {
    ScriptCounts sc = countScriptsUtf8(s);
    int cjk = sc.cjkAll();
    return cjk > 0 && cjk * 2 >= sc.nonCjk();
}

// Han-only (Chinese) dominance: excludes Japanese (Kana) and Korean (Hangul).
inline bool isHanDominantUtf8(const std::string& s) {
    ScriptCounts sc = countScriptsUtf8(s);
    const int nonHan = sc.total() - sc.cjk;
    return sc.cjk > 0 && sc.kana == 0 && sc.hangul == 0 && sc.cjk * 2 >= nonHan;
}

// Unspaced-script dominance (Chinese/Japanese/Thai/Lao/Khmer/Myanmar/Tibetan — explicitly excludes spaced Hangul).
inline bool isUnspacedDominantUtf8(const std::string& s) {
    ScriptCounts sc = countScriptsUtf8(s);
    const int unspaced = sc.unspaced();
    return unspaced > 0 && unspaced * 2 >= sc.spaced();
}

inline size_t countUtf8Codepoints(const std::string& s) {
    size_t n = 0, pos = 0;
    while (pos < s.size()) { decodeUtf8Codepoint(s, pos); ++n; }
    return n;
}

inline std::string truncateUtf8Bytes(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t n = maxBytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    return s.substr(0, n);
}

inline std::string normalizeQuotesAndHyphens(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (cp == 0x00AD) {
            continue; // Strip soft hyphen
        } else if (cp == 0x2018 || cp == 0x2019 || cp == 0x02BC) {
            out.push_back('\'');
        } else if (cp == 0x2010 || cp == 0x2011 || cp == 0x2012 ||
                   cp == 0x2013 || cp == 0x2014 || cp == 0x2212) {
            out.push_back('-');
        } else {
            encodeUtf8Codepoint(cp, out);
        }
    }
    return out;
}

// Shared calibrated proportional glyph visual width (in em units) across OCR sub-token slicing and pixel word locating.
inline float visualEmWidthOfCp(uint32_t cp) {
    if (isUnicodeCombiningMarkCp(cp) || cp == 0x00AD) return 0.0f;
    if (cp <= 0x20 || cp == 0x00A0 || cp == 0x3000) return (cp == 0x3000) ? 1.00f : 0.38f;
    // CJK half-blank brackets / corner quotes have ~0.52em ink inside trimmed OCR word boxes
    if (cp == 0x3008 || cp == 0x3009 || cp == 0x300A || cp == 0x300B ||
        cp == 0x300C || cp == 0x300D || cp == 0x300E || cp == 0x300F ||
        cp == 0x3010 || cp == 0x3011 || cp == 0x3014 || cp == 0x3015 ||
        cp == 0xFF08 || cp == 0xFF09 || cp == 0xFF3B || cp == 0xFF3D) {
        return 0.52f;
    }
    if (isCjkIdeographCp(cp) || isKanaCp(cp) || (cp >= 0x3001 && cp <= 0x303F) || (cp >= 0xFF01 && cp <= 0xFF60)) {
        return 1.00f;
    }
    if (isHangulCp(cp)) return 0.94f;
    if (cp == 'i' || cp == 'l' || cp == 'I' || cp == '1' || cp == 'j' || cp == 't' ||
        cp == 'f' || cp == 'r' || cp == '\'' || cp == '"' || cp == '.' || cp == ',' ||
        cp == ':' || cp == ';' || cp == '!' || cp == '|' || cp == '(' || cp == ')' ||
        cp == '[' || cp == ']' || cp == '{' || cp == '}' || cp == '/' || cp == '\\' ||
        cp == '-' || cp == 0x2018 || cp == 0x2019 || cp == 0x201C || cp == 0x201D ||
        cp == 0x00AB || cp == 0x00BB ||
        (cp >= 0x00EC && cp <= 0x00EF) || cp == 0x0130 || cp == 0x0131 || cp == 0x0142 ||
        cp == 0x0456 || cp == 0x0457 || cp == 0x0406 || cp == 0x0407 || cp == 0x0458 || cp == 0x0408 ||
        cp == 0x03B9 || cp == 0x03AF || cp == 0x03CA || cp == 0x0390 || cp == 0x0399 ||
        cp == 0x05D9 || cp == 0x05D5 || cp == 0x05DF) {
        return 0.34f;
    }
    if (cp == 'm' || cp == 'w' || cp == 'M' || cp == 'W' || cp == '@' || cp == '%' ||
        cp == 0x0416 || cp == 0x0436 || cp == 0x041C || cp == 0x043C ||
        cp == 0x0424 || cp == 0x0444 || cp == 0x0428 || cp == 0x0448 ||
        cp == 0x0429 || cp == 0x0449 || cp == 0x042B || cp == 0x044B ||
        cp == 0x042E || cp == 0x044E ||
        cp == 0x03A9 || cp == 0x03C9 || cp == 0x03CE || cp == 0x03A8 || cp == 0x03C8) {
        return 0.82f;
    }
    if (isArabicCp(cp)) return 0.40f;
    if ((cp >= 0x093B && cp <= 0x0940) || (cp >= 0x0949 && cp <= 0x094C) || cp == 0x094E || cp == 0x094F ||
        (cp >= 0x09BE && cp <= 0x09C0) || (cp >= 0x09C7 && cp <= 0x09CC) || cp == 0x09D7 ||
        (cp >= 0x0A3E && cp <= 0x0A40) || (cp >= 0x0ABE && cp <= 0x0AC0) || (cp >= 0x0AC9 && cp <= 0x0ACC)) {
        return 0.24f; // Indic spacing vowel signs
    }
    if (cp >= 0x0900 && cp <= 0x0A7F) return 0.48f; // Connected top-bar Brahmic
    if (isUnspacedBrahmicCp(cp)) return 0.44f;
    if (isUnicodeUpperCp(cp)) return 0.66f;
    return 0.56f;
}

inline bool isLatinLanguageCode(const std::string& low) {
    return low.rfind("en", 0) == 0 || low.rfind("tr", 0) == 0 || low.rfind("de", 0) == 0 ||
           low.rfind("fr", 0) == 0 || low.rfind("es", 0) == 0 || low.rfind("pt", 0) == 0 ||
           low.rfind("it", 0) == 0 || low.rfind("nl", 0) == 0 || low.rfind("pl", 0) == 0 ||
           low.rfind("sv", 0) == 0 || low.rfind("vi", 0) == 0 || low.rfind("id", 0) == 0;
}

inline bool isCjkLanguageCode(const std::string& low) {
    return low.rfind("zh", 0) == 0 || low.rfind("ja", 0) == 0 || low.rfind("ko", 0) == 0;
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
    return platform::getExeDirUtf8();
}

// Resolves relative config/asset paths against user data dir (and falls back to bundled resource dir on macOS).
std::string resolvePathUtf8(const std::string& pathUtf8);
std::wstring resolvePathW(const std::string& pathUtf8);

// Convert UTF-8 byte offset/length to UTF-16 code unit offset/length (for DirectWrite / NSString / CoreText).
inline void utf8SpanToUtf16Span(const std::string& utf8, size_t byteStart, size_t byteLen,
                                uint32_t& outStart16, uint32_t& outLen16) {
    if (byteStart > utf8.size()) byteStart = utf8.size();
    if (byteStart + byteLen > utf8.size()) byteLen = utf8.size() - byteStart;

    uint32_t s16 = 0;
    size_t pos = 0;
    while (pos < byteStart) {
        uint32_t cp = decodeUtf8Codepoint(utf8, pos);
        s16 += (cp > 0xFFFF) ? 2u : 1u;
    }
    uint32_t l16 = 0;
    const size_t end = byteStart + byteLen;
    while (pos < end) {
        uint32_t cp = decodeUtf8Codepoint(utf8, pos);
        l16 += (cp > 0xFFFF) ? 2u : 1u;
    }
    outStart16 = s16;
    outLen16 = l16;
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
