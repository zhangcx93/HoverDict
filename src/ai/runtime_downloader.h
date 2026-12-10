#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

namespace hoverdict {

struct LlamaRuntimeReleaseInfo {
    std::string tag;             // e.g. "b13146"
    std::string platformId;      // "win-x64", "macos-arm64", "macos-x64"
    std::string archiveUrl;      // Official ggml-org/llama.cpp release archive URL
    std::string archiveFileName; // e.g. "llama-b13146-bin-win-vulkan-x64.zip"
    uint64_t approxBytes = 0;
};

using RuntimeDownloadProgressFn = std::function<void(const std::string& stage,
                                                     uint64_t downloadedBytes,
                                                     uint64_t totalBytes,
                                                     double bytesPerSec)>;

// Returns the pinned, verified official ggml-org/llama.cpp binary archive for the given platform.
LlamaRuntimeReleaseInfo defaultLlamaRuntimeRelease(const std::string& platformId = "");

// Returns true when `serverExe` is empty or points to HoverDict's managed relative runtime path
// (e.g. "runtime/llama-server.exe" or "runtime/llama-server"), distinguishing managed runtime from custom user paths.
bool isDefaultManagedRuntimePath(const std::string& serverExe);

// Returns true if a usable llama-server binary is already installed on disk (user data dir,
// bundled resources, or Homebrew fallback on macOS).
bool isLlamaRuntimeAvailable(const std::string& serverExe = "");

// Extracts only llama-server and its required shared libraries from an unpacked llama.cpp release tree
// into `runtimeDirUtf8`, skipping unrelated CLI tools (llama-cli, llama-bench, etc.).
bool installLlamaRuntimeFromExtractedDir(const std::string& extractedDirUtf8,
                                         const std::string& runtimeDirUtf8,
                                         const std::string& tag,
                                         std::string& outError);

// Ensures HoverDict's managed llama-server runtime is present on disk, downloading & installing it
// on-demand from official ggml-org/llama.cpp GitHub Releases only if missing. Thread-safe.
bool ensureLlamaRuntimeInstalled(const std::string& serverExe,
                                 const std::atomic<bool>* cancelFlag,
                                 RuntimeDownloadProgressFn onProgress,
                                 std::string& outError);

} // namespace hoverdict
