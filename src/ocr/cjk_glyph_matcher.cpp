#include "ocr/cjk_glyph_matcher.h"
#include "common/fs_utils.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/glyph_rasterizer.h"
#include "platform/platform.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <thread>

namespace hoverdict {

namespace {

constexpr char kCacheMagic[8] = { 'H', 'D', 'C', 'J', 'K', 'D', 'E', 'F' };
constexpr uint32_t kDefFeatureVersion = 3;
constexpr uint32_t kCacheFormatVersion = 2; // v2 places 4-byte invNorms before 1-byte validMask/descriptors
constexpr int kGlyphCanvas = 52;
constexpr float kQuantScale = 420.0f;

// Minimax 5th-order polynomial unsigned atan2 in [0, pi), accurate to < 2e-5 rad (zero libm atan2 overhead).
inline float fastUnsignedAnglePi(float gy, float gx) {
    const float ax = std::fabs(gx);
    const float ay = std::fabs(gy);
    const float mx = std::max(ax, ay);
    const float mn = std::min(ax, ay);
    const float r = mn / mx;
    const float r2 = r * r;
    float a = r * (0.9998660f + r2 * (-0.3302995f + r2 * (0.1801410f + r2 * (-0.0851330f + 0.0208351f * r2))));
    if (ay > ax) a = 1.57079633f - a;
    return ((gx >= 0.0f) == (gy >= 0.0f)) ? a : (3.14159265f - a);
}

struct CacheHeader {
    char magic[8];
    uint32_t version;
    uint32_t fontCount;
    uint32_t dim;
    uint32_t charCount;
    uint64_t poolHash;
};
static_assert(sizeof(CacheHeader) == 32, "CacheHeader must remain 32-byte aligned");

uint64_t computePoolHash(const std::vector<uint32_t>& cps) {
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&](uint64_t v) {
        h ^= v;
        h *= 1099511628211ULL;
    };
    mix(kDefFeatureVersion);
    mix(CjkGlyphMatcher::kDim);
    mix(cps.size());
    for (uint32_t cp : cps) mix(cp);
    return h;
}

std::string cpToUtf8(uint32_t cp) {
    std::string out;
    encodeUtf8Codepoint(cp, out);
    return out;
}

void computeDefFrom32x32(const float* rawImg, float* outFeat) {
    constexpr int G = CjkGlyphMatcher::kGridSize;
    constexpr int B = CjkGlyphMatcher::kBins;
    constexpr int C = CjkGlyphMatcher::kChannels;
    constexpr int DIM = CjkGlyphMatcher::kDim;
    std::memset(outFeat, 0, sizeof(float) * DIM);

    // Light separable [1, 2, 1]/4 binomial pre-smoothing eliminates sub-pixel ClearType/scale aliasing.
    float tmpH[G * G]{};
    float img32[G * G]{};
    for (int y = 0; y < G; ++y) {
        const float* src = rawImg + y * G;
        float* dst = tmpH + y * G;
        dst[0] = 0.75f * src[0] + 0.25f * src[1];
        for (int x = 1; x < G - 1; ++x) dst[x] = 0.25f * (src[x - 1] + src[x + 1]) + 0.5f * src[x];
        dst[G - 1] = 0.25f * src[G - 2] + 0.75f * src[G - 1];
    }
    for (int y = 1; y < G - 1; ++y) {
        const float* r0 = tmpH + (y - 1) * G, *r1 = tmpH + y * G, *r2 = tmpH + (y + 1) * G;
        float* dst = img32 + y * G;
        for (int x = 0; x < G; ++x) dst[x] = 0.25f * (r0[x] + r2[x]) + 0.5f * r1[x];
    }

    for (int y = 1; y < G - 1; ++y) {
        const float by = (y + 0.5f) * B / static_cast<float>(G) - 0.5f;
        const int by0 = static_cast<int>(std::floor(by));
        const float fy = by - by0;
        for (int x = 1; x < G - 1; ++x) {
            const float bx = (x + 0.5f) * B / static_cast<float>(G) - 0.5f;
            const int bx0 = static_cast<int>(std::floor(bx));
            const float fx = bx - bx0;

            const float tl = img32[(y - 1) * G + (x - 1)];
            const float tc = img32[(y - 1) * G + x];
            const float tr = img32[(y - 1) * G + (x + 1)];
            const float ml = img32[y * G + (x - 1)];
            const float mc = img32[y * G + x];
            const float mr = img32[y * G + (x + 1)];
            const float bl = img32[(y + 1) * G + (x - 1)];
            const float bc = img32[(y + 1) * G + x];
            const float br = img32[(y + 1) * G + (x + 1)];

            const float gx = (tr + 2.0f * mr + br) - (tl + 2.0f * ml + bl);
            const float gy = (bl + 2.0f * bc + br) - (tl + 2.0f * tc + tr);
            const float mag = std::sqrt(gx * gx + gy * gy);

            float o[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            if (mag > 1e-4f) {
                const float ang = fastUnsignedAnglePi(gy, gx);
                const float binF = ang * (4.0f / 3.14159265f);
                const float fl = std::floor(binF);
                const int b0 = static_cast<int>(fl) & 3;
                const int b1 = (b0 + 1) & 3;
                const float frac = binF - fl;
                o[b0] += mag * (1.0f - frac);
                o[b1] += mag * frac;
            }

            for (int dy = 0; dy <= 1; ++dy) {
                const int iy = by0 + dy;
                if (iy < 0 || iy >= B) continue;
                const float wy = (dy == 0) ? (1.0f - fy) : fy;
                for (int dx = 0; dx <= 1; ++dx) {
                    const int ix = bx0 + dx;
                    if (ix < 0 || ix >= B) continue;
                    const float wx = (dx == 0) ? (1.0f - fx) : fx;
                    const float wt = wx * wy;
                    float* dst = outFeat + (iy * B + ix) * C;
                    dst[0] += o[0] * wt;
                    dst[1] += o[1] * wt;
                    dst[2] += o[2] * wt;
                    dst[3] += o[3] * wt;
                    dst[4] += mc * wt * 1.1f;
                }
            }
        }
    }

    // Power-law Hellinger compression + per-channel-group centering + L2 unit normalization
    for (int i = 0; i < DIM; ++i) {
        outFeat[i] = std::sqrt(std::max(0.0f, outFeat[i]));
    }
    double meanG = 0.0, meanI = 0.0;
    for (int c = 0; c < B * B; ++c) {
        meanG += outFeat[c * C + 0] + outFeat[c * C + 1] + outFeat[c * C + 2] + outFeat[c * C + 3];
        meanI += outFeat[c * C + 4];
    }
    meanG /= static_cast<double>(B * B * 4);
    meanI /= static_cast<double>(B * B);

    double norm2 = 0.0;
    for (int c = 0; c < B * B; ++c) {
        for (int k = 0; k < 4; ++k) {
            outFeat[c * C + k] -= static_cast<float>(meanG);
            norm2 += static_cast<double>(outFeat[c * C + k]) * outFeat[c * C + k];
        }
        outFeat[c * C + 4] = (outFeat[c * C + 4] - static_cast<float>(meanI)) * 1.25f;
        norm2 += static_cast<double>(outFeat[c * C + 4]) * outFeat[c * C + 4];
    }
    const float inv = (norm2 > 1e-9) ? static_cast<float>(1.0 / std::sqrt(norm2)) : 0.0f;
    for (int i = 0; i < DIM; ++i) outFeat[i] *= inv;
}

int quantizeDefVec(const float* feat, int8_t* outQ) {
    int norm2 = 0;
    for (int i = 0; i < CjkGlyphMatcher::kDim; ++i) {
        int v = static_cast<int>(std::lround(feat[i] * kQuantScale));
        v = std::clamp(v, -127, 127);
        outQ[i] = static_cast<int8_t>(v);
        norm2 += v * v;
    }
    return norm2;
}

void resampleBoxTo32x32(const float* mask, int w, int h,
                         int bx0, int by0, int bx1, int by1,
                         float* out32) {
    constexpr int G = CjkGlyphMatcher::kGridSize;
    std::memset(out32, 0, sizeof(float) * G * G);

    const int gw = bx1 - bx0 + 1;
    const int gh = by1 - by0 + 1;
    const float maxSide = static_cast<float>(std::max(gw, gh));
    const float sideX = gw * 0.72f + maxSide * 0.28f;
    const float sideY = gh * 0.72f + maxSide * 0.28f;
    const float offX = bx0 - (sideX - gw) * 0.5f;
    const float offY = by0 - (sideY - gh) * 0.5f;

    float maxV = 1e-6f;
    for (int gy = 2; gy < G - 2; ++gy) {
        const float sy = offY + (gy - 2 + 0.5f) * sideY / static_cast<float>(G - 4) - 0.5f;
        const int yA = static_cast<int>(std::floor(sy));
        const float fy = sy - yA;
        for (int gx = 2; gx < G - 2; ++gx) {
            const float sx = offX + (gx - 2 + 0.5f) * sideX / static_cast<float>(G - 4) - 0.5f;
            const int xA = static_cast<int>(std::floor(sx));
            const float fx = sx - xA;
            float val = 0.0f;
            for (int dy = 0; dy <= 1; ++dy) {
                const int yy = yA + dy;
                if (yy < by0 || yy > by1) continue;
                const float wy = (dy == 0) ? (1.0f - fy) : fy;
                for (int dx = 0; dx <= 1; ++dx) {
                    const int xx = xA + dx;
                    if (xx < bx0 || xx > bx1) continue;
                    const float wx = (dx == 0) ? (1.0f - fx) : fx;
                    val += wx * wy * mask[yy * w + xx];
                }
            }
            out32[gy * G + gx] = val;
            if (val > maxV) maxV = val;
        }
    }
    const float invMax = 1.0f / maxV;
    for (int i = 0; i < G * G; ++i) out32[i] *= invMax;
}

inline int dotInt8(const int8_t* a, const int8_t* b) {
    int sum = 0;
    for (int i = 0; i < CjkGlyphMatcher::kDim; ++i) sum += static_cast<int>(a[i]) * static_cast<int>(b[i]);
    return sum;
}

void extractOutlinedFillMask(const CapturedImage& img, int x0, int y0, int w, int h,
                             int c0x, int c1x, int c0y, int c1y,
                             int bgR, int bgG, int bgB, int bgLum, int bgSat,
                             const std::vector<int>& lum, const std::vector<int>& sat,
                             const std::vector<float>& distBg, std::vector<float>& mask) {
    const size_t wh = static_cast<size_t>(w) * h;
    double oSumR = 0.0, oSumG = 0.0, oSumB = 0.0;
    int oN = 0;
    float bestFillDist = 28.0f;
    for (int y = c0y; y < c1y; ++y) {
        const uint8_t* row = img.bgra.data() + (static_cast<size_t>(y0 + y) * img.width + x0) * 4;
        for (int x = c0x; x < c1x; ++x) {
            const size_t p = static_cast<size_t>(y) * w + x;
            if (lum[p] < 48) { oSumB += row[x * 4 + 0]; oSumG += row[x * 4 + 1]; oSumR += row[x * 4 + 2]; ++oN; }
            if (lum[p] > 78 && (sat[p] > bgSat + 32 || lum[p] > bgLum + 20) && distBg[p] > bestFillDist) bestFillDist = distBg[p];
        }
    }
    const float oR = (oN > 0) ? static_cast<float>(oSumR / oN) : 16.0f;
    const float oG = (oN > 0) ? static_cast<float>(oSumG / oN) : 16.0f;
    const float oB = (oN > 0) ? static_cast<float>(oSumB / oN) : 16.0f;

    double fSumR = 0.0, fSumG = 0.0, fSumB = 0.0;
    int fN = 0;
    const float coreMin = std::max(28.0f, bestFillDist * 0.72f);
    for (int y = c0y; y < c1y; ++y) {
        const uint8_t* row = img.bgra.data() + (static_cast<size_t>(y0 + y) * img.width + x0) * 4;
        for (int x = c0x; x < c1x; ++x) {
            const size_t p = static_cast<size_t>(y) * w + x;
            if (lum[p] > 85 && (sat[p] > bgSat + 30 || lum[p] > bgLum + 18) && distBg[p] >= coreMin) {
                fSumB += row[x * 4 + 0]; fSumG += row[x * 4 + 1]; fSumR += row[x * 4 + 2]; ++fN;
            }
        }
    }
    const float fR = (fN > 0) ? static_cast<float>(fSumR / fN) : 245.0f;
    const float fG = (fN > 0) ? static_cast<float>(fSumG / fN) : 245.0f;
    const float fB = (fN > 0) ? static_cast<float>(fSumB / fN) : 245.0f;

    std::vector<uint8_t> exterior(wh, 0), confFill(wh, 0);
    std::vector<int> bfs;
    bfs.reserve(wh / 2);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t p = static_cast<size_t>(y) * w + x;
            if (lum[p] > 78 && (sat[p] > bgSat + 30 || lum[p] > bgLum + 18) && distBg[p] > 26.0f) confFill[p] = 1;
            if ((x < 2 || x >= w - 2 || y < 2 || y >= h - 2) && lum[p] >= 56 && distBg[p] < 38.0f) {
                exterior[p] = 1; bfs.push_back(static_cast<int>(p));
            }
        }
    }
    for (size_t qi = 0; qi < bfs.size(); ++qi) {
        const int idx = bfs[qi], py = idx / w, px = idx - py * w;
        const int nb[4][2] = { { px - 1, py }, { px + 1, py }, { px, py - 1 }, { px, py + 1 } };
        for (const auto& d : nb) {
            if (d[0] < 0 || d[0] >= w || d[1] < 0 || d[1] >= h) continue;
            const size_t q = static_cast<size_t>(d[1]) * w + d[0];
            if (!exterior[q] && lum[q] >= 56 && distBg[q] < 40.0f && !confFill[q]) {
                exterior[q] = 1; bfs.push_back(static_cast<int>(q));
            }
        }
    }

