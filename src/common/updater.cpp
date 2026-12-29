#include "common/updater.h"
#include "ai/http_client.h"
#include "common/cancel_signal.h"
#include "common/fs_utils.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"
#include "common/version.h"
#include "platform/platform.h"
#include "platform/process.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace hoverdict {

namespace {

bool parseAssetObject(const JsonValue& obj, UpdatePackageAsset& out) {
    out = {};
    if (!obj.isObject()) return false;
    out.url = trimAscii(obj.get("url").asString());
    out.sha256 = toLowerAscii(trimAscii(obj.get("sha256").asString()));
    double sz = obj.get("size").asDouble(0.0);
    out.sizeBytes = (sz > 0.0) ? static_cast<uint64_t>(sz) : 0ULL;
    out.format = toLowerAscii(trimAscii(obj.get("format").asString()));
    return out.valid();
}

void parseReleaseArray(const JsonValue& arr, std::vector<ReleaseChangelogEntry>& out) {
    out.clear();
    if (!arr.isArray()) return;
    for (const auto& item : arr.asArray()) {
        if (!item.isObject()) continue;
        ReleaseChangelogEntry entry;
        entry.version = trimAscii(item.get("version").asString());
        if (entry.version.empty()) continue;
        entry.date = trimAscii(item.get("date").asString());
        const JsonValue& hl = item.get("highlights");
        if (hl.isObject()) {
            for (const auto& kv : hl.asObject()) {
                if (!kv.second.isArray()) continue;
                std::vector<std::string> lines;
                for (const auto& s : kv.second.asArray()) {
                    std::string t = trimAscii(s.asString());
                    if (!t.empty()) lines.push_back(std::move(t));
                }
                if (!lines.empty()) entry.highlightsByLang[kv.first] = std::move(lines);
            }
        }
        out.push_back(std::move(entry));
    }
}

bool verifyStagedPayloadExists(const fs::path& stagedDir) {
    std::error_code ec;
#ifdef _WIN32
    return fs::is_regular_file(stagedDir / "HoverDict.exe", ec);
#elif defined(__APPLE__)
    if (fs::is_regular_file(stagedDir / "HoverDict.app" / "Contents" / "MacOS" / "HoverDict", ec)) {
        return true;
    }
    return fs::is_regular_file(stagedDir / "HoverDict", ec);
#else
    return fs::is_regular_file(stagedDir / "HoverDict", ec);
#endif
}

bool isDirectoryWritable(const fs::path& dir) {
    std::error_code ec;
    if (dir.empty() || !fs::is_directory(dir, ec)) return false;
    fs::path probe = dir / (".hoverdict_upd_probe_" + std::to_string(platform::currentProcessId()));
    {
        std::ofstream ofs(probe, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return false;
        ofs << "ok";
        if (!ofs.good()) return false;
    }
    fs::remove(probe, ec);
    return true;
}

} // namespace

std::vector<std::string> ReleaseChangelogEntry::highlightsFor(UiLang lang) const {
    auto lookup = [&](const std::string& code) -> const std::vector<std::string>* {
        auto it = highlightsByLang.find(code);
        if (it != highlightsByLang.end() && !it->second.empty()) return &it->second;
        return nullptr;
    };

    const char* code = uiLanguageCode(lang);
    if (code) {
        if (const auto* exact = lookup(code)) return *exact;
    }
    if (lang == UiLang::ZhHant) {
        if (const auto* hans = lookup("zh-Hans")) return *hans;
    }
    if (const auto* en = lookup("en")) return *en;
    for (const auto& kv : highlightsByLang) {
        if (!kv.second.empty()) return kv.second;
    }
    return {};
}

std::vector<ReleaseChangelogEntry> parseReleasesJson(const std::string& jsonStr) {
    std::vector<ReleaseChangelogEntry> out;
    JsonValue root;
    if (!JsonValue::parse(jsonStr, root) || !root.isObject()) return out;
    parseReleaseArray(root.get("releases"), out);
    return out;
}

bool parseUpdateManifestJson(const std::string& jsonStr,
                             const std::string& platformId,
                             UpdateManifest& out,
                             std::string& outError) {
    out = {};
    outError.clear();
    JsonValue root;
    std::string parseErr;
    if (!JsonValue::parse(jsonStr, root, &parseErr) || !root.isObject()) {
        outError = "Invalid update manifest JSON" + (parseErr.empty() ? "" : (": " + parseErr));
        return false;
    }

    out.version = trimAscii(root.get("version").asString());
    SemVer sv = SemVer::parse(out.version);
    if (!sv.valid) {
        outError = "Invalid version in update manifest";
        return false;
    }
    out.version = sv.toString();
    out.tag = trimAscii(root.get("tag").asStringOr("v" + out.version));
    out.publishedAt = trimAscii(root.get("published_at").asString());
    out.releaseUrl = trimAscii(root.get("release_url").asString());
    if (out.releaseUrl.empty()) {
        out.releaseUrl = "https://github.com/" + appVersionInfo().githubRepo + "/releases/tag/" + out.tag;
    }

    const JsonValue& platforms = root.get("platforms");
    if (platforms.isObject() && !platformId.empty() && platforms.has(platformId)) {
        const JsonValue& plat = platforms.get(platformId);
        if (plat.isObject()) {
            parseAssetObject(plat.get("update"), out.updatePkg);
            parseAssetObject(plat.get("full"), out.fullPkg);
        }
    }

    parseReleaseArray(root.get("releases"), out.releases);
    return true;
}

std::vector<ReleaseChangelogEntry> selectChangelogsForDisplay(
    const std::vector<ReleaseChangelogEntry>& allReleases,
    const std::string& installedVersion,
    bool hasNewerUpdate) {
    std::vector<ReleaseChangelogEntry> result;
    if (allReleases.empty()) return result;

    SemVer cur = SemVer::parse(installedVersion);
    if (hasNewerUpdate && cur.valid) {
        for (const auto& r : allReleases) {
            SemVer rv = SemVer::parse(r.version);
            if (rv.valid && rv > cur) {
                result.push_back(r);
            }
        }
        if (!result.empty()) return result;
    }

    const size_t limit = std::min<size_t>(allReleases.size(), 3);
    result.assign(allReleases.begin(), allReleases.begin() + static_cast<ptrdiff_t>(limit));
    return result;
}

std::string formatLocalizedChangelogUtf8(const std::vector<ReleaseChangelogEntry>& entries,
                                         UiLang lang) {
    std::ostringstream oss;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (i > 0) oss << "\n\n";
        oss << "v" << entries[i].version;
        if (!entries[i].date.empty()) oss << "  \xC2\xB7  " << entries[i].date;
        auto lines = entries[i].highlightsFor(lang);
        for (const auto& line : lines) {
            oss << "\n\xE2\x80\xA2 " << line;
        }
    }
    return oss.str();
}

