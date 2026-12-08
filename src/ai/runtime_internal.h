#pragma once

#include "ai/local_runtime.h"
#include "common/utf8.h"

#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>

namespace hoverdict::ai_detail {

inline bool isLikelyEmbeddingModelName(const std::string& id) {
    std::string low = toLowerAscii(id);
    static constexpr const char* kEmbKeys[] = {
        "embed", "rerank", "bge-", "minilm", "e5-", "gte-", "nomic-embed", "mxbai-embed", "snowflake-arctic-embed"
    };
    for (const char* k : kEmbKeys) if (low.find(k) != std::string::npos) return true;
    return false;
}

inline bool isLikelyVisionModelName(const std::string& id) {
    std::string low = toLowerAscii(id);
    if (isLikelyEmbeddingModelName(low)) return false;
    // Gemma 3 1B is text-only while 4B/12B/27B are multimodal
    if ((low.find("gemma3") != std::string::npos || low.find("gemma-3") != std::string::npos) &&
        (low.find(":1b") != std::string::npos || low.find("-1b") != std::string::npos)) {
        return false;
    }
    static constexpr const char* kKeys[] = {
        "vl", "vision", "qwen3.5", "qwen3.8", "minicpm-v",
        "llava", "bakllava", "moondream", "gemma3", "gemma-3",
        "gemma4", "gemma-4", "pixtral", "internvl", "glm-4v", "glm4v", "llama4"
    };
    for (const char* k : kKeys) if (low.find(k) != std::string::npos) return true;
    return false;
}

inline std::string sanitizeCliToken(const std::string& raw, bool allowComma, const char* fallback = "") {
    std::string out;
    for (unsigned char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == ':' || (allowComma && c == ',')) {
            out.push_back(static_cast<char>(c));
        }
    }
    return out.empty() ? std::string(fallback) : out;
}

struct HwProbeCacheState {
    std::mutex mu;
    std::condition_variable cv;
    bool probing = false;
    int activeModelLoads = 0;
    std::wstring probingExeW;
    std::wstring cachedExeW;
    HardwareAccelInventory cachedInv;
};

HwProbeCacheState& hwProbeCache();
std::vector<wchar_t> buildCurrentManagedLlamaEnvBlock();

struct ScopedModelLoadGuard {
    ScopedModelLoadGuard() {
        auto& c = hwProbeCache();
        std::lock_guard<std::mutex> lk(c.mu);
        ++c.activeModelLoads;
    }
    ~ScopedModelLoadGuard() {
        auto& c = hwProbeCache();
        { std::lock_guard<std::mutex> lk(c.mu); if (c.activeModelLoads > 0) --c.activeModelLoads; }
        c.cv.notify_all();
    }
};

} // namespace hoverdict::ai_detail
