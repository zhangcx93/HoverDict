#pragma once

#include "common/types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hoverdict {

enum class ModelRole {
    VisionAndTranslate = 0, // Multimodal VLM (can do both detection & translation, or Vision stage in Split)
    TranslatorOnly = 1      // Text-only translator / LLM (used as Translator stage in Split mode)
};

struct OfficialModelSpec {
    std::string id;
    std::string displayName;
    std::string alias;
    ModelRole role = ModelRole::VisionAndTranslate;
    bool isDedicatedMt = false;
    bool isFeatured = false;
    std::string tierBadge;       // e.g. "Recommended", "Best Translator", "Ultra-Light", "Flagship MoE"
    std::string hardwareHint;    // e.g. "8-12 GB VRAM"
    std::string hfRepo;          // e.g. "unsloth/Qwen3.5-9B-GGUF"
    std::string ggufFile;        // e.g. "Qwen3.5-9B-Q4_K_M.gguf"
    std::string mmprojFile;      // e.g. "mmproj-F16.gguf" (empty for TranslatorOnly)
    uint64_t approxStorageBytes = 0;
    float estVramGb = 0.0f;
    int qualityStars = 4;        // 1..5 (translation quality)
    int speedStars = 4;          // 1..5 (inference speed)
    std::string summary;
};

struct InstalledModel {
    std::string id;              // Stable ID (catalog id, sanitized repo+quant id, or manual id)
    std::string displayName;
    std::string alias;           // API alias passed to --alias
    ModelRole role = ModelRole::VisionAndTranslate;
    bool isDedicatedMt = false;
    std::string source;          // "official", "market", "manual", "bundled"
    std::string hfRepo;
    std::string modelPath;       // Relative to exe dir when under models/, else absolute
    std::string mmprojPath;      // Optional mmproj path
    std::string folderPath;      // Non-empty for managed subfolders under models/<id>
    uint64_t modelBytes = 0;
    uint64_t mmprojBytes = 0;
    uint64_t totalBytes = 0;
    bool isManagedLocal = true;  // True if files reside inside HoverDict's models/ directory

    bool hasVision() const { return !mmprojPath.empty(); }
};

struct MarketSearchHit {
    std::string repoId;
    uint64_t downloads = 0;
    bool gated = false;
    bool hasVisionTag = false;
};

struct MarketFileOption {
    std::string filename;        // Relative path in HF repo (e.g. "Qwen3.5-9B-Q4_K_M.gguf")
    std::string quantLabel;      // Short label (e.g. "Q4_K_M", "UD-Q4_K_XL")
    uint64_t sizeBytes = 0;
    bool isMmproj = false;
};

struct MarketRepoInspect {
    bool ok = false;
    std::string error;
    std::string repoId;
    bool gated = false;
    uint64_t downloads = 0;
    std::vector<MarketFileOption> modelFiles;
    std::vector<MarketFileOption> mmprojFiles;
    int defaultModelIdx = -1;
    int defaultMmprojIdx = -1;
    bool suggestedDedicatedMt = false;
};

struct DownloadStateSnapshot {
    bool active = false;
    bool finished = false;
    bool ok = false;
    bool cancelled = false;
    std::string modelId;
    std::string displayName;
    std::string stageText;       // e.g. "Downloading Qwen3.5-9B-Q4_K_M.gguf (1/2)..."
    std::string error;
    uint64_t downloadedBytes = 0;
    uint64_t totalBytes = 0;
    double bytesPerSec = 0.0;
};

// Formatting helpers
std::string formatBytesHuman(uint64_t bytes);
std::string sanitizeModelSlug(const std::string& raw);
bool isDedicatedMtModelName(const std::string& nameOrRepo);

// Parse a user-entered Hugging Face URL / repo ID / optional ":quant" hint
// e.g. "https://huggingface.co/unsloth/Qwen3.5-9B-GGUF" -> repo="unsloth/Qwen3.5-9B-GGUF", quant=""
//      "unsloth/Qwen3.5-9B-GGUF:Q4_K_M" -> repo="unsloth/Qwen3.5-9B-GGUF", quant="Q4_K_M"
void parseMarketInput(const std::string& rawInput, std::string& outRepoOrQuery, std::string& outQuantHint);

// Curated Pareto-frontier official recommendations (verified against bundled llama.cpp & HF Hub)
const std::vector<OfficialModelSpec>& getOfficialModelCatalog();
const OfficialModelSpec* findOfficialModelById(const std::string& id);

// Parses Hugging Face JSON responses (exposed for unit testing)
bool parseHfRepoTreeJson(const std::string& treeJson,
                         const std::string& repoId,
                         const std::string& quantHint,
                         MarketRepoInspect& out);

