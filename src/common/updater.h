#pragma once

#include "common/i18n.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hoverdict {

struct UpdatePackageAsset {
    std::string url;
    std::string sha256; // lowercase 64-char hex (optional for full downloads, required for minimal self-update)
    uint64_t sizeBytes = 0;
    std::string format; // "tar.gz", "zip", "dmg"

    bool valid() const { return !url.empty(); }
};

struct ReleaseChangelogEntry {
    std::string version;
    std::string date;
    // Keyed by UiLang BCP-47 code ("en", "zh-Hans", "zh-Hant", "tr", "ja", "ko", "es", "fr", "de", "ru", "ar", "pt", "it")
    std::map<std::string, std::vector<std::string>> highlightsByLang;

    // Resolves localized bullet list for `lang`, with graceful fallback to zh-Hans/en.
    std::vector<std::string> highlightsFor(UiLang lang) const;
};

struct UpdateManifest {
    std::string version;
    std::string tag;
    std::string publishedAt;
    std::string releaseUrl;
    UpdatePackageAsset updatePkg;
    UpdatePackageAsset fullPkg;
    std::vector<ReleaseChangelogEntry> releases;
};

enum class UpdatePhase {
    Idle = 0,
    Checking,
    UpToDate,
    UpdateAvailable,
    Downloading,
    Verifying,
    Extracting,
    ReadyToInstall,
    Error
};

struct UpdateSnapshot {
    UpdatePhase phase = UpdatePhase::Idle;
    bool busy = false;
    bool checked = false;
    bool updateAvailable = false;
    bool canSelfUpdate = false;
    bool readyToInstall = false;

    std::string installedVersion;
    std::string latestVersion;
    std::string publishedAt;
    std::string releaseUrl;
    std::string stagedDirUtf8;
    std::string error;

    uint64_t downloadedBytes = 0;
    uint64_t totalBytes = 0;
    double bytesPerSec = 0.0;

    UpdatePackageAsset updatePkg;
    UpdatePackageAsset fullPkg;
    std::vector<ReleaseChangelogEntry> changelogs;
};

// Pure cross-platform JSON parsers & changelog helpers (unit-testable offline).
std::vector<ReleaseChangelogEntry> parseReleasesJson(const std::string& jsonStr);
bool parseUpdateManifestJson(const std::string& jsonStr,
                             const std::string& platformId,
                             UpdateManifest& out,
                             std::string& outError);
std::vector<ReleaseChangelogEntry> selectChangelogsForDisplay(
    const std::vector<ReleaseChangelogEntry>& allReleases,
    const std::string& installedVersion,
    bool hasNewerUpdate);
std::string formatLocalizedChangelogUtf8(const std::vector<ReleaseChangelogEntry>& entries,
                                         UiLang lang);

// Manages background GitHub Release update checks, minimal package downloads + SHA-256 verification,
// extraction/staging, and detached self-update launch.
class UpdateManager {
public:
    using Observer = std::function<void(const UpdateSnapshot&)>;

    UpdateManager();
    ~UpdateManager();

    UpdateManager(const UpdateManager&) = delete;
    UpdateManager& operator=(const UpdateManager&) = delete;

    void setObserver(Observer cb);
    uint64_t addObserver(Observer cb);
    void removeObserver(uint64_t token);
    UpdateSnapshot snapshot() const;
    bool isBusy() const;

    // Fetches `update-manifest.json` from GitHub Releases (off UI thread).
    // When `silentIfOffline` is true (background startup check), network failures remain quiet in Idle state.
    bool checkForUpdatesAsync(bool silentIfOffline = false,
                              const std::string& manifestUrlOverride = "");

    // Downloads the minimal update package, verifies SHA-256, and extracts into a staging directory.
    bool startDownloadAndStageUpdate();

    // Cancels any active check/download cooperatively.
    void cancelActive();
    void cancelAndJoin();

    // Launches the detached OS updater script for the already-staged update.
    // Caller should immediately stop child processes and exit the application cleanly on success.
    bool launchStagedUpdateInstaller(std::string& outError) const;

    // Probes whether the current installation directory allows in-place self-update.
    static bool isInstallTargetWritable();

private:
    void notifyLocked(std::unique_lock<std::mutex>& lk);
    void joinWorkerIfDone() const;

    mutable std::mutex mu_;
    UpdateSnapshot state_;
    Observer observer_;
    uint64_t nextObserverId_ = 0;
    std::vector<std::pair<uint64_t, Observer>> extraObservers_;
    std::atomic<bool> cancelFlag_{ false };
    bool shuttingDown_ = false;
    uint32_t cancellingCount_ = 0;
    uint64_t cancelEpoch_ = 0;
    mutable std::thread worker_;
};

} // namespace hoverdict
