#include "ai/model_manager.h"
#include "ai/http_client.h"
#include "ai/model_internal.h"
#include "ai/runtime_downloader.h"
#include "common/fs_utils.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <filesystem>
#include <vector>

namespace hoverdict {

using namespace model_detail;

bool ModelManager::startDownloadOfficial(const OfficialModelSpec& spec,
                                         const std::string& hfBaseUrl,
                                         const std::string& hfToken,
                                         ProgressObserver onUpdate) {
    return startDownloadInternal(spec.id, spec.displayName, spec.alias, "official",
                                 spec.hfRepo, spec.ggufFile, spec.mmprojFile,
                                 spec.approxStorageBytes, spec.role, spec.isDedicatedMt,
                                 hfBaseUrl, hfToken, std::move(onUpdate));
}

bool ModelManager::startDownloadCustom(const std::string& repoId,
                                       const std::string& displayName,
                                       const std::string& ggufFile,
                                       const std::string& mmprojFile,
                                       uint64_t expectedTotalBytes,
                                       ModelRole role,
                                       bool isDedicatedMt,
                                       const std::string& hfBaseUrl,
                                       const std::string& hfToken,
                                       ProgressObserver onUpdate) {
    std::string quant = extractQuantLabel(ggufFile);
    std::string name = trimAscii(displayName);
    if (name.empty()) name = prettifyRepoDisplayName(repoId, quant);

    std::string slugBase = stripOwnerAndGguf(repoId);
    std::string modelId = sanitizeModelSlug(slugBase + "-" + quant);
    std::string alias = sanitizeModelSlug(slugBase);

    return startDownloadInternal(modelId, name, alias, "market",
                                 repoId, ggufFile, mmprojFile,
                                 expectedTotalBytes, role, isDedicatedMt,
                                 hfBaseUrl, hfToken, std::move(onUpdate));
}

bool ModelManager::startDownloadInternal(const std::string& modelId,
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
                                         ProgressObserver onUpdate) {
    std::string base = normalizeHfBase(hfBaseUrl);
    std::wstring folderW = pathToWide((fsPathFromWide(modelsDir()) / fsPathFromUtf8(modelId)).make_preferred());

    return dlSlot_.start(
        std::move(onUpdate),
        [&](DownloadStateSnapshot& st) {
            st.modelId = modelId;
            st.displayName = displayName;
            st.totalBytes = expectedTotalBytes;
            st.stageText = "Connecting to Hugging Face...";
        },
        [this, modelId, displayName, alias, source, repoId, ggufFile, mmprojFile,
         expectedTotalBytes, role, isDedicatedMt, base, hfToken, folderW](const std::atomic<bool>& cancelFlag) {
            ensureDirRecursiveW(folderW);

            struct FileTask { std::string remotePath; std::wstring localPath; std::string label; };
            std::vector<FileTask> tasks;
            std::filesystem::path folderP = fsPathFromWide(folderW);
            tasks.push_back({ ggufFile, pathToWide((folderP / fsPathFromUtf8(extractFileName(ggufFile))).make_preferred()), extractFileName(ggufFile) });
            if (!mmprojFile.empty()) {
                tasks.push_back({ mmprojFile, pathToWide((folderP / fsPathFromUtf8(extractFileName(mmprojFile))).make_preferred()), extractFileName(mmprojFile) });
            }

            uint64_t completedPriorBytes = 0;
            bool allOk = true, wasCancelled = false;
            std::string failError;

            // On-demand built-in llama.cpp runtime installation when using the app's default models dir
            // and llama-server isn't present yet (so Cloud / External / Offline users never download it).
            if (modelsDirOverride_.empty() && !isLlamaRuntimeAvailable(platform::defaultLlamaServerRelPath())) {
                const uint64_t rtApprox = defaultLlamaRuntimeRelease().approxBytes;
                std::string rtErr;
                bool rtOk = ensureLlamaRuntimeInstalled(
                    platform::defaultLlamaServerRelPath(),
                    &cancelFlag,
                    [&](const std::string& stage, uint64_t done, uint64_t total, double bps) {
                        dlSlot_.update([&](DownloadStateSnapshot& st) {
                            st.downloadedBytes = done;
                            st.totalBytes = expectedTotalBytes + (total > 0 ? total : rtApprox);
                            st.bytesPerSec = bps;
                            st.stageText = stage;
                        });
                    },
                    rtErr);
                if (!rtOk) {
                    allOk = false;
                    wasCancelled = cancelFlag.load(std::memory_order_acquire) || rtErr == "Cancelled";
                    failError = rtErr.empty() ? "Failed to install llama.cpp runtime" : rtErr;
                } else {
                    completedPriorBytes += rtApprox;
                }
            }

            for (size_t i = 0; allOk && i < tasks.size(); ++i) {
                const auto& t = tasks[i];
                const uint64_t doneFileBytes = getFileSize64W(t.localPath);
                if (doneFileBytes > 1024 && getFileSize64W(t.localPath + L".part") == 0) {
                    completedPriorBytes += doneFileBytes;
                    dlSlot_.update([&](DownloadStateSnapshot& st) {
                        st.downloadedBytes = completedPriorBytes;
                        st.totalBytes = std::max(expectedTotalBytes, completedPriorBytes);
                    });
                    continue;
                }
                std::string url = base + "/" + urlEncodePathPreserveSlashes(repoId) +
                                  "/resolve/main/" + urlEncodePathPreserveSlashes(t.remotePath);
                std::string stage = "Downloading " + t.label + " (" +
                                    std::to_string(i + 1) + "/" + std::to_string(tasks.size()) + ")";
                dlSlot_.update([&](DownloadStateSnapshot& st) { st.stageText = stage; });

                auto r = httpDownloadFile(
                    url, t.localPath, hfToken,
                    [&](uint64_t fileDl, uint64_t fileTotal, double bps) {
                        dlSlot_.update([&](DownloadStateSnapshot& st) {
                            st.downloadedBytes = completedPriorBytes + fileDl;
                            uint64_t dynTotal = std::max(expectedTotalBytes, completedPriorBytes + fileTotal);
                            if (tasks.size() == 1 && fileTotal > 0) dynTotal = fileTotal;
                            st.totalBytes = dynTotal;
                            st.bytesPerSec = bps;
                            st.stageText = stage;
                        });
                    },
                    &cancelFlag, true);

                if (!r.ok) {
                    allOk = false;
                    wasCancelled = r.cancelled;
                    failError = r.error;
                    break;
                }
                completedPriorBytes += r.bytesDownloaded;
            }

            if (allOk) {
                InstalledModel manifest;
                manifest.id = modelId;
                manifest.displayName = displayName;
                manifest.alias = alias.empty() ? modelId : alias;
                manifest.role = (role == ModelRole::SpeechRecognition || role == ModelRole::TextToSpeech)
                    ? role
                    : (mmprojFile.empty() ? ModelRole::TranslatorOnly : role);
                manifest.isDedicatedMt = isDedicatedMt || isDedicatedMtModelName(displayName + " " + repoId);
                manifest.source = source;
                manifest.hfRepo = repoId;
                manifest.modelPath = toStoredPathUtf8(tasks[0].localPath);
                manifest.mmprojPath = (tasks.size() > 1) ? toStoredPathUtf8(tasks[1].localPath) : "";
                writeModelManifest(folderW, manifest);
                logInfo("Downloaded model '" + displayName + "' (" + formatBytesHuman(completedPriorBytes) + ")");
            } else {
                if (wasCancelled) {
                    for (const auto& t : tasks) {
                        removeFileIfExistsW(t.localPath);
                        removeFileIfExistsW(t.localPath + L".part");
                    }
                    removeEmptyDirW(folderW);
                }
                logWarn("Model download stopped for '" + displayName + "': " + failError);
            }

            dlSlot_.update([&](DownloadStateSnapshot& st) {
                st.active = false;
                st.finished = true;
                st.ok = allOk;
                st.cancelled = wasCancelled;
                st.error = failError;
                st.bytesPerSec = 0.0;
                if (allOk) {
                    st.downloadedBytes = completedPriorBytes;
                    st.totalBytes = completedPriorBytes;
                    st.stageText = "Downloaded " + displayName;
                } else {
                    st.stageText = wasCancelled ? "Download cancelled" : "Download failed";
                }
            });
        });
}

void ModelManager::setProgressObserver(ProgressObserver onUpdate) {
    dlSlot_.setObserver(std::move(onUpdate));
}

uint64_t ModelManager::addProgressObserver(ProgressObserver onUpdate) {
    return dlSlot_.addObserver(std::move(onUpdate));
}

void ModelManager::removeProgressObserver(uint64_t token) {
    dlSlot_.removeObserver(token);
}

void ModelManager::cancelDownload() {
    dlSlot_.cancelAndJoin();
}

DownloadStateSnapshot ModelManager::downloadState() const {
    return dlSlot_.snapshot();
}

bool ModelManager::isDownloading() const {
    return dlSlot_.isActive();
}

} // namespace hoverdict