    const float vfR = fR - oR, vfG = fG - oG, vfB = fB - oB;
    const float vfLen2 = std::max(1.0f, vfR * vfR + vfG * vfG + vfB * vfB);
    const float vbR = static_cast<float>(bgR) - oR, vbG = static_cast<float>(bgG) - oG, vbB = static_cast<float>(bgB) - oB;
    const float vbLen2 = std::max(1.0f, vbR * vbR + vbG * vbG + vbB * vbB);

    for (int y = 0; y < h; ++y) {
        const uint8_t* row = img.bgra.data() + (static_cast<size_t>(y0 + y) * img.width + x0) * 4;
        for (int x = 0; x < w; ++x) {
            const size_t p = static_cast<size_t>(y) * w + x;
            if (exterior[p]) continue;
            const float pr = static_cast<float>(row[x * 4 + 2]) - oR;
            const float pg = static_cast<float>(row[x * 4 + 1]) - oG;
            const float pb = static_cast<float>(row[x * 4 + 0]) - oB;
            const float alpha = std::clamp((pr * vfR + pg * vfG + pb * vfB) / vfLen2, 0.0f, 1.0f);
            if (alpha <= 0.12f) continue;

            const float efR = pr - alpha * vfR, efG = pg - alpha * vfG, efB = pb - alpha * vfB;
            const float beta = std::clamp((pr * vbR + pg * vbG + pb * vbB) / vbLen2, 0.0f, 1.0f);
            const float ebR = pr - beta * vbR, ebG = pg - beta * vbG, ebB = pb - beta * vbB;
            if (distBg[p] < 30.0f && (ebR * ebR + ebG * ebG + ebB * ebB) + 64.0f < (efR * efR + efG * efG + efB * efB)) continue;

            if (!confFill[p] && distBg[p] < 24.0f) {
                bool nearFill = false;
                for (int dy = -1; dy <= 1 && !nearFill; ++dy) {
                    const int ny = y + dy;
                    if (ny < 0 || ny >= h) continue;
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int nx = x + dx;
                        if (nx >= 0 && nx < w && confFill[static_cast<size_t>(ny) * w + nx]) { nearFill = true; break; }
                    }
                }
                if (!nearFill) continue;
            }
            mask[p] = std::clamp((alpha - 0.12f) * (1.0f / 0.80f), 0.0f, 1.0f);
        }
    }
}

} // namespace

