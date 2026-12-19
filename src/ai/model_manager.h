#pragma once

#include "common/async_download.h"
#include "common/types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace hoverdict {

enum class ModelRole {
    VisionAndTranslate = 0, // Multimodal VLM (detection + translation, or Vision stage in Split)
    TranslatorOnly = 1,     // Text-only translator / LLM (Translator stage in Split mode)
    SpeechRecognition = 2,  // On-demand speech-to-text ASR model for Live Caption (e.g. Qwen3-ASR)
    TextToSpeech = 3        // On-demand local neural TTS voice model (e.g. Kokoro-82M, LFM3-Audio, Tiny-Voca)
};

struct OfficialModelSpec {
    std::string id;
    std::string displayName;
    std::string alias;
    ModelRole role = ModelRole::VisionAndTranslate;
    bool isDedicatedMt = false;
    bool isFeatured = false;
    std::string tierBadge;
    std::string hardwareHint;
    std::string hfRepo;
    std::string ggufFile;
    std::string mmprojFile;
    uint64_t approxStorageBytes = 0;
    float estVramGb = 0.0f;
    int qualityStars = 4;
    int speedStars = 4;
    std::string summary;
};

struct InstalledModel {
    std::string id;
    std::string displayName;
    std::string alias;
    ModelRole role = ModelRole::VisionAndTranslate;
    bool isDedicatedMt = false;
    std::string source;          // "official", "market", "manual", "bundled"
    std::string hfRepo;
    std::string modelPath;       // Relative to exe dir when under models/, else absolute
    std::string mmprojPath;
    std::string folderPath;      // Non-empty for managed subfolders under models/<id>
    uint64_t modelBytes = 0;
    uint64_t mmprojBytes = 0;
    uint64_t totalBytes = 0;

    bool hasVision() const { return role == ModelRole::VisionAndTranslate && !mmprojPath.empty(); }
};

struct MarketSearchHit {
    std::string repoId;
    uint64_t downloads = 0;
    bool gated = false;
};

struct MarketFileOption {
    std::string filename;
    std::string quantLabel;
    uint64_t sizeBytes = 0;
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
    std::string stageText;
    std::string error;
    uint64_t downloadedBytes = 0;
    uint64_t totalBytes = 0;
    double bytesPerSec = 0.0;
};

std::string formatBytesHuman(uint64_t bytes);
std::string sanitizeModelSlug(const std::string& raw);
bool isDedicatedMtModelName(const std::string& nameOrRepo);
bool isSpeechModelName(const std::string& nameOrRepo);
bool isTtsModelName(const std::string& nameOrRepo);

// Parse a Hugging Face URL / repo ID / optional ":quant" hint.
void parseMarketInput(const std::string& rawInput, std::string& outRepoOrQuery, std::string& outQuantHint);

const std::vector<OfficialModelSpec>& getOfficialModelCatalog();
const OfficialModelSpec* findOfficialModelById(const std::string& id);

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

    std::vector<InstalledModel> scanInstalledModels() const;
    uint64_t totalManagedStorageBytes(const std::vector<InstalledModel>& models) const;

    std::string matchActiveVisionId(const AppConfig& cfg, const std::vector<InstalledModel>& installed) const;
    std::string matchActiveTranslateId(const AppConfig& cfg, const std::vector<InstalledModel>& installed) const;

    static void applyLocalModelSelection(AppConfig& cfg,
                                         const InstalledModel* visionModel,
                                         const InstalledModel* translateModel);

    bool addManualModel(const std::string& displayName,
                        const std::string& modelPathUtf8,
                        const std::string& mmprojPathUtf8,
                        ModelRole role,
                        bool isDedicatedMt,
                        std::string& outModelId,
                        std::string& outError);

    bool deleteModel(const std::string& modelId,
                     bool deleteFilesOnDisk,
                     uint64_t* outBytesFreed,
                     std::string& outError);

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
    uint64_t addProgressObserver(ProgressObserver onUpdate);
    void removeProgressObserver(uint64_t token);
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

    std::wstring modelsDirOverride_;
    AsyncDownloadSlot<DownloadStateSnapshot> dlSlot_;
};

} // namespace hoverdict
