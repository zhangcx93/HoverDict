#include "dict/dict_downloader.h"
#include "dict/dict_codec.h"
#include "ai/http_client.h"
#include "common/fs_utils.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/mapped_file.h"
#include "platform/platform.h"
#include "platform/process.h"

#include <filesystem>
#include <fstream>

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

bool extractFileByExtFromZip(const std::wstring& zipPath,
                             const std::string& targetExtLow,
                             const std::wstring& outFilePath,
                             const std::atomic<bool>* cancelFlag,
                             std::string& outError) {
    platform::MappedFile mf;
    if (!mf.open(wideToUtf8(zipPath)) || mf.size() < 22) {
        outError = "Cannot open downloaded ZIP archive";
        return false;
    }
    const uint8_t* data = mf.data();
    const size_t len = static_cast<size_t>(mf.size());

    // Locate End of Central Directory (EOCD, signature 0x06054B50) near end of file
    const size_t minEocd = (len > 65557) ? (len - 65557) : 0;
    size_t eocdPos = std::string::npos;
    for (size_t p = len - 22; ; --p) {
        if (readLE32(data + p) == 0x06054B50u) {
            const uint16_t commentLen = readLE16(data + p + 20);
            if (p + 22 + commentLen <= len) { eocdPos = p; break; }
        }
        if (p == minEocd) break;
    }
    if (eocdPos == std::string::npos) {
        outError = "Invalid ZIP archive (missing central directory)";
        return false;
    }

    const uint16_t totalEntries = readLE16(data + eocdPos + 10);
    const uint32_t cdSize = readLE32(data + eocdPos + 12);
    const uint32_t cdOffset = readLE32(data + eocdPos + 16);
    if (static_cast<uint64_t>(cdOffset) + cdSize > eocdPos) {
        outError = "Corrupt ZIP central directory bounds";
        return false;
    }

    size_t cdPos = cdOffset;
    const size_t cdEnd = cdOffset + cdSize;
    for (uint16_t ei = 0; ei < totalEntries && cdPos + 46 <= cdEnd; ++ei) {
        if (readLE32(data + cdPos) != 0x02014B50u) break;
        const uint16_t method = readLE16(data + cdPos + 10);
        const uint32_t compSize = readLE32(data + cdPos + 20);
        const uint32_t uncompSize = readLE32(data + cdPos + 24);
        const uint16_t nameLen = readLE16(data + cdPos + 28);
        const uint16_t extraLen = readLE16(data + cdPos + 30);
        const uint16_t commentLen = readLE16(data + cdPos + 32);
        const uint32_t localOff = readLE32(data + cdPos + 42);
        if (cdPos + 46 + nameLen + extraLen + commentLen > cdEnd) break;

        std::string entryName(reinterpret_cast<const char*>(data + cdPos + 46), nameLen);
        cdPos += 46 + nameLen + extraLen + commentLen;

        std::replace(entryName.begin(), entryName.end(), '\\', '/');
        std::string nameLow = toLowerAscii(entryName);
        if (nameLow.find("__macosx/") != std::string::npos) continue;
        const size_t slash = nameLow.rfind('/');
        const std::string baseLow = (slash == std::string::npos) ? nameLow : nameLow.substr(slash + 1);
        if (baseLow.rfind("._", 0) == 0) continue;
        if (baseLow.size() <= targetExtLow.size() ||
            baseLow.compare(baseLow.size() - targetExtLow.size(), targetExtLow.size(), targetExtLow) != 0) {
            continue;
        }

        if (static_cast<uint64_t>(localOff) + 30 > len || readLE32(data + localOff) != 0x04034B50u) {
            outError = "Corrupt ZIP local file header";
            return false;
        }
        const uint16_t lNameLen = readLE16(data + localOff + 26);
        const uint16_t lExtraLen = readLE16(data + localOff + 28);
        const uint64_t payloadOff = static_cast<uint64_t>(localOff) + 30 + lNameLen + lExtraLen;
        if (payloadOff + compSize > len) {
            outError = "Truncated ZIP entry payload";
            return false;
        }

        const std::wstring tmpOut = outFilePath + L".part";
        std::ofstream ofs(fsPathFromWide(tmpOut), std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            outError = "Cannot create destination dictionary file";
            return false;
        }

        const uint8_t* src = data + payloadOff;
        uint64_t written = 0;
        bool ok = false;
        if (method == 0) {
            size_t rem = compSize, off = 0;
            ok = true;
            while (rem > 0) {
                if (cancelFlag && cancelFlag->load()) { ok = false; outError = "Cancelled"; break; }
                const size_t chunk = std::min<size_t>(rem, 65536);
                ofs.write(reinterpret_cast<const char*>(src + off), static_cast<std::streamsize>(chunk));
                if (!ofs.good()) { ok = false; outError = "Disk write error while extracting dictionary"; break; }
                off += chunk;
                rem -= chunk;
                written += chunk;
            }
        } else if (method == 8) {
            mz_stream strm{};
            if (mz_inflateInit2(&strm, -MZ_DEFAULT_WINDOW_BITS) != MZ_OK) {
                ofs.close();
                removeFileIfExistsW(tmpOut);
                outError = "ZIP deflate init failed";
                return false;
            }
            strm.next_in = src;
            strm.avail_in = compSize;
            uint8_t outBuf[65536];
            int ret = MZ_OK;
            while (ret == MZ_OK) {
                if (cancelFlag && cancelFlag->load()) { outError = "Cancelled"; break; }
                strm.next_out = outBuf;
                strm.avail_out = sizeof(outBuf);
                ret = mz_inflate(&strm, MZ_NO_FLUSH);
                const size_t have = sizeof(outBuf) - strm.avail_out;
                if (have > 0) {
                    ofs.write(reinterpret_cast<const char*>(outBuf), static_cast<std::streamsize>(have));
                    if (!ofs.good()) { outError = "Disk write error while extracting dictionary"; ret = MZ_DATA_ERROR; break; }
                    written += have;
                }
            }
            mz_inflateEnd(&strm);
            ok = (ret == MZ_STREAM_END && written == uncompSize);
            if (!ok && outError.empty()) outError = "Corrupt deflate stream inside ZIP archive";
        } else {
            outError = "Unsupported ZIP compression method (" + std::to_string(method) + ")";
        }

        ofs.close();
        mf.close();
        if (!ok) {
            removeFileIfExistsW(tmpOut);
            return false;
        }
        std::error_code ec;
        fs::remove(fsPathFromWide(outFilePath), ec);
        fs::rename(fsPathFromWide(tmpOut), fsPathFromWide(outFilePath), ec);
        if (ec) {
            removeFileIfExistsW(tmpOut);
            outError = "Cannot finalize extracted dictionary file";
            return false;
        }
        return true;
    }

    outError = "No " + targetExtLow + " dictionary file found inside ZIP archive";
    return false;
}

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
    if (spec.kind == OfficialDictKind::MdxZip) {
        fs::path fname = fsPathFromUtf8(spec.installedHintRelPath).filename();
        if (fname.empty()) fname = fsPathFromUtf8(spec.id + ".mdx");
        fs::path p = base / fname;
        return (fs::is_regular_file(p, ec) && fs::file_size(p, ec) > 64)
            ? toStoredPathUtf8(pathToWide(p)) : std::string{};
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
            } else if (spec.kind == OfficialDictKind::MdxZip) {
                slot_.update([&](DictDownloadSnapshot& s) {
                    s.stageText = "Extracting " + spec.displayName + "...";
                });
                fs::path fname = fsPathFromUtf8(spec.installedHintRelPath).filename();
                if (fname.empty()) fname = fsPathFromUtf8(spec.id + ".mdx");
                finalAbsPath = pathToWide(dir / fname);
                ok = extractFileByExtFromZip(tmpFile, ".mdx", finalAbsPath, &cancelFlag, err);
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