CjkGlyphMatcher::~CjkGlyphMatcher() { stop(); }
void CjkGlyphMatcher::stop() { stopFlag_.store(true, std::memory_order_release); }

size_t CjkGlyphMatcher::indexedCharCount() const {
    std::lock_guard<std::mutex> lock(dataMu_);
    return index_ ? index_->charCount : 0;
}

std::wstring CjkGlyphMatcher::defaultCachePath() {
    std::string dir = platform::getAppCacheDirUtf8();
    if (dir.empty()) return {};
    return pathToWide((fsPathFromUtf8(dir) / "cjk_glyph_def_v1.bin").make_preferred());
}

std::vector<uint32_t> CjkGlyphMatcher::collectCodepoints(const std::function<bool(const std::string&)>& isKnownChar) {
    std::vector<uint32_t> cps;
    cps.reserve(12000);
    if (isKnownChar) {
        std::string u8;
        u8.reserve(4);
        for (uint32_t cp = 0x4E00; cp <= 0x9FFF; ++cp) {
            u8.clear();
            encodeUtf8Codepoint(cp, u8);
            if (isKnownChar(u8)) cps.push_back(cp);
        }
    }
    // If no CJK offline dictionary is loaded (fewer than 1000 single CJK entries), fall back to full
    // BMP CJK Unified Ideographs block (render pass automatically skips font-unsupported glyphs).
    if (cps.size() < 1000) {
        cps.clear();
        cps.reserve(0x9FFF - 0x4E00 + 1);
        for (uint32_t cp = 0x4E00; cp <= 0x9FFF; ++cp) cps.push_back(cp);
    }
    return cps;
}

bool CjkGlyphMatcher::loadCacheLocked(const std::wstring& cachePath, uint64_t expectedHash, IndexData& out) const {
    if (cachePath.empty()) return false;
    const std::string pathUtf8 = pathToUtf8(fsPathFromWide(cachePath));
    if (pathUtf8.empty() || !out.mappedFile.open(pathUtf8)) return false;

    const uint8_t* base = out.mappedFile.data();
    const uint64_t fileBytes = out.mappedFile.size();
    if (!base || fileBytes < sizeof(CacheHeader) || (reinterpret_cast<uintptr_t>(base) & 3u) != 0) {
        out.mappedFile.close();
        return false;
    }

    CacheHeader hdr{};
    std::memcpy(&hdr, base, sizeof(hdr));
    const bool hdrOk = std::memcmp(hdr.magic, kCacheMagic, sizeof(kCacheMagic)) == 0 &&
                       hdr.version == kCacheFormatVersion &&
                       hdr.fontCount == IndexData::kFontCount &&
                       hdr.dim == kDim &&
                       hdr.poolHash == expectedHash &&
                       hdr.charCount > 0 && hdr.charCount <= 30000;
    if (!hdrOk) { out.mappedFile.close(); return false; }

    const size_t n = hdr.charCount;
    const size_t slots = n * IndexData::kFontCount;
    const size_t cpBytes = n * sizeof(uint32_t);
    const size_t normBytes = slots * sizeof(float);
    const size_t maskBytes = slots * sizeof(uint8_t);
    const size_t descBytes = slots * static_cast<size_t>(kDim) * sizeof(int8_t);
    if (fileBytes != static_cast<uint64_t>(sizeof(CacheHeader)) + cpBytes + normBytes + maskBytes + descBytes) {
        out.mappedFile.close();
        return false;
    }

    size_t off = sizeof(CacheHeader);
    out.codepointsPtr = reinterpret_cast<const uint32_t*>(base + off); off += cpBytes;
    out.invNormsPtr = reinterpret_cast<const float*>(base + off);      off += normBytes;
    out.validMaskPtr = base + off;                                     off += maskBytes;
    out.descriptorsPtr = reinterpret_cast<const int8_t*>(base + off);
    out.poolHash = hdr.poolHash;
    out.charCount = n;
    return true;
}