bool UpdateManager::isInstallTargetWritable() {
    std::string target = platform::getInstallTargetPathUtf8();
    if (target.empty()) return false;
    fs::path targetPath = fsPathFromUtf8(target);
#ifdef __APPLE__
    // Replacing an .app bundle requires write permission in its parent directory (e.g. /Applications).
    if (toLowerAscii(pathToUtf8(targetPath.extension())) == ".app") {
        return isDirectoryWritable(targetPath.parent_path());
    }
#endif
    return isDirectoryWritable(targetPath);
}

UpdateManager::UpdateManager() {
    const auto& info = appVersionInfo();
    state_.installedVersion = info.version;
    state_.releaseUrl = info.releasesPageUrl;
    state_.changelogs = selectChangelogsForDisplay(
        parseReleasesJson(embeddedReleasesJson()), info.version, false);
}

UpdateManager::~UpdateManager() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        shuttingDown_ = true;
    }
    cancelAndJoin();
}

void UpdateManager::setObserver(Observer cb) {
    std::lock_guard<std::mutex> lk(mu_);
    observer_ = std::move(cb);
}

uint64_t UpdateManager::addObserver(Observer cb) {
    if (!cb) return 0;
    std::lock_guard<std::mutex> lk(mu_);
    uint64_t id = ++nextObserverId_;
    extraObservers_.push_back({ id, std::move(cb) });
    return id;
}

