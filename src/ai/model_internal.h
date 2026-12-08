#pragma once

#include "common/utf8.h"

#include <windows.h>
#include <string>

namespace hoverdict::model_detail {

inline bool dirExistsW(const std::wstring& path) {
    if (path.empty()) return false;
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

inline std::string normalizePathForCompare(const std::string& p) {
    std::string out = toLowerAscii(trimAscii(p));
    for (char& c : out) if (c == '\\') c = '/';
    return out;
}

inline std::string extractFileName(const std::string& path) {
    size_t pos = path.find_last_of("\\/");
    return (pos == std::string::npos) ? path : path.substr(pos + 1);
}

inline std::string stripExtension(const std::string& filename) {
    size_t dot = filename.find_last_of('.');
    return (dot == std::string::npos) ? filename : filename.substr(0, dot);
}

inline std::string stripOwnerAndGguf(const std::string& repoId) {
    size_t slash = repoId.find('/');
    std::string name = (slash == std::string::npos) ? repoId : repoId.substr(slash + 1);
    std::string low = toLowerAscii(name);
    if (low.size() > 5 && low.compare(low.size() - 5, 5, "-gguf") == 0) {
        name.resize(name.size() - 5);
    }
    return name;
}

inline std::string normalizeHfBase(const std::string& hfBaseUrl) {
    std::string b = trimAscii(hfBaseUrl);
    if (b.empty()) b = "https://huggingface.co";
    while (!b.empty() && b.back() == '/') b.pop_back();
    if (b.rfind("http://", 0) != 0 && b.rfind("https://", 0) != 0) b = "https://" + b;
    return b;
}

inline std::string urlEncodeComponent(const std::string& s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ') {
            out += "%20";
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

inline std::string urlEncodePathPreserveSlashes(const std::string& path) {
    std::string out;
    size_t start = 0;
    while (start <= path.size()) {
        size_t slash = path.find('/', start);
        std::string seg = (slash == std::string::npos) ? path.substr(start) : path.substr(start, slash - start);
        if (!out.empty()) out.push_back('/');
        out += urlEncodeComponent(seg);
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return out;
}

inline std::string extractQuantLabel(const std::string& filename) {
    std::string base = stripExtension(extractFileName(filename));
    std::string low = toLowerAscii(base);
    static constexpr const char* kTokens[] = {
        "UD-Q8_K_XL", "UD-Q6_K_XL", "UD-Q5_K_XL", "UD-Q4_K_XL", "UD-Q4_K_M", "UD-Q4_K_S",
        "UD-Q3_K_XL", "UD-Q2_K_XL", "UD-IQ4_XS", "UD-IQ4_NL",
        "Q8_0", "Q6_K_L", "Q6_K", "Q5_K_M", "Q5_K_S", "Q5_0",
        "Q4_K_M", "Q4_K_S", "Q4_K_L", "Q4_0", "Q3_K_L", "Q3_K_M", "Q3_K_S",
        "Q2_K", "IQ4_XS", "IQ4_NL", "IQ3_XXS", "IQ3_M", "IQ2_XXS", "IQ2_XS", "IQ2_M", "IQ2",
        "BF16", "F16", "F32"
    };
    for (const char* tok : kTokens) {
        if (low.find(toLowerAscii(tok)) != std::string::npos) return tok;
    }
    size_t dash = base.find_last_of('-');
    return (dash != std::string::npos && dash + 1 < base.size()) ? base.substr(dash + 1) : base;
}

inline std::string prettifyRepoDisplayName(const std::string& repoId, const std::string& quantLabel) {
    std::string name = stripOwnerAndGguf(repoId);
    if (!quantLabel.empty() && toLowerAscii(name).find(toLowerAscii(quantLabel)) == std::string::npos) {
        name += " (" + quantLabel + ")";
    }
    return name;
}

} // namespace hoverdict::model_detail
