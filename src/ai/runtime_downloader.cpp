#include "ai/runtime_downloader.h"
#include "ai/http_client.h"
#include "ai/local_runtime.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/log.h"
#include "common/utf8.h"
#include "common/version.h"
#include "platform/platform.h"
#include "platform/process.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>

namespace fs = std::filesystem;

namespace hoverdict {

namespace {

constexpr const char* kPinnedLlamaTag = "b13146";

std::string normalizeRelPath(const std::string& raw) {
    std::string s = toLowerAscii(trimAscii(raw));
    for (char& c : s) if (c == '\\') c = '/';
    while (s.rfind("./", 0) == 0) s.erase(0, 2);
    return s;
}

bool isRuntimeBinaryFileName(const std::string& lowerName, bool isWindows) {
    if (isWindows) {
        if (lowerName == "llama-server.exe") return true;
        return lowerName.size() > 4 && lowerName.compare(lowerName.size() - 4, 4, ".dll") == 0;
    }
    if (lowerName == "llama-server") return true;
    auto endsWith = [&](const char* suf) {
        size_t n = std::strlen(suf);
        return lowerName.size() > n && lowerName.compare(lowerName.size() - n, n, suf) == 0;
    };
    return endsWith(".dylib") || endsWith(".so") || endsWith(".metal");
}

} // namespace

LlamaRuntimeReleaseInfo defaultLlamaRuntimeRelease(const std::string& platformIdOverride) {
    const std::string pid = platformIdOverride.empty() ? appVersionInfo().platformId : platformIdOverride;
    LlamaRuntimeReleaseInfo info;
    info.tag = kPinnedLlamaTag;
    info.platformId = pid;

    const std::string base = std::string("https://github.com/ggml-org/llama.cpp/releases/download/") +
                             kPinnedLlamaTag + "/";
    if (pid == "macos-arm64") {
        info.archiveFileName = std::string("llama-") + kPinnedLlamaTag + "-bin-macos-arm64.tar.gz";
        info.approxBytes = 17276688ULL;
    } else if (pid == "macos-x64") {
        info.archiveFileName = std::string("llama-") + kPinnedLlamaTag + "-bin-macos-x64.tar.gz";
        info.approxBytes = 12859943ULL;
    } else {
        // Default Windows x64 Vulkan build (works on NVIDIA, AMD, Intel GPUs, plus CPU fallback)
        info.archiveFileName = std::string("llama-") + kPinnedLlamaTag + "-bin-win-vulkan-x64.zip";
        info.approxBytes = 38788427ULL;
    }
    info.archiveUrl = base + info.archiveFileName;
    return info;
}

bool isDefaultManagedRuntimePath(const std::string& serverExe) {
    std::string norm = normalizeRelPath(serverExe);
    if (norm.empty()) return true;
    std::string defNorm = normalizeRelPath(platform::defaultLlamaServerRelPath());
    return norm == defNorm || norm == "runtime/llama-server" || norm == "runtime/llama-server.exe";
}

bool isLlamaRuntimeAvailable(const std::string& serverExe) {
    std::string rel = serverExe.empty() ? platform::defaultLlamaServerRelPath() : serverExe;
    if (fileExistsUtf8(resolvePathUtf8(rel))) return true;
#ifdef __APPLE__
    if (isDefaultManagedRuntimePath(rel)) {
        if (fileExistsUtf8("/opt/homebrew/bin/llama-server") ||
            fileExistsUtf8("/usr/local/bin/llama-server")) {
            return true;
        }
    }
#endif
    return false;
}

bool installLlamaRuntimeFromExtractedDir(const std::string& extractedDirUtf8,
                                         const std::string& runtimeDirUtf8,
                                         const std::string& tag,
                                         std::string& outError) {
    outError.clear();
    std::error_code ec;
    fs::path extractRoot = fsPathFromUtf8(extractedDirUtf8);
    if (!fs::is_directory(extractRoot, ec)) {
        outError = "Extracted runtime directory not found";
        return false;
    }

#ifdef _WIN32
    constexpr bool kIsWindows = true;
    const std::string targetExeLower = "llama-server.exe";
#else
    constexpr bool kIsWindows = false;
    const std::string targetExeLower = "llama-server";
#endif

    fs::path serverExePath;
    for (auto it = fs::recursive_directory_iterator(extractRoot, ec);
         !ec && it != fs::recursive_directory_iterator(); ++it) {
        std::error_code itemEc;
        if (!it->is_regular_file(itemEc)) continue;
        if (toLowerAscii(pathToUtf8(it->path().filename())) == targetExeLower) {
            serverExePath = it->path();
            break;
        }
    }

    if (serverExePath.empty()) {
        outError = "llama-server binary not found inside downloaded archive";
        return false;
    }

    fs::path binDir = serverExePath.parent_path();
    fs::path dstDir = fsPathFromUtf8(runtimeDirUtf8);
    fs::create_directories(dstDir, ec);
    if (ec) {
        outError = "Cannot create runtime directory: " + runtimeDirUtf8;
        return false;
    }

    size_t copiedCount = 0;
    for (const auto& entry : fs::directory_iterator(binDir, ec)) {
        if (ec) break;
        std::error_code itemEc;
        if (!entry.is_regular_file(itemEc)) continue;
        std::string fname = pathToUtf8(entry.path().filename());
        std::string lower = toLowerAscii(fname);
        if (!isRuntimeBinaryFileName(lower, kIsWindows)) continue;

        fs::path dstFile = dstDir / entry.path().filename();
        fs::copy_file(entry.path(), dstFile, fs::copy_options::overwrite_existing, itemEc);
        if (itemEc) {
            outError = "Failed to install runtime file " + fname + ": " + itemEc.message();
            return false;
        }
#ifndef _WIN32
        if (lower == "llama-server" || lower.find(".dylib") != std::string::npos ||
            lower.find(".so") != std::string::npos) {
            fs::permissions(dstFile,
                            fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                            fs::perm_options::add, itemEc);
        }
#endif
        ++copiedCount;
    }

    fs::path installedExe = dstDir / serverExePath.filename();
    if (copiedCount == 0 || !fs::is_regular_file(installedExe, ec)) {
        outError = "Failed to stage llama-server into runtime directory";
        return false;
    }

    if (!tag.empty()) {
        std::ofstream verFile(dstDir / "runtime_version.txt", std::ios::binary | std::ios::trunc);
        if (verFile.is_open()) verFile << tag << "\n";
    }
    return true;
}

bool ensureLlamaRuntimeInstalled(const std::string& serverExe,
                                 const std::atomic<bool>* cancelFlag,
                                 RuntimeDownloadProgressFn onProgress,
                                 std::string& outError) {
    outError.clear();
    if (!isDefaultManagedRuntimePath(serverExe)) {
        return fileExistsUtf8(resolvePathUtf8(serverExe));
    }
    if (isLlamaRuntimeAvailable(serverExe)) return true;

    static std::mutex sRuntimeInstallMu;
    std::lock_guard<std::mutex> lock(sRuntimeInstallMu);
    if (isLlamaRuntimeAvailable(serverExe)) return true;
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
        outError = "Cancelled";
        return false;
    }

