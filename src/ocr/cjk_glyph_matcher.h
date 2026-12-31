#pragma once

#include "common/types.h"
#include "platform/mapped_file.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace hoverdict {

struct CjkGlyphMatch {
    bool valid = false;
    bool isStrong = false;          // High absolute match + clear margin + CJK-like square geometry
    std::string topCharUtf8;        // Best-matching CJK Unified Ideograph (UTF-8)
    float topScore = 0.0f;          // Cosine similarity in [-1, 1]
    std::string secondCharUtf8;     // Runner-up character
    float secondScore = 0.0f;
    float margin = 0.0f;            // topScore - secondScore
    float aspectRatio = 0.0f;       // Extracted glyph width / height
    bool outlinedText = false;      // True when stylized dark-outlined colored/white fill was detected
    RectI glyphScreenRect{};        // Segmented single-character screen rect
    std::vector<int8_t> queryVec;   // Quantized 320-dim DEF/HOG descriptor for fast post-VLM scoring
    int queryNorm2 = 0;
};

// Fast, font-independent local CJK character stroke-geometry matcher (10x10 x 5-channel DEF/HOG).
// Built asynchronously on a background thread (and cached to disk) using platform::GlyphRasterizer
// so startup latency is untouched and hover queries take ~1-3ms with zero frequency bias.
class CjkGlyphMatcher {
public:
    static constexpr int kGridSize = 40;
    static constexpr int kBins = 10;
    static constexpr int kChannels = 5; // 4 unsigned gradient orientations + blurred ink density
    static constexpr int kDim = kBins * kBins * kChannels; // 500

    CjkGlyphMatcher() = default;
    ~CjkGlyphMatcher();

    CjkGlyphMatcher(const CjkGlyphMatcher&) = delete;
    CjkGlyphMatcher& operator=(const CjkGlyphMatcher&) = delete;

    // Collects candidate CJK Unified Ideographs (U+4E00..U+9FFF) using `isKnownChar` (when a CJK
    // dictionary is loaded) or all YaHei-supported BMP CJK ideographs, and builds/loads the 3-font
    // quantized DEF index synchronously (for unit tests) or asynchronously on a background thread.
    void buildSync(const std::function<bool(const std::string&)>& isKnownChar,
                   const std::wstring& cachePath = {});
    void warmup(std::vector<uint32_t> codepoints,
                std::wstring cachePath = {},
                const std::atomic<bool>* cancelFlag = nullptr);
    void stop();

    bool isReady() const { return ready_.load(std::memory_order_acquire); }
    size_t indexedCharCount() const;

    // Non-blocking query at the cursor in `img`. Returns invalid match immediately if index isn't ready.
    // Pass `knownCharScreenRect` when local OCR already isolated a single CJK character bounding box.
    CjkGlyphMatch matchAtCursor(const CapturedImage& img,
                                const RectI* knownCharScreenRect = nullptr) const;

    // Scores a specific single CJK character (UTF-8) against a previously extracted `match.queryVec`.
    // Returns -1.0f if not indexed or invalid.
    float scoreCandidate(const CjkGlyphMatch& match, const std::string& singleCharUtf8) const;

    // Formats a concise, dict-grounded Vision prompt hint ONLY when `match.isStrong` holds.
    static std::string formatVisualHint(const CjkGlyphMatch& match, const DictEntry* dictEntry = nullptr);

    // Helper: enumerates U+4E00..U+9FFF codepoints known by `isKnownChar` (falls back to all
    // BMP CJK ideographs if fewer than 1000 are found, e.g. when no CJK offline dict is installed).
    static std::vector<uint32_t> collectCodepoints(const std::function<bool(const std::string&)>& isKnownChar);

    // Returns default cache file path under platform::getAppCacheDirUtf8().
    static std::wstring defaultCachePath();

private:
    struct IndexData {
        static constexpr int kFontCount = 3; // Microsoft YaHei Regular, Microsoft YaHei Bold, SimSun Regular
        uint64_t poolHash = 0;
        size_t charCount = 0;

        // Zero-copy views pointing either into read-only `mappedFile` (~0 KB private dirty heap)
        // or into the fallback `owned*` vectors when freshly built without a writable cache path.
        const uint32_t* codepointsPtr = nullptr;
        const float* invNormsPtr = nullptr;
        const uint8_t* validMaskPtr = nullptr;
        const int8_t* descriptorsPtr = nullptr;

        platform::MappedFile mappedFile;

        std::vector<uint32_t> ownedCodepoints;
        std::vector<float> ownedInvNorms;
        std::vector<uint8_t> ownedValidMask;
        std::vector<int8_t> ownedDescriptors;

        void bindOwnedViews() {
            charCount = ownedCodepoints.size();
            codepointsPtr = ownedCodepoints.empty() ? nullptr : ownedCodepoints.data();
            invNormsPtr = ownedInvNorms.empty() ? nullptr : ownedInvNorms.data();
            validMaskPtr = ownedValidMask.empty() ? nullptr : ownedValidMask.data();
            descriptorsPtr = ownedDescriptors.empty() ? nullptr : ownedDescriptors.data();
        }
    };

    static float scoreIndexChar(const IndexData& idx, size_t charIdx,
                                const int8_t* qPtr, float qInvNorm, float initVal);
    bool loadCacheLocked(const std::wstring& cachePath, uint64_t expectedHash, IndexData& out) const;
    void saveCache(const std::wstring& cachePath, const IndexData& data) const;
    static bool buildIndexFromCodepoints(const std::vector<uint32_t>& codepoints,
                                         const std::atomic<bool>& stopFlag,
                                         const std::atomic<bool>* cancelFlag,
                                         IndexData& out);

    std::atomic<bool> ready_{ false };
    std::atomic<bool> stopFlag_{ false };
    mutable std::mutex dataMu_;
    std::shared_ptr<const IndexData> index_;
};

} // namespace hoverdict