class ModelManager {
public:
    using ProgressObserver = std::function<void(const DownloadStateSnapshot&)>;

    explicit ModelManager(std::wstring modelsDir = {});
    ~ModelManager();

    ModelManager(const ModelManager&) = delete;
    ModelManager& operator=(const ModelManager&) = delete;

    std::wstring modelsDir() const;
    std::string modelsDirUtf8() const;

    // Scans bundled flat files, managed models/<id>/ folders, and manual_models.json.
    std::vector<InstalledModel> scanInstalledModels() const;
    uint64_t totalManagedStorageBytes(const std::vector<InstalledModel>& models) const;

    // Matches current AppConfig paths/IDs back to an installed model ID (empty if external/unmatched)
    std::string matchActiveVisionId(const AppConfig& cfg, const std::vector<InstalledModel>& installed) const;
    std::string matchActiveTranslateId(const AppConfig& cfg, const std::vector<InstalledModel>& installed) const;

    // Applies selected installed vision + optional translator model cleanly onto an AppConfig
    static void applyLocalModelSelection(AppConfig& cfg,
                                         const InstalledModel* visionModel,
                                         const InstalledModel* translateModel);

    // Manual registration of a local GGUF file (+ optional mmproj)
    bool addManualModel(const std::string& displayName,
                        const std::string& modelPathUtf8,
                        const std::string& mmprojPathUtf8,
                        ModelRole role,
                        bool isDedicatedMt,
                        std::string& outModelId,
                        std::string& outError);

    // Deletes a managed model's files from disk (or unregisters a manual external model).
    // Caller should stop any llama-server locking those files beforehand.
    bool deleteModel(const std::string& modelId,
                     bool deleteFilesOnDisk,
                     uint64_t* outBytesFreed,
                     std::string& outError);

    // Online Hugging Face market search & inspection (blocking; call on background thread)
    static bool searchMarketRepos(const std::string& query,
                                  const std::string& hfBaseUrl,
                                  const std::string& hfToken,
                                  std::vector<MarketSearchHit>& outHits,
                                  std::string& outError,
                                  const std::atomic<bool>* cancelFlag = nullptr);

    static MarketRepoInspect inspectMarketRepo(const std::string& repoId,
                                               const std::string& quantHint,
                                               const std::string& hfBaseUrl,
                                               const std::string& hfToken,
                                               const std::atomic<bool>* cancelFlag = nullptr);

    // Managed single-active background downloader (survives Settings tab switches & re-opens)
    bool startDownloadOfficial(const OfficialModelSpec& spec,
                               const std::string& hfBaseUrl,
                               const std::string& hfToken,
                               ProgressObserver onUpdate = nullptr);

    bool startDownloadCustom(const std::string& repoId,
                             const std::string& displayName,
                             const std::string& ggufFile,
                             const std::string& mmprojFile,
                             uint64_t expectedTotalBytes,
                             ModelRole role,
                             bool isDedicatedMt,
                             const std::string& hfBaseUrl,
                             const std::string& hfToken,
                             ProgressObserver onUpdate = nullptr);

    void setProgressObserver(ProgressObserver onUpdate);
    void cancelDownload();
    DownloadStateSnapshot downloadState() const;
    bool isDownloading() const;

private:
    std::wstring manualRegistryPath() const;
    std::vector<InstalledModel> loadManualRegistry() const;
    bool saveManualRegistry(const std::vector<InstalledModel>& items) const;
    bool writeModelManifest(const std::wstring& folderW, const InstalledModel& m) const;
    bool readModelManifest(const std::wstring& manifestPath, InstalledModel& out) const;
    std::string toStoredPathUtf8(const std::wstring& absPath) const;

    bool startDownloadInternal(const std::string& modelId,
                               const std::string& displayName,
                               const std::string& alias,
                               const std::string& source,
                               const std::string& repoId,
                               const std::string& ggufFile,
                               const std::string& mmprojFile,
                               uint64_t expectedTotalBytes,
                               ModelRole role,
                               bool isDedicatedMt,
                               const std::string& hfBaseUrl,
                               const std::string& hfToken,
                               ProgressObserver onUpdate);

    void notifyObserver(const DownloadStateSnapshot& snap);

    std::wstring modelsDirOverride_;

    mutable std::mutex dlMu_;
    DownloadStateSnapshot dlState_;
    ProgressObserver observer_;
    std::atomic<bool> dlCancel_{ false };
    std::thread dlThread_;
};

} // namespace hoverdict