    const LlamaRuntimeReleaseInfo rel = defaultLlamaRuntimeRelease();
    logInfo("Built-in llama-server runtime missing; downloading official llama.cpp " + rel.tag +
            " (" + rel.platformId + ") from GitHub Releases...");

    fs::path workDir = fsPathFromUtf8(platform::getAppCacheDirUtf8()) / "runtime_download";
    std::error_code ec;
    fs::create_directories(workDir, ec);
    fs::path archivePath = workDir / fsPathFromUtf8(rel.archiveFileName);
    fs::path extractDir = workDir / ("extract_" + rel.tag);
    fs::remove_all(extractDir, ec);
    fs::create_directories(extractDir, ec);

    if (onProgress) onProgress("Downloading built-in AI runtime (llama.cpp)...", 0, rel.approxBytes, 0.0);

    auto dlRes = httpDownloadFile(
        rel.archiveUrl,
        pathToWide(archivePath),
        "",
        [&](uint64_t done, uint64_t total, double bps) {
            if (onProgress) {
                onProgress("Downloading built-in AI runtime (llama.cpp)...",
                           done, total > 0 ? total : rel.approxBytes, bps);
            }
        },
        cancelFlag,
        true);

    if (!dlRes.ok) {
        fs::remove(archivePath, ec);
        fs::remove_all(extractDir, ec);
        outError = dlRes.cancelled ? "Cancelled"
                                   : ("Failed to download llama.cpp runtime: " + dlRes.error);
        logWarn(outError);
        return false;
    }

    if (onProgress) onProgress("Extracting built-in AI runtime...", dlRes.bytesDownloaded, dlRes.bytesDownloaded, 0.0);

    std::string tarErr;
    if (!platform::extractTarArchive(pathToUtf8(archivePath), pathToUtf8(extractDir), cancelFlag, tarErr)) {
        fs::remove(archivePath, ec);
        fs::remove_all(extractDir, ec);
        outError = "Failed to extract llama.cpp runtime: " + tarErr;
        logWarn(outError);
        return false;
    }

    std::string runtimeDirUtf8 = pathToUtf8((fsPathFromUtf8(platform::getUserDataDirUtf8()) / "runtime").make_preferred());
    if (!installLlamaRuntimeFromExtractedDir(pathToUtf8(extractDir), runtimeDirUtf8, rel.tag, outError)) {
        fs::remove(archivePath, ec);
        fs::remove_all(extractDir, ec);
        logWarn(outError);
        return false;
    }

    fs::remove(archivePath, ec);
    fs::remove_all(extractDir, ec);
    LocalRuntimeManager::invalidateHardwareAccelCache();
    logInfo("Installed built-in llama.cpp runtime (" + rel.tag + ") -> " + runtimeDirUtf8);
    return true;
}

} // namespace hoverdict