void UpdateManager::removeObserver(uint64_t token) {
    if (token == 0) return;
    std::lock_guard<std::mutex> lk(mu_);
    for (size_t i = 0; i < extraObservers_.size(); ++i) {
        if (extraObservers_[i].first == token) {
            extraObservers_.erase(extraObservers_.begin() + static_cast<std::ptrdiff_t>(i));
            return;
        }
    }
}

UpdateSnapshot UpdateManager::snapshot() const {
    joinWorkerIfDone();
    std::lock_guard<std::mutex> lk(mu_);
    return state_;
}

bool UpdateManager::isBusy() const {
    joinWorkerIfDone();
    std::lock_guard<std::mutex> lk(mu_);
    return state_.busy;
}

void UpdateManager::cancelActive() {
    signalCancel(cancelFlag_);
}

void UpdateManager::cancelAndJoin() {
    cancelActive();
    std::thread t;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ++cancellingCount_;
        ++cancelEpoch_;
        cancelFlag_.store(true, std::memory_order_release);
        if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) {
            t = std::move(worker_);
        }
    }
    signalCancel(cancelFlag_);
    if (t.joinable()) t.join();
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (cancellingCount_ > 0) --cancellingCount_;
    }
}

void UpdateManager::notifyLocked(std::unique_lock<std::mutex>& lk) {
    UpdateSnapshot snap = state_;
    std::vector<Observer> cbs;
    cbs.reserve((observer_ ? 1 : 0) + extraObservers_.size());
    if (observer_) cbs.push_back(observer_);
    for (const auto& kv : extraObservers_) {
        if (kv.second) cbs.push_back(kv.second);
    }
    lk.unlock();
    for (auto& cb : cbs) {
        if (cb) cb(snap);
    }
}

void UpdateManager::joinWorkerIfDone() const {
    std::thread old;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!state_.busy && worker_.joinable() &&
            worker_.get_id() != std::this_thread::get_id()) {
            old = std::move(worker_);
        }
    }
    if (old.joinable()) old.join();
}