void CjkGlyphMatcher::saveCache(const std::wstring& cachePath, const IndexData& data) const {
    if (cachePath.empty() || data.charCount == 0 || !data.codepointsPtr ||
        !data.invNormsPtr || !data.validMaskPtr || !data.descriptorsPtr) return;
    hoverdict::ensureParentDirExists(fsPathFromWide(cachePath));

    std::wstring tmpPath = cachePath + L".tmp";
    bool ok = false;
    {
        std::ofstream f(fsPathFromWide(tmpPath), std::ios::binary | std::ios::trunc);
        if (!f.is_open()) return;

        CacheHeader hdr{};
        std::memcpy(hdr.magic, kCacheMagic, sizeof(kCacheMagic));
        hdr.version = kCacheFormatVersion;
        hdr.fontCount = IndexData::kFontCount;
        hdr.dim = kDim;
        hdr.charCount = static_cast<uint32_t>(data.charCount);
        hdr.poolHash = data.poolHash;

        const size_t n = data.charCount;
        const size_t slots = n * IndexData::kFontCount;
        f.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
        f.write(reinterpret_cast<const char*>(data.codepointsPtr), static_cast<std::streamsize>(n * sizeof(uint32_t)));
        f.write(reinterpret_cast<const char*>(data.invNormsPtr), static_cast<std::streamsize>(slots * sizeof(float)));
        f.write(reinterpret_cast<const char*>(data.validMaskPtr), static_cast<std::streamsize>(slots * sizeof(uint8_t)));
        f.write(reinterpret_cast<const char*>(data.descriptorsPtr), static_cast<std::streamsize>(slots * kDim * sizeof(int8_t)));
        f.flush();
        ok = f.good();
    }
    if (ok) {
        if (!atomicReplaceFileW(tmpPath, cachePath)) {
            removeFileIfExistsW(tmpPath);
        }
    } else {
        removeFileIfExistsW(tmpPath);
    }
}

bool CjkGlyphMatcher::buildIndexFromCodepoints(const std::vector<uint32_t>& codepoints,
                                               const std::atomic<bool>& stopFlag,
                                               const std::atomic<bool>* cancelFlag,
                                               IndexData& out) {
    if (codepoints.empty()) return false;

    platform::GlyphRasterizer rasterizer;
    auto fonts = platform::defaultCjkGlyphFonts();
    if (fonts.size() > static_cast<size_t>(IndexData::kFontCount)) fonts.resize(IndexData::kFontCount);
    if (!rasterizer.init(kGlyphCanvas, fonts)) return false;

    const size_t n = codepoints.size();
    const size_t slots = n * IndexData::kFontCount;
    out.poolHash = computePoolHash(codepoints);
    out.ownedCodepoints = codepoints;
    out.ownedValidMask.assign(slots, 0);
    out.ownedInvNorms.assign(slots, 0.0f);
    out.ownedDescriptors.assign(slots * kDim, 0);

    // Rasterize sequentially on 1 thread (avoiding OS GDI/CoreText global font-cache kernel mutex
    // contention), then fan out pure C++ resampling + DEF/HOG feature extraction across workers.
    constexpr size_t kBatch = 512;
    struct GlyphJob { size_t slot = 0; int minX = 0, maxX = 0, minY = 0, maxY = 0; };
    const size_t maskPixels = static_cast<size_t>(kGlyphCanvas) * kGlyphCanvas;
    std::vector<float> batchMasks(kBatch * maskPixels, 0.0f);
    std::vector<GlyphJob> jobs;
    jobs.reserve(kBatch);
    std::vector<float> tmpMask(maskPixels, 0.0f);

    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    const size_t numWorkers = std::min<size_t>(8u, std::max<size_t>(1u, hw / 2u));

    auto flushJobs = [&]() {
        const size_t m = jobs.size();
        if (m == 0) return;
        auto processRange = [&](size_t b, size_t e) {
            float imgGrid[kGridSize * kGridSize];
            float feat[kDim];
            for (size_t k = b; k < e; ++k) {
                const auto& jb = jobs[k];
                resampleBoxTo32x32(batchMasks.data() + k * maskPixels, kGlyphCanvas, kGlyphCanvas,
                                   jb.minX, jb.minY, jb.maxX, jb.maxY, imgGrid);
                computeDefFrom32x32(imgGrid, feat);
                const int norm2 = quantizeDefVec(feat, out.ownedDescriptors.data() + jb.slot * kDim);
                if (norm2 > 0) {
                    out.ownedValidMask[jb.slot] = 1;
                    out.ownedInvNorms[jb.slot] = 1.0f / std::sqrt(static_cast<float>(norm2));
                }
            }
        };
        if (numWorkers <= 1 || m < 64) {
            processRange(0, m);
        } else {
            std::vector<std::thread> workers;
            workers.reserve(numWorkers - 1);
            const size_t chunk = (m + numWorkers - 1) / numWorkers;
            for (size_t t = 1; t < numWorkers; ++t) {
                const size_t b = std::min(m, t * chunk), e = std::min(m, b + chunk);
                if (b < e) workers.emplace_back(processRange, b, e);
            }
            processRange(0, std::min(m, chunk));
            for (auto& th : workers) th.join();
        }
        jobs.clear();
    };

    bool cancelled = false;
    const int fontCount = std::min(IndexData::kFontCount, rasterizer.fontCount());
    for (int f = 0; f < fontCount && !cancelled; ++f) {
        if (!rasterizer.hasFont(f)) continue;
        for (size_t i = 0; i < n; ++i) {
            if ((i & 255u) == 0u &&
                (stopFlag.load(std::memory_order_acquire) ||
                 (cancelFlag && cancelFlag->load(std::memory_order_acquire)))) {
                cancelled = true;
                break;
            }
            int minX = 0, maxX = 0, minY = 0, maxY = 0;
            if (!rasterizer.rasterizeCodepoint(f, codepoints[i], tmpMask, minX, maxX, minY, maxY)) continue;
            const size_t idx = jobs.size();
            std::memcpy(batchMasks.data() + idx * maskPixels, tmpMask.data(), maskPixels * sizeof(float));
            jobs.push_back({ i * IndexData::kFontCount + static_cast<size_t>(f), minX, maxX, minY, maxY });
            if (jobs.size() == kBatch) flushJobs();
        }
    }
    if (!cancelled) {
        flushJobs();
        out.bindOwnedViews();
    }
    return !cancelled;
}

