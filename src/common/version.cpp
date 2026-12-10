#include "common/version.h"
#include "common/embedded_changelog.h"
#include "common/fs_utils.h"
#include "common/utf8.h"
#include "common/version_info.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <fstream>
#include <vector>

namespace hoverdict {

namespace {

bool parseNonNegInt(const std::string& s, int& out) {
    if (s.empty()) return false;
    uint64_t val = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        val = val * 10 + static_cast<uint64_t>(c - '0');
        if (val > 999999999ULL) return false;
    }
    out = static_cast<int>(val);
    return true;
}

std::vector<std::string> splitChar(const std::string& s, char sep) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (start <= s.size()) {
        size_t pos = s.find(sep, start);
        if (pos == std::string::npos) {
            parts.push_back(s.substr(start));
            break;
        }
        parts.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return parts;
}

// Pure C++ FIPS 180-4 SHA-256 implementation (zero external dependencies).
class Sha256 {
public:
    void update(const uint8_t* data, size_t len) {
        for (size_t i = 0; i < len; ++i) {
            buf_[bufLen_++] = data[i];
            if (bufLen_ == 64) {
                compress(buf_);
                totalBits_ += 512;
                bufLen_ = 0;
            }
        }
    }

    std::string finalHex() {
        totalBits_ += static_cast<uint64_t>(bufLen_) * 8ULL;
        buf_[bufLen_++] = 0x80;
        if (bufLen_ > 56) {
            while (bufLen_ < 64) buf_[bufLen_++] = 0;
            compress(buf_);
            bufLen_ = 0;
        }
        while (bufLen_ < 56) buf_[bufLen_++] = 0;
        for (int i = 7; i >= 0; --i) {
            buf_[bufLen_++] = static_cast<uint8_t>((totalBits_ >> (i * 8)) & 0xFFu);
        }
        compress(buf_);

        static constexpr char kHex[] = "0123456789abcdef";
        std::string out;
        out.reserve(64);
        for (uint32_t h : state_) {
            for (int shift = 28; shift >= 0; shift -= 4) {
                out.push_back(kHex[(h >> shift) & 0xFu]);
            }
        }
        return out;
    }

private:
    static inline uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

    void compress(const uint8_t block[64]) {
        static constexpr uint32_t kK[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
        };

        uint32_t w[64]{};
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
        uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t temp1 = h + S1 + ch + kK[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t temp2 = S0 + maj;

            h = g; g = f; f = e; e = d + temp1;
            d = c; c = b; b = a; a = temp1 + temp2;
        }

        state_[0] += a; state_[1] += b; state_[2] += c; state_[3] += d;
        state_[4] += e; state_[5] += f; state_[6] += g; state_[7] += h;
    }

    std::array<uint32_t, 8> state_ = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    uint8_t buf_[64]{};
    size_t bufLen_ = 0;
    uint64_t totalBits_ = 0;
};

} // namespace

SemVer SemVer::parse(const std::string& raw) {
    SemVer v;
    std::string s = trimAscii(raw);
    if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) s.erase(s.begin());
    size_t plusPos = s.find('+');
    if (plusPos != std::string::npos) s.resize(plusPos); // ignore build metadata per SemVer 2.0
    size_t dashPos = s.find('-');
    std::string core = s;
    if (dashPos != std::string::npos) {
        core = s.substr(0, dashPos);
        v.prerelease = s.substr(dashPos + 1);
        if (v.prerelease.empty()) return SemVer{};
    }

    auto parts = splitChar(core, '.');
    if (parts.size() < 2 || parts.size() > 3) return SemVer{};
    if (!parseNonNegInt(parts[0], v.major)) return SemVer{};
    if (!parseNonNegInt(parts[1], v.minor)) return SemVer{};
    if (parts.size() == 3) {
        if (!parseNonNegInt(parts[2], v.patch)) return SemVer{};
    }
    v.valid = true;
    return v;
}

std::string SemVer::toString() const {
    if (!valid) return {};
    std::string out = std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
    if (!prerelease.empty()) out += "-" + prerelease;
    return out;
}

bool SemVer::operator==(const SemVer& o) const {
    return valid == o.valid && major == o.major && minor == o.minor &&
           patch == o.patch && prerelease == o.prerelease;
}

bool SemVer::operator<(const SemVer& o) const {
    if (major != o.major) return major < o.major;
    if (minor != o.minor) return minor < o.minor;
    if (patch != o.patch) return patch < o.patch;
    if (prerelease == o.prerelease) return false;
    if (prerelease.empty()) return false;   // stable > prerelease
    if (o.prerelease.empty()) return true;  // prerelease < stable

    auto a = splitChar(prerelease, '.');
    auto b = splitChar(o.prerelease, '.');
    size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; ++i) {
        if (a[i] == b[i]) continue;
        int na = 0, nb = 0;
        bool aNum = parseNonNegInt(a[i], na);
        bool bNum = parseNonNegInt(b[i], nb);
        if (aNum && bNum) return na < nb;
        if (aNum != bNum) return aNum; // numeric identifiers < non-numeric
        return a[i] < b[i];
    }
    return a.size() < b.size();
}

const AppVersionInfo& appVersionInfo() {
    static const AppVersionInfo kInfo{
        HOVERDICT_VERSION_STR,
        HOVERDICT_GIT_COMMIT,
        HOVERDICT_PLATFORM_ID,
        HOVERDICT_GITHUB_REPO,
        HOVERDICT_UPDATE_MANIFEST_URL,
        HOVERDICT_RELEASES_PAGE_URL
    };
    return kInfo;
}

std::string embeddedReleasesJson() {
    return std::string(reinterpret_cast<const char*>(kEmbeddedReleasesJsonBytes),
                       kEmbeddedReleasesJsonSize);
}

std::string platformDisplayName(const std::string& platformId) {
    if (platformId == "win-x64") return "Windows x64";
    if (platformId == "win-arm64") return "Windows ARM64";
    if (platformId == "macos-arm64") return "macOS Apple Silicon";
    if (platformId == "macos-x64") return "macOS Intel";
    return platformId;
}

std::string sha256Hex(const uint8_t* data, size_t len) {
    Sha256 ctx;
    if (data && len > 0) ctx.update(data, len);
    return ctx.finalHex();
}

std::string sha256Hex(const std::string& data) {
    return sha256Hex(reinterpret_cast<const uint8_t*>(data.data()), data.size());
}

bool sha256FileUtf8(const std::string& filePathUtf8, std::string& outHex) {
    outHex.clear();
    std::ifstream f(fsPathFromUtf8(filePathUtf8), std::ios::binary);
    if (!f.is_open()) return false;
    Sha256 ctx;
    uint8_t buf[65536];
    while (f.good()) {
        f.read(reinterpret_cast<char*>(buf), sizeof(buf));
        std::streamsize n = f.gcount();
        if (n > 0) ctx.update(buf, static_cast<size_t>(n));
    }
    if (f.bad()) return false;
    outHex = ctx.finalHex();
    return true;
}

} // namespace hoverdict