bool UpdateManager::checkForUpdatesAsync(bool silentIfOffline,
                                         const std::string& manifestUrlOverride) {
    joinWorkerIfDone();
    std::thread oldThread;
    uint64_t startEpoch = 0;
    {
        std::unique_lock<std::mutex> lk(mu_);
        if (shuttingDown_ || cancellingCount_ > 0 || state_.busy) return false;
        startEpoch = cancelEpoch_;
        if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) {
            oldThread = std::move(worker_);
        }
        cancelFlag_.store(false, std::memory_order_release);
        state_.busy = true;
        state_.phase = UpdatePhase::Checking;
        state_.error.clear();
        state_.downloadedBytes = 0;
        state_.totalBytes = 0;
        state_.bytesPerSec = 0.0;
        notifyLocked(lk);
    }
    if (oldThread.joinable()) oldThread.join();

    const std::string url = manifestUrlOverride.empty()
        ? appVersionInfo().manifestUrl : manifestUrlOverride;
    const std::string platId = appVersionInfo().platformId;
    const std::string curVerStr = appVersionInfo().version;

    std::unique_lock<std::mutex> spawnLk(mu_);
    if (shuttingDown_ || cancellingCount_ > 0 || cancelEpoch_ != startEpoch ||
        cancelFlag_.load(std::memory_order_acquire)) {
        state_.busy = false;
        state_.phase = state_.updateAvailable ? UpdatePhase::UpdateAvailable : UpdatePhase::Idle;
        notifyLocked(spawnLk);
        return false;
    }

    worker_ = std::thread([this, silentIfOffline, url, platId, curVerStr]() {
        HttpResponse resp = httpGet(url, "", 12000, &cancelFlag_);
        if (cancelFlag_.load(std::memory_order_acquire)) {
            std::unique_lock<std::mutex> lk(mu_);
            state_.busy = false;
            state_.phase = state_.updateAvailable ? UpdatePhase::UpdateAvailable : UpdatePhase::Idle;
            notifyLocked(lk);
            return;
        }

        if (!resp.ok()) {
            std::string err = resp.statusCode == 404
                ? "No published GitHub release found yet"
                : (!resp.error.empty() ? resp.error : ("HTTP " + std::to_string(resp.statusCode)));
            logWarn("Update check failed (" + url + "): " + err);
            std::unique_lock<std::mutex> lk(mu_);
            state_.busy = false;
            if (silentIfOffline) {
                state_.phase = UpdatePhase::Idle;
                state_.error.clear();
            } else {
                state_.phase = UpdatePhase::Error;
                state_.error = err;
            }
            notifyLocked(lk);
            return;
        }

        UpdateManifest manifest;
        std::string parseErr;
        if (!parseUpdateManifestJson(resp.body, platId, manifest, parseErr)) {
            logWarn("Update manifest parse failed: " + parseErr);
            std::unique_lock<std::mutex> lk(mu_);
            state_.busy = false;
            state_.phase = silentIfOffline ? UpdatePhase::Idle : UpdatePhase::Error;
            state_.error = silentIfOffline ? "" : parseErr;
            notifyLocked(lk);
            return;
        }

        SemVer curVer = SemVer::parse(curVerStr);
        SemVer remVer = SemVer::parse(manifest.version);
        const bool isNewer = (curVer.valid && remVer.valid && remVer > curVer);
        const bool canSelf = isNewer && manifest.updatePkg.valid() &&
                             !manifest.updatePkg.sha256.empty() &&
                             isInstallTargetWritable();

        std::vector<ReleaseChangelogEntry> displayNotes = manifest.releases.empty()
            ? selectChangelogsForDisplay(parseReleasesJson(embeddedReleasesJson()), curVerStr, false)
            : selectChangelogsForDisplay(manifest.releases, curVerStr, isNewer);

        std::unique_lock<std::mutex> lk(mu_);
        state_.busy = false;
        state_.checked = true;
        state_.updateAvailable = isNewer;
        state_.canSelfUpdate = canSelf;
        if (!isNewer || state_.latestVersion != manifest.version) {
            state_.readyToInstall = false;
            state_.stagedDirUtf8.clear();
        }
        state_.latestVersion = manifest.version;
        state_.publishedAt = manifest.publishedAt;
        state_.releaseUrl = manifest.releaseUrl;
        state_.updatePkg = manifest.updatePkg;
        state_.fullPkg = manifest.fullPkg;
        state_.changelogs = std::move(displayNotes);
        state_.error.clear();
        state_.phase = state_.readyToInstall ? UpdatePhase::ReadyToInstall
                     : (isNewer ? UpdatePhase::UpdateAvailable : UpdatePhase::UpToDate);
        logInfo("Update check complete: installed=v" + curVerStr + ", latest=v" + manifest.version +
                (isNewer ? " (update available)" : " (up to date)"));
        notifyLocked(lk);
    });
    return true;
}