void CjkGlyphMatcher::buildSync(const std::function<bool(const std::string&)>& isKnownChar,
                                const std::wstring& cachePath) {
    stopFlag_.store(false, std::memory_order_release);
    auto cps = collectCodepoints(isKnownChar);
    const uint64_t hash = computePoolHash(cps);

    auto data = std::make_shared<IndexData>();
    if (!loadCacheLocked(cachePath, hash, *data)) {
        if (!buildIndexFromCodepoints(cps, stopFlag_, nullptr, *data)) return;
        {
            std::lock_guard<std::mutex> lock(dataMu_);
            index_ = data; // Releases any prior MappedFile on cachePath before atomicReplaceFileW
        }
        saveCache(cachePath, *data);
        auto mapped = std::make_shared<IndexData>();
        if (loadCacheLocked(cachePath, hash, *mapped)) {
            data = std::move(mapped);
        }
    }
    {
        std::lock_guard<std::mutex> lock(dataMu_);
        index_ = std::move(data);
    }
    ready_.store(true, std::memory_order_release);
}

void CjkGlyphMatcher::warmup(std::vector<uint32_t> codepoints,
                             std::wstring cachePath,
                             const std::atomic<bool>* cancelFlag) {
    if (codepoints.empty()) return;
    auto isCancelled = [&]() {
        return stopFlag_.load(std::memory_order_acquire) ||
               (cancelFlag && cancelFlag->load(std::memory_order_acquire));
    };
    stopFlag_.store(false, std::memory_order_release);
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return;

    const uint64_t hash = computePoolHash(codepoints);
    {
        std::lock_guard<std::mutex> lock(dataMu_);
        if (index_ && index_->poolHash == hash) return; // Already built for this exact pool
    }

    auto t0 = std::chrono::steady_clock::now();
    auto data = std::make_shared<IndexData>();
    const bool fromCache = loadCacheLocked(cachePath, hash, *data);
    if (!fromCache) {
        platform::setCurrentThreadLowPriority();
        if (!buildIndexFromCodepoints(codepoints, stopFlag_, cancelFlag, *data)) return;
        if (isCancelled()) return;
        {
            std::lock_guard<std::mutex> lock(dataMu_);
            index_ = data; // Releases any prior MappedFile on cachePath before atomicReplaceFileW
        }
        saveCache(cachePath, *data);
        auto mapped = std::make_shared<IndexData>();
        if (loadCacheLocked(cachePath, hash, *mapped)) {
            data = std::move(mapped);
        }
    }
    if (isCancelled()) return;
    const bool isMapped = data->mappedFile.isOpen();
    {
        std::lock_guard<std::mutex> lock(dataMu_);
        index_ = std::move(data);
    }
    ready_.store(true, std::memory_order_release);
    const int ms = static_cast<int>(
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    logInfo("CJK pixel-stroke glyph index ready (" + std::to_string(codepoints.size()) +
            " chars, " + (fromCache ? "mmap-cache" : (isMapped ? "built+mmap" : "built")) +
            " in " + std::to_string(ms) + "ms)");
}

CjkGlyphMatch CjkGlyphMatcher::matchAtCursor(const CapturedImage& img,
                                             const RectI* knownCharScreenRect) const {
    CjkGlyphMatch out;
    if (!ready_.load(std::memory_order_acquire) || !img.valid()) return out;

    std::shared_ptr<const IndexData> idx;
    {
        std::lock_guard<std::mutex> lock(dataMu_);
        idx = index_;
    }
    if (!idx || idx->charCount == 0 || !idx->codepointsPtr) return out;

    const float pxScale = std::max(1.0f, img.pixelScale);
    const float dpiScale = std::max(1.0f, static_cast<float>(img.dpi) / 96.0f) * pxScale;
    const int cx = static_cast<int>(std::lround((img.cursorX - img.screenX) * pxScale));
    const int cy = static_cast<int>(std::lround((img.cursorY - img.screenY) * pxScale));

    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    int kl = 0, kt = 0, kr = 0, kb = 0;
    const bool hasKnown = (knownCharScreenRect && !knownCharScreenRect->empty() &&
                           knownCharScreenRect->width() >= 6 && knownCharScreenRect->height() >= 6);
    if (hasKnown) {
        kl = static_cast<int>(std::floor((knownCharScreenRect->left - img.screenX) * pxScale));
        kt = static_cast<int>(std::floor((knownCharScreenRect->top - img.screenY) * pxScale));
        kr = static_cast<int>(std::ceil((knownCharScreenRect->right - img.screenX) * pxScale));
        kb = static_cast<int>(std::ceil((knownCharScreenRect->bottom - img.screenY) * pxScale));
        const int kw = std::max(1, kr - kl);
        const int kh = std::max(1, kb - kt);
        const int pad = std::max(static_cast<int>(std::lround(12.0f * pxScale)), std::max(kw, kh));
        x0 = std::max(0, kl - pad);
        y0 = std::max(0, kt - pad);
        x1 = std::min(img.width, kr + pad);
        y1 = std::min(img.height, kb + pad);
    } else {
        const int halfW = static_cast<int>(std::lround(42.0f * dpiScale));
        const int halfH = static_cast<int>(std::lround(34.0f * dpiScale));
        x0 = std::max(0, cx - halfW);
        y0 = std::max(0, cy - halfH);
        x1 = std::min(img.width, cx + halfW);
        y1 = std::min(img.height, cy + halfH);
    }

    const int w = x1 - x0;
    const int h = y1 - y0;
    const int lcx = std::clamp(cx - x0, 0, std::max(0, w - 1));
    const int lcy = std::clamp(cy - y0, 0, std::max(0, h - 1));
    if (w < 8 || h < 8) return out;

    // Estimate background color robustly from the outer 2px border rim (median per channel)
    std::vector<int> rimR, rimG, rimB;
    rimR.reserve(static_cast<size_t>(w + h) * 4);
    rimG.reserve(static_cast<size_t>(w + h) * 4);
    rimB.reserve(static_cast<size_t>(w + h) * 4);
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = img.bgra.data() + (static_cast<size_t>(y0 + y) * img.width + x0) * 4;
        for (int x = 0; x < w; ++x) {
            if (x < 2 || x >= w - 2 || y < 2 || y >= h - 2) {
                rimB.push_back(row[x * 4 + 0]);
                rimG.push_back(row[x * 4 + 1]);
                rimR.push_back(row[x * 4 + 2]);
            }
        }
    }
    if (rimR.empty()) return out;
    auto medianOf = [](std::vector<int>& v) {
        std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
        return v[v.size() / 2];
    };
    const int bgR = medianOf(rimR);
    const int bgG = medianOf(rimG);
    const int bgB = medianOf(rimB);
    const int bgLum = (bgR * 77 + bgG * 150 + bgB * 29) >> 8;
    const int bgSat = std::max({ bgR, bgG, bgB }) - std::min({ bgR, bgG, bgB });

    const size_t wh = static_cast<size_t>(w) * h;
    std::vector<int> lum(wh), sat(wh);
    std::vector<float> distBg(wh), lumDist(wh);
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = img.bgra.data() + (static_cast<size_t>(y0 + y) * img.width + x0) * 4;
        for (int x = 0; x < w; ++x) {
            const int b = row[x * 4 + 0], g = row[x * 4 + 1], r = row[x * 4 + 2];
            const size_t p = static_cast<size_t>(y) * w + x;
            const int l = (r * 77 + g * 150 + b * 29) >> 8;
            lum[p] = l;
            sat[p] = std::max({ r, g, b }) - std::min({ r, g, b });
            const float dr = static_cast<float>(r - bgR);
            const float dg = static_cast<float>(g - bgG);
            const float db = static_cast<float>(b - bgB);
            distBg[p] = std::sqrt(dr * dr + dg * dg + db * db);
            lumDist[p] = static_cast<float>(std::abs(l - bgLum));
        }
    }

    // Detect stylized dark-outlined video/game text (thick black outline around bright/colored fill)
    int darkCnt = 0, fillCnt = 0, totC = 0;
    const int crX = std::min(static_cast<int>(std::lround(20.0f * dpiScale)), w / 3);
    const int crY = std::min(static_cast<int>(std::lround(20.0f * dpiScale)), h / 3);
    const int c0x = std::max(0, lcx - crX), c1x = std::min(w, lcx + crX);
    const int c0y = std::max(0, lcy - crY), c1y = std::min(h, lcy + crY);
    for (int y = c0y; y < c1y; ++y) {
        for (int x = c0x; x < c1x; ++x) {
            const size_t p = static_cast<size_t>(y) * w + x;
            ++totC;
            if (lum[p] < 48 && bgLum > 75) ++darkCnt;
            if (lum[p] > 78 && (sat[p] > bgSat + 32 || lum[p] > bgLum + 20) && distBg[p] > 28.0f) ++fillCnt;
        }
    }
    const bool isOutlined = (totC > 0 && darkCnt * 100 >= totC * 8 && fillCnt * 100 >= totC * 8);
    out.outlinedText = isOutlined;

    std::vector<float> mask(wh, 0.0f);
    if (isOutlined) {
        extractOutlinedFillMask(img, x0, y0, w, h, c0x, c1x, c0y, c1y,
                                bgR, bgG, bgB, bgLum, bgSat, lum, sat, distBg, mask);
    } else {
        float maxL = 1.0f, maxC = 1.0f;
        for (int y = c0y; y < c1y; ++y) {
            for (int x = c0x; x < c1x; ++x) {
                const size_t p = static_cast<size_t>(y) * w + x;
                if (lumDist[p] > maxL) maxL = lumDist[p];
                if (distBg[p] > maxC) maxC = distBg[p];
            }
        }
        // Prefer luminance contrast when strong so ClearType RGB subpixel fringes on small fonts don't bleed!
        const bool useLum = (maxL >= 40.0f && maxL >= maxC * 0.45f);
        const auto& srcD = useLum ? lumDist : distBg;
        const float maxD = useLum ? maxL : maxC;
        if (maxD < 26.0f) return out;
        const float lo = maxD * 0.14f;
        const float hi = maxD * 0.88f;
        const float invSpan = 1.0f / std::max(1.0f, hi - lo);
        for (size_t i = 0; i < wh; ++i) {
            mask[i] = std::clamp((srcD[i] - lo) * invSpan, 0.0f, 1.0f);
        }
    }

    auto rowPeak = [&](int y, int left, int right) {
        float m = 0.0f;
        const size_t base = static_cast<size_t>(y) * w;
        for (int x = left; x <= right; ++x) m = std::max(m, mask[base + x]);
        return m;
    };
    auto colPeak = [&](int x, int top, int bot) {
        float m = 0.0f;
        for (int y = top; y <= bot; ++y) m = std::max(m, mask[static_cast<size_t>(y) * w + x]);
        return m;
    };
    auto trimInkRows = [&](int& top, int& bot, int left, int right, float minPeak) {
        while (top < bot && rowPeak(top, left, right) <= minPeak) ++top;
        while (bot > top && rowPeak(bot, left, right) <= minPeak) --bot;
    };
    auto trimInkCols = [&](int& left, int& right, int top, int bot, float minPeak) {
        while (left < right && colPeak(left, top, bot) <= minPeak) ++left;
        while (right > left && colPeak(right, top, bot) <= minPeak) --right;
    };

    int bx0 = 0, by0 = 0, bx1 = -1, by1 = -1;
    if (hasKnown) {
        bx0 = std::clamp(kl - x0, 0, w - 1);
        by0 = std::clamp(kt - y0, 0, h - 1);
        bx1 = std::clamp(kr - 1 - x0, bx0, w - 1);
        by1 = std::clamp(kb - 1 - y0, by0, h - 1);
        trimInkCols(bx0, bx1, by0, by1, 0.14f);
        trimInkRows(by0, by1, bx0, bx1, 0.14f);
    } else {
        // Auto-segment the single CJK character at (lcx, lcy) using tight horizontal/vertical projection
        const int tightRx = std::min(w / 2, static_cast<int>(std::lround((isOutlined ? 22.0f : 14.0f) * dpiScale)));
        const int tx0 = std::max(0, lcx - tightRx);
        const int tx1 = std::min(w, lcx + tightRx);
        std::vector<float> rowSum(h, 0.0f);
        for (int y = 0; y < h; ++y) {
            float s = 0.0f;
            for (int x = tx0; x < tx1; ++x) {
                const float v = mask[static_cast<size_t>(y) * w + x];
                if (v > 0.25f) s += v;
            }
            rowSum[y] = s;
        }

        int seedY = lcy;
        float bestR = rowSum[lcy];
        for (int dy = -6; dy <= 6; ++dy) {
            const int yy = lcy + dy;
            if (yy >= 0 && yy < h && rowSum[yy] > bestR) { bestR = rowSum[yy]; seedY = yy; }
        }
        if (bestR < 1.0f) return out;

        int lineTop = seedY, lineBot = seedY;
        const int gAllow = isOutlined ? std::clamp(static_cast<int>(std::lround(3.5f * dpiScale)), 3, 6) : 2;
        const float rThresh = isOutlined ? 1.5f : std::max(0.40f, bestR * 0.08f);
        for (int y = seedY - 1, gap = 0; y >= 0; --y) {
            if (rowSum[y] >= rThresh) { lineTop = y; gap = 0; }
            else if (++gap > gAllow) break;
        }
        for (int y = seedY + 1, gap = 0; y < h; ++y) {
            if (rowSum[y] >= rThresh) { lineBot = y; gap = 0; }
            else if (++gap > gAllow) break;
        }
        const int lineH = lineBot - lineTop + 1;
        if (lineH < 7 || lineH > h - 2) return out;

        std::vector<float> colSum(w, 0.0f);
        for (int x = 0; x < w; ++x) {
            float s = 0.0f;
            for (int y = lineTop; y <= lineBot; ++y) {
                const float v = mask[static_cast<size_t>(y) * w + x];
                if (v > 0.22f) s += v;
            }
            colSum[x] = s;
        }
        float maxCol = 1.0f;
        for (int x = std::max(0, lcx - lineH); x < std::min(w, lcx + lineH); ++x) {
            if (colSum[x] > maxCol) maxCol = colSum[x];
        }

        std::vector<int> cuts;
        cuts.reserve(w);
        cuts.push_back(0);
        for (int x = 1; x < w - 1; ++x) {
            if (colSum[x] <= 0.25f ||
                (colSum[x] <= colSum[x - 1] && colSum[x] <= colSum[x + 1] && colSum[x] <= maxCol * 0.45f)) {
                cuts.push_back(x);
            }
        }
        cuts.push_back(w - 1);

        const int minW = std::max(6, static_cast<int>(std::lround(lineH * 0.65)));
        const int maxW = std::min(w - 2, static_cast<int>(std::lround(lineH * 1.25)));
        int bestL = -1, bestR2 = -1;
        double bestScore = -1e18;

        for (int vl : cuts) {
            if (vl > lcx) break;
            if (lcx - vl > maxW + 4) continue;
            for (int vr : cuts) {
                if (vr < lcx) continue;
                const int spanW = vr - vl;
                if (spanW < minW || spanW > maxW + 6) continue;
                int tL = vl, tR = vr;
                while (tL < tR && colSum[tL] <= 0.25f) ++tL;
                while (tR > tL && colSum[tR] <= 0.25f) --tR;
                const int effW = tR - tL + 1;
                if (effW < std::max(6, static_cast<int>(lineH * 0.55)) || effW > static_cast<int>(lineH * 1.22)) continue;
                if (lcx < tL - 2 || lcx > tR + 2) continue;

                double fgSum = 0.0;
                for (int x = tL; x <= tR; ++x) fgSum += colSum[x];
                const double cutCost = (colSum[vl] + colSum[vr]) / std::max(1.0, static_cast<double>(maxCol));
                int gapL = 0;
                for (int x = tL - 1; x >= 0 && colSum[x] <= maxCol * 0.08f && gapL < 10; --x) ++gapL;
                int gapR = 0;
                for (int x = tR + 1; x < w && colSum[x] <= maxCol * 0.08f && gapR < 10; ++x) ++gapR;

                const double ratio = static_cast<double>(effW) / lineH;
                double aspectPen = std::abs(ratio - 0.96) * 1.6;
                if (ratio < 0.72) aspectPen += (0.72 - ratio) * 5.0;
                if (ratio > 1.12) aspectPen += (ratio - 1.12) * 4.0;
                const double mid = (tL + tR) * 0.5;
                const double distNorm = std::abs(lcx - mid) / std::max(1.0, static_cast<double>(effW));

                const double score = (fgSum / static_cast<double>(lineH * lineH)) * 2.0
                                     + std::min(gapL, 5) * 0.45 + std::min(gapR, 5) * 0.45
                                     - cutCost * 3.5 - aspectPen - distNorm * 0.7;
                if (score > bestScore) {
                    bestScore = score;
                    bestL = tL;
                    bestR2 = tR;
                }
            }
        }
        if (bestL < 0 || bestR2 <= bestL) return out;

        bx0 = bestL; bx1 = bestR2; by0 = lineTop; by1 = lineBot;
        // Recover 1px vertical stem/dot tips inside [bx0..bx1] that fell below multi-char `rThresh`.
        const int maxExpandY = std::max(3, lineH / 4);
        for (int step = 0, gap = 0; step < maxExpandY && by0 > 0; ++step) {
            if (rowPeak(by0 - 1, bx0, bx1) > 0.16f) { --by0; gap = 0; }
            else if (++gap > 1) break;
            else if (by0 > 1 && rowPeak(by0 - 2, bx0, bx1) > 0.22f) { by0 -= 2; ++step; gap = 0; }
            else break;
        }
        for (int step = 0, gap = 0; step < maxExpandY && by1 + 1 < h; ++step) {
            if (rowPeak(by1 + 1, bx0, bx1) > 0.16f) { ++by1; gap = 0; }
            else if (++gap > 1) break;
            else if (by1 + 2 < h && rowPeak(by1 + 2, bx0, bx1) > 0.22f) { by1 += 2; ++step; gap = 0; }
            else break;
        }
        trimInkCols(bx0, bx1, by0, by1, 0.14f);
        trimInkRows(by0, by1, bx0, bx1, 0.14f);
    }

    const int gw = bx1 - bx0 + 1;
    const int gh = by1 - by0 + 1;
    if (gw < 7 || gh < 7) return out;

    // Require ink distributed across at least 3 quadrants so flat UI borders/icons/dashes never match CJK chars
    int quadInk[4] = { 0, 0, 0, 0 };
    const int midX = (bx0 + bx1) / 2;
    const int midY = (by0 + by1) / 2;
    for (int y = by0; y <= by1; ++y) {
        const int qy = (y > midY) ? 2 : 0;
        for (int x = bx0; x <= bx1; ++x) {
            if (mask[static_cast<size_t>(y) * w + x] > 0.35f) {
                ++quadInk[qy + ((x > midX) ? 1 : 0)];
            }
        }
    }
    int activeQuads = 0;
    for (int q : quadInk) if (q >= 2) ++activeQuads;
    if (activeQuads < 3) return out;

    float img32[kGridSize * kGridSize];
    float feat[kDim];
    resampleBoxTo32x32(mask.data(), w, h, bx0, by0, bx1, by1, img32);
    computeDefFrom32x32(img32, feat);

    out.queryVec.resize(kDim);
    out.queryNorm2 = quantizeDefVec(feat, out.queryVec.data());
    if (out.queryNorm2 <= 0) return out;
    const float qInvNorm = 1.0f / std::sqrt(static_cast<float>(out.queryNorm2));

    float best1 = -2.0f, best2 = -2.0f;
    uint32_t cp1 = 0, cp2 = 0;
    const size_t n = idx->charCount;
    const int8_t* qPtr = out.queryVec.data();
    for (size_t i = 0; i < n; ++i) {
        const float charBest = scoreIndexChar(*idx, i, qPtr, qInvNorm, -2.0f);
        if (charBest > best1) {
            best2 = best1; cp2 = cp1;
            best1 = charBest; cp1 = idx->codepointsPtr[i];
        } else if (charBest > best2) {
            best2 = charBest; cp2 = idx->codepointsPtr[i];
        }
    }

    if (cp1 == 0 || best1 <= 0.0f) return out;

    out.valid = true;
    out.topCharUtf8 = cpToUtf8(cp1);
    out.topScore = best1;
    out.secondCharUtf8 = (cp2 != 0) ? cpToUtf8(cp2) : std::string{};
    out.secondScore = (cp2 != 0) ? best2 : 0.0f;
    out.margin = (cp2 != 0) ? (best1 - best2) : best1;
    out.aspectRatio = static_cast<float>(gw) / static_cast<float>(gh);
    out.glyphScreenRect = {
        img.screenX + static_cast<int>(std::floor(static_cast<double>(x0 + bx0) / pxScale)),
        img.screenY + static_cast<int>(std::floor(static_cast<double>(y0 + by0) / pxScale)),
        img.screenX + static_cast<int>(std::ceil(static_cast<double>(x0 + bx1 + 1) / pxScale)),
        img.screenY + static_cast<int>(std::ceil(static_cast<double>(y0 + by1 + 1) / pxScale))
    };
    // When local OCR found no CJK bounding box and the glyph is plain unoutlined UI text,
    // require uniform high geometric similarity + margin across all characters (no per-char list).
    const bool unanchoredPlain = !out.outlinedText && knownCharScreenRect == nullptr;
    const float minScore = unanchoredPlain ? 0.85f : 0.75f;
    const float minMargin = unanchoredPlain ? 0.090f : 0.035f;
    out.isStrong = (out.topScore >= minScore &&
                    out.margin >= minMargin &&
                    out.aspectRatio >= 0.65f && out.aspectRatio <= 1.25f);
    return out;
}

