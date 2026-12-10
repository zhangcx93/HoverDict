#pragma once

#include <cstdint>
#include <string>

namespace hoverdict {

struct SemVer {
    int major = 0;
    int minor = 0;
    int patch = 0;
    std::string prerelease; // empty for stable releases (e.g. "beta.1" for prerelease)
    bool valid = false;

    static SemVer parse(const std::string& raw);
    std::string toString() const;

    bool operator==(const SemVer& o) const;
    bool operator!=(const SemVer& o) const { return !(*this == o); }
    bool operator<(const SemVer& o) const;
    bool operator>(const SemVer& o) const { return o < *this; }
    bool operator<=(const SemVer& o) const { return !(o < *this); }
    bool operator>=(const SemVer& o) const { return !(*this < o); }
};

struct AppVersionInfo {
    std::string version;         // e.g. "1.0.0"
    std::string gitCommit;       // e.g. "538b387" or "unknown"
    std::string platformId;      // "win-x64", "macos-arm64", "macos-x64"
    std::string githubRepo;      // "zhangcx93/HoverDict"
    std::string manifestUrl;     // https://github.com/<repo>/releases/latest/download/update-manifest.json
    std::string releasesPageUrl; // https://github.com/<repo>/releases/latest
};

const AppVersionInfo& appVersionInfo();
std::string embeddedReleasesJson();
std::string platformDisplayName(const std::string& platformId);

// Pure C++ SHA-256 (lowercase 64-char hex digest) for verifying update packages.
std::string sha256Hex(const uint8_t* data, size_t len);
std::string sha256Hex(const std::string& data);
bool sha256FileUtf8(const std::string& filePathUtf8, std::string& outHex);

} // namespace hoverdict
