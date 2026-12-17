#include "dict/dict_downloader.h"
#include "dict/dict_codec.h"
#include "ai/http_client.h"
#include "common/fs_utils.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"
#include "platform/process.h"

#include <filesystem>

namespace fs = std::filesystem;

namespace hoverdict {

namespace {

std::wstring findFirstIfoInDir(const fs::path& root) {
    std::error_code ec;
    if (!fs::exists(root, ec)) return {};
    for (auto it = fs::recursive_directory_iterator(root, ec);
         !ec && it != fs::recursive_directory_iterator(); ++it) {
        if (it->is_regular_file(ec) &&
            toLowerAscii(pathToUtf8(it->path().extension())) == ".ifo") {
            return pathToWide(it->path());
        }
    }
    return {};
}

} // namespace

DictDownloader::DictDownloader(std::wstring dictsDir)
    : dictsDirOverride_(std::move(dictsDir)) {}

DictDownloader::~DictDownloader() {
    slot_.cancelAndJoin();
}

std::wstring DictDownloader::dictsDir() const {
    if (!dictsDirOverride_.empty()) return dictsDirOverride_;
    return pathToWide((fsPathFromUtf8(platform::getUserDataDirUtf8()) / "dicts").make_preferred());
}

std::string DictDownloader::findInstalledPath(const OfficialDictSpec& spec) const {
    std::error_code ec;
    fs::path base = fsPathFromWide(dictsDir());
    auto checkHdict = [&](const char* file) -> std::string {
        fs::path p = base / file;
        return (fs::is_regular_file(p, ec) && fs::file_size(p, ec) > 1024)
            ? toStoredPathUtf8(pathToWide(p)) : std::string{};
    };
    if (spec.kind == OfficialDictKind::EcdictCompact || spec.kind == OfficialDictKind::EcdictFull) {
        return checkHdict("ecdict.hdict");
    }
    if (spec.kind == OfficialDictKind::CcCedictGzip) return checkHdict("cedict.hdict");
    if (spec.kind == OfficialDictKind::FreeDictTarXz) {
        std::wstring ifo = findFirstIfoInDir(base / fsPathFromUtf8(spec.id));
        return ifo.empty() ? std::string{} : toStoredPathUtf8(ifo);
    }
    return {};
}

void DictDownloader::setProgressObserver(ProgressObserver onUpdate) { slot_.setObserver(std::move(onUpdate)); }
uint64_t DictDownloader::addProgressObserver(ProgressObserver onUpdate) { return slot_.addObserver(std::move(onUpdate)); }
void DictDownloader::removeProgressObserver(uint64_t token) { slot_.removeObserver(token); }
void DictDownloader::cancelDownload() { slot_.requestCancel(); }
void DictDownloader::cancelAndJoin() { slot_.cancelAndJoin(); }
DictDownloadSnapshot DictDownloader::downloadState() const { return slot_.snapshot(); }
bool DictDownloader::isDownloading() const { return slot_.isActive(); }

bool DictDownloader::startDownload(const OfficialDictSpec& spec, ProgressObserver onUpdate) {
    return slot_.start(
        std::move(onUpdate),
        [&](DictDownloadSnapshot& s) {
            s.dictId = spec.id;
            s.displayName = spec.displayName;
            s.totalBytes = spec.approxDownloadBytes;
            s.stageText = "Downloading " + spec.displayName + "...";
        },
        [this, spec](std::atomic<bool>& cancelFlag) {
            auto finishFail = [&](bool cancelled, const std::string& msg) {
                slot_.update([&](DictDownloadSnapshot& s) {
                    s.active = false; s.finished = true; s.ok = false;
                    s.cancelled = cancelled;
                    s.error = cancelled ? "Cancelled" : msg;
                    s.stageText = s.error;
                });
            };

            std::error_code ec;
            fs::path dir = fsPathFromWide(dictsDir());
            fs::create_directories(dir, ec);
            std::wstring tmpFile = pathToWide(dir / (spec.id + ".download.tmp"));

            auto dlRes = httpDownloadFile(
                spec.url, tmpFile, "",
                [&](uint64_t done, uint64_t total, double bps) {
                    slot_.update([&](DictDownloadSnapshot& s) {
                        s.downloadedBytes = done;
                        if (total > 0) s.totalBytes = total;
                        s.bytesPerSec = bps;
                    });
                },
                &cancelFlag, true);

            if (!dlRes.ok) {
                removeFileIfExistsW(tmpFile);
                finishFail(dlRes.cancelled || cancelFlag.load(), dlRes.error);
                return;
            }

            slot_.update([&](DictDownloadSnapshot& s) {
                s.stageText = "Indexing " + spec.displayName + "...";
                s.bytesPerSec = 0.0;
            });

            bool ok = false;
            std::string err;
            std::wstring finalAbsPath;
            if (spec.kind == OfficialDictKind::EcdictCompact || spec.kind == OfficialDictKind::EcdictFull) {
                finalAbsPath = pathToWide(dir / "ecdict.hdict");
                ok = buildHdictFromEcdictCsv(tmpFile, finalAbsPath,
                                             spec.kind == OfficialDictKind::EcdictCompact, &cancelFlag, err);
            } else if (spec.kind == OfficialDictKind::CcCedictGzip) {
                std::vector<uint8_t> gz, raw;
                if (!readFileBytesW(tmpFile, gz)) {
                    err = "Cannot read downloaded CC-CEDICT archive";
                } else if (inflateGzipRaw(gz.data(), gz.size(), raw, &err)) {
                    std::string text(reinterpret_cast<const char*>(raw.data()), raw.size());
                    finalAbsPath = pathToWide(dir / "cedict.hdict");
                    ok = buildHdictFromCedictText(text, finalAbsPath, &cancelFlag, err);
                }
            } else if (spec.kind == OfficialDictKind::FreeDictTarXz) {
                fs::path extractDir = dir / fsPathFromUtf8(spec.id);
                fs::create_directories(extractDir, ec);
                if (platform::extractTarArchive(wideToUtf8(tmpFile), pathToUtf8(extractDir), &cancelFlag, err)) {
                    finalAbsPath = findFirstIfoInDir(extractDir);
                    ok = !finalAbsPath.empty();
                    if (!ok) err = "No StarDict .ifo file found in extracted archive";
                }
            }

            removeFileIfExistsW(tmpFile);
            if (ok) {
                std::string stored = toStoredPathUtf8(finalAbsPath);
                logInfo("Dictionary installed: " + spec.displayName + " -> " + stored);
                slot_.update([&](DictDownloadSnapshot& s) {
                    s.active = false; s.finished = true; s.ok = true; s.cancelled = false;
                    s.installedPath = stored;
                    s.stageText = "Installed: " + spec.displayName;
                });
            } else {
                finishFail(cancelFlag.load(), err);
            }
        });
}

} // namespace hoverdict