float CjkGlyphMatcher::scoreIndexChar(const IndexData& idx, size_t charIdx,
                                      const int8_t* qPtr, float qInvNorm, float initVal) {
    float best = initVal;
    const size_t baseSlot = charIdx * IndexData::kFontCount;
    for (int f = 0; f < IndexData::kFontCount; ++f) {
        const size_t slot = baseSlot + static_cast<size_t>(f);
        if (!idx.validMaskPtr[slot]) continue;
        const float sc = static_cast<float>(dotInt8(qPtr, idx.descriptorsPtr + slot * kDim)) *
                         qInvNorm * idx.invNormsPtr[slot];
        if (sc > best) best = sc;
    }
    return best;
}

float CjkGlyphMatcher::scoreCandidate(const CjkGlyphMatch& match, const std::string& singleCharUtf8) const {
    if (!match.valid || match.queryVec.size() != kDim || match.queryNorm2 <= 0 || singleCharUtf8.empty()) {
        return -1.0f;
    }
    size_t pos = 0;
    const uint32_t cp = decodeUtf8Codepoint(singleCharUtf8, pos);
    if (pos != singleCharUtf8.size() || !isCjkIdeographCp(cp)) return -1.0f;

    std::shared_ptr<const IndexData> idx;
    {
        std::lock_guard<std::mutex> lock(dataMu_);
        idx = index_;
    }
    if (!idx || idx->charCount == 0 || !idx->codepointsPtr) return -1.0f;

    const uint32_t* begin = idx->codepointsPtr;
    const uint32_t* end = begin + idx->charCount;
    const uint32_t* it = std::lower_bound(begin, end, cp);
    if (it == end || *it != cp) return -1.0f;

    const size_t i = static_cast<size_t>(it - begin);
    const float qInvNorm = 1.0f / std::sqrt(static_cast<float>(match.queryNorm2));
    return scoreIndexChar(*idx, i, match.queryVec.data(), qInvNorm, -1.0f);
}