bool UpdateManager::startDownloadAndStageUpdate() {
    joinWorkerIfDone();
    UpdatePackageAsset pkg;
    std::string targetVer;
    std::thread oldThread;
    uint64_t startEpoch = 0;
    {
        std::unique_lock<std::mutex> lk(mu_);
        if (shuttingDown_ || cancellingCount_ > 0 ||
            state_.busy || !state_.updateAvailable || !state_.updatePkg.valid()) {
            return false;
        }
        startEpoch = cancelEpoch_;
        if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) {
            oldThread = std::move(worker_);
        }
        pkg = state_.updatePkg;
        targetVer = state_.latestVersion;
        cancelFlag_.store(false, std::memory_order_release);
        state_.busy = true;
        state_.readyToInstall = false;
        state_.stagedDirUtf8.clear();
        state_.phase = UpdatePhase::Downloading;
        state_.error.clear();
        state_.downloadedBytes = 0;
        state_.totalBytes = pkg.sizeBytes;
        state_.bytesPerSec = 0.0;
        notifyLocked(lk);
    }
    if (oldThread.joinable()) oldThread.join();

    std::unique_lock<std::mutex> spawnLk(mu_);
    if (shuttingDown_ || cancellingCount_ > 0 || cancelEpoch_ != startEpoch ||
        cancelFlag_.load(std::memory_order_acquire)) {
        state_.busy = false;
        state_.phase = UpdatePhase::UpdateAvailable;
        notifyLocked(spawnLk);
        return false;
    }

    worker_ = std::thread([this, pkg, targetVer]() {
        auto failWith = [&](const std::string& msg, bool cancelled) {
            std::unique_lock<std::mutex> lk(mu_);
            state_.busy = false;
            state_.readyToInstall = false;
            state_.bytesPerSec = 0.0;
            if (cancelled) {
                state_.phase = UpdatePhase::UpdateAvailable;
                state_.error.clear();
            } else {
                state_.phase = UpdatePhase::Error;
                state_.error = msg;
            }
            notifyLocked(lk);
        };

        std::error_code ec;
        fs::path verDir = fsPathFromUtf8(platform::getAppCacheDirUtf8()) / "updates" / ("v" + targetVer);
        fs::path archivePath = verDir / ("update." + (pkg.format.empty() ? "tar.gz" : pkg.format));
        fs::path stagedDir = verDir / "staged";
        fs::create_directories(verDir, ec);
        fs::remove_all(stagedDir, ec);
        fs::create_directories(stagedDir, ec);

        auto dl = httpDownloadFile(
            pkg.url,
            pathToWide(archivePath),
            "",
            [&](uint64_t done, uint64_t total, double bps) {
                std::unique_lock<std::mutex> lk(mu_);
                state_.downloadedBytes = done;
                if (total > 0) state_.totalBytes = total;
                state_.bytesPerSec = bps;
                notifyLocked(lk);
            },
            &cancelFlag_,
            true);

        if (!dl.ok) {
            fs::remove(archivePath, ec);
            failWith(dl.error.empty() ? "Download failed" : dl.error,
                     dl.cancelled || cancelFlag_.load(std::memory_order_acquire));
            return;
        }

        // Verify SHA-256 digest before extracting
        {
            std::unique_lock<std::mutex> lk(mu_);
            state_.phase = UpdatePhase::Verifying;
            state_.bytesPerSec = 0.0;
            notifyLocked(lk);
        }

        std::string actualSha;
        if (!sha256FileUtf8(pathToUtf8(archivePath), actualSha)) {
            fs::remove(archivePath, ec);
            failWith("Failed to read downloaded update archive for checksum verification", false);
            return;
        }
        if (pkg.sha256.empty() || toLowerAscii(actualSha) != toLowerAscii(pkg.sha256)) {
            fs::remove(archivePath, ec);
            logWarn("Update SHA-256 mismatch: expected=" + pkg.sha256 + " actual=" + actualSha);
            failWith("Checksum verification failed (SHA-256 mismatch)", false);
            return;
        }

        // Extract minimal update package
        {
            std::unique_lock<std::mutex> lk(mu_);
            state_.phase = UpdatePhase::Extracting;
            notifyLocked(lk);
        }

        std::string tarErr;
        if (!platform::extractTarArchive(pathToUtf8(archivePath), pathToUtf8(stagedDir), &cancelFlag_, tarErr)) {
            fs::remove(archivePath, ec);
            fs::remove_all(stagedDir, ec);
            failWith("Failed to extract update package: " + tarErr,
                     cancelFlag_.load(std::memory_order_acquire));
            return;
        }
        fs::remove(archivePath, ec);

        if (!verifyStagedPayloadExists(stagedDir)) {
            fs::remove_all(stagedDir, ec);
            failWith("Update archive is missing expected application binary", false);
            return;
        }

        std::unique_lock<std::mutex> lk(mu_);
        state_.busy = false;
        state_.readyToInstall = true;
        state_.stagedDirUtf8 = pathToUtf8(stagedDir);
        state_.phase = UpdatePhase::ReadyToInstall;
        state_.error.clear();
        logInfo("Staged verified update v" + targetVer + " in " + state_.stagedDirUtf8);
        notifyLocked(lk);
    });
    return true;
}

bool UpdateManager::launchStagedUpdateInstaller(std::string& outError) const {
    outError.clear();
    std::string stagedDir;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!state_.readyToInstall || state_.stagedDirUtf8.empty()) {
            outError = "No staged update ready to install";
            return false;
        }
        stagedDir = state_.stagedDirUtf8;
    }
    const std::string target = platform::getInstallTargetPathUtf8();
    const std::string relaunch = platform::getCurrentExePathUtf8();
    logInfo("Launching detached self-updater: staged=" + stagedDir + " target=" + target);
    return platform::launchDetachedSelfUpdate(stagedDir, target, relaunch, outError);
}

} // namespace hoverdict
