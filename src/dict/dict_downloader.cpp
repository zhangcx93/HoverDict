#include "dict/dict_downloader.h"
#include "dict/dict_codec.h"
#include "ai/http_client.h"
#include "common/fs_utils.h"
#include "common/log.h"
#include "common/utf8.h"

#include <windows.h>
#include <filesystem>

namespace fs = std::filesystem;

namespace hoverdict {

namespace {

bool runHiddenProcessWait(const std::wstring& cmdLine, const std::wstring& workDir,
                          const std::atomic<bool>* cancelFlag, std::string& outError) {
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmdLine;
    if (!CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr,
                        workDir.empty() ? nullptr : workDir.c_str(), &si, &pi)) {
        outError = "Failed to launch tar.exe (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    while (WaitForSingleObject(pi.hProcess, 100) != WAIT_OBJECT_0) {
        if (cancelFlag && cancelFlag->load()) {
            TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            outError = "Cancelled";
            return false;
        }
    }
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (exitCode != 0) {
        outError = "Archive extraction failed (exit code " + std::to_string(exitCode) + ")";
        return false;
    }
    return true;
}

std::wstring findFirstIfoInDir(const fs::path& root) {
    std::error_code ec;
    if (!fs::exists(root, ec)) return {};
    for (auto it = fs::recursive_directory_iterator(root, ec);
         !ec && it != fs::recursive_directory_iterator(); ++it) {
        if (it->is_regular_file(ec) &&
            toLowerAscii(wideToUtf8(it->path().extension().wstring())) == ".ifo") {
            return it->path().wstring();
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
    return (fs::path(getExeDirW()) / L"dicts").wstring();
}

std::string DictDownloader::findInstalledPath(const OfficialDictSpec& spec) const {
    std::error_code ec;
    fs::path base = dictsDir();
    auto checkHdict = [&](const wchar_t* file) -> std::string {
        fs::path p = base / file;
        return (fs::is_regular_file(p, ec) && fs::file_size(p, ec) > 1024)
            ? toStoredPathUtf8(p.wstring()) : std::string{};
    };
    if (spec.kind == OfficialDictKind::EcdictCompact || spec.kind == OfficialDictKind::EcdictFull) {
        return checkHdict(L"ecdict.hdict");
    }
    if (spec.kind == OfficialDictKind::CcCedictGzip) return checkHdict(L"cedict.hdict");
    if (spec.kind == OfficialDictKind::FreeDictTarXz) {
        std::wstring ifo = findFirstIfoInDir(base / utf8ToWide(spec.id));
        return ifo.empty() ? std::string{} : toStoredPathUtf8(ifo);
    }
    return {};
}

void DictDownloader::setProgressObserver(ProgressObserver onUpdate) { slot_.setObserver(std::move(onUpdate)); }
void DictDownloader::cancelDownload() { slot_.requestCancel(); }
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
            fs::path dir(dictsDir());
            fs::create_directories(dir, ec);
            std::wstring tmpFile = (dir / (utf8ToWide(spec.id) + L".download.tmp")).wstring();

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
                DeleteFileW(tmpFile.c_str());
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
                finalAbsPath = (dir / L"ecdict.hdict").wstring();
                ok = buildHdictFromEcdictCsv(tmpFile, finalAbsPath,
                                             spec.kind == OfficialDictKind::EcdictCompact, &cancelFlag, err);
            } else if (spec.kind == OfficialDictKind::CcCedictGzip) {
                std::vector<uint8_t> gz;
                std::string text;
                if (!readFileBytesW(tmpFile, gz)) {
                    err = "Cannot read downloaded CC-CEDICT archive";
                } else if (decompressGzipBuffer(gz, text, err)) {
                    finalAbsPath = (dir / L"cedict.hdict").wstring();
                    ok = buildHdictFromCedictText(text, finalAbsPath, &cancelFlag, err);
                }
            } else if (spec.kind == OfficialDictKind::FreeDictTarXz) {
                fs::path extractDir = dir / utf8ToWide(spec.id);
                fs::create_directories(extractDir, ec);
                std::wstring cmd = L"tar.exe -xf \"" + tmpFile + L"\" -C \"" + extractDir.wstring() + L"\"";
                if (runHiddenProcessWait(cmd, dir.wstring(), &cancelFlag, err)) {
                    finalAbsPath = findFirstIfoInDir(extractDir);
                    ok = !finalAbsPath.empty();
                    if (!ok) err = "No StarDict .ifo file found in extracted archive";
                }
            }

            DeleteFileW(tmpFile.c_str());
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