std::string CjkGlyphMatcher::formatVisualHint(const CjkGlyphMatch& match, const DictEntry* dictEntry) {
    if (!match.valid || !match.isStrong || match.topCharUtf8.empty()) return {};
    const int pct = std::clamp(static_cast<int>(std::lround(match.topScore * 100.0f)), 1, 99);
    const int marginPct = std::clamp(static_cast<int>(std::lround(match.margin * 100.0f)), 1, 99);
    const bool highConf = (match.topScore >= 0.82f && match.margin >= 0.055f);

    std::string out = highConf
        ? "HIGH-CONFIDENCE local pixel-stroke glyph match at cursor (ignore only if hovered text is not CJK): \""
        : "Local pixel-stroke glyph match at cursor (ignore if hovered text is not CJK): \"";
    out += match.topCharUtf8 + "\" (exact stroke match " + std::to_string(pct) +
           "%, clear +" + std::to_string(marginPct) + "% margin over all other CJK chars";
    if (dictEntry && dictEntry->found) {
        std::string gloss;
        if (!dictEntry->senses.empty()) {
            gloss = !dictEntry->senses[0].zh.empty() ? dictEntry->senses[0].zh : dictEntry->senses[0].en;
        } else if (!dictEntry->rawFallback.empty()) {
            gloss = dictEntry->rawFallback;
        }
        size_t nl = gloss.find('\n');
        if (nl != std::string::npos) gloss.resize(nl);
        gloss = trimAscii(gloss);
        if (gloss.size() > 64) gloss = truncateUtf8Bytes(gloss, 64);

        if (!dictEntry->phonetic.empty() || !gloss.empty()) {
            out += "; dict: ";
            if (!dictEntry->phonetic.empty()) out += dictEntry->phonetic;
            if (!dictEntry->phonetic.empty() && !gloss.empty()) out += " \xE2\x80\x94 ";
            if (!gloss.empty()) out += gloss;
        }
    }
    out += highConf
        ? "). If this character is part of a multi-character word/compound on screen, extract the FULL word/compound containing it (never substitute a more common look-alike)."
        : ").";
    return out;
}

} // namespace hoverdict
