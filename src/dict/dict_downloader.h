#pragma once

#include "common/async_download.h"
#include "common/types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace hoverdict {

enum class OfficialDictKind {
    EcdictCompact = 0,
    EcdictFull = 1,
    CcCedictGzip = 2,
    FreeDictTarXz = 3,
    MdxZip = 4
};

struct OfficialDictSpec {
    std::string id;
    std::string displayName;
    std::string sourceLang;          // "en", "zh", "tr", ...
    std::string targetLang;          // "zh", "en", "tr", ...
    std::string altTargetLang;       // optional secondary target (e.g. "en" for ECDICT EN->ZH/EN)
    std::string approxEntriesLabel;  // e.g. "~100k words"
    uint32_t approxHeadwords = 0;    // numeric estimate for sorting richest dicts first
    uint64_t approxDownloadBytes = 0;
    std::string url;
    std::string installedHintRelPath; // e.g. "dicts/ecdict.hdict" or folder prefix "dicts/freedict-eng-tur"
    OfficialDictKind kind = OfficialDictKind::EcdictCompact;
    std::string summary;
};

struct DictDownloadSnapshot {
    bool active = false;
    bool finished = false;
    bool ok = false;
    bool cancelled = false;
    std::string dictId;
    std::string displayName;
    std::string stageText;
    std::string installedPath;       // Relative to exe dir when under dicts/
    std::string error;
    uint64_t downloadedBytes = 0;
    uint64_t totalBytes = 0;
    double bytesPerSec = 0.0;
};

struct HdictRawEntry {
    std::string key;       // UTF-8 lowercase lookup key
    std::string headword;
    std::string phonetic;
    std::string tags;
    std::string lemma;
    std::string zh;
    std::string en;
};

// Built-in curated open-source offline dictionary catalog (instant, works offline)
const std::vector<OfficialDictSpec>& getOfficialDictCatalog();
const OfficialDictSpec* findOfficialDictById(const std::string& id);

// Live FreeDict catalog index (320+ bilingual StarDict pairs merged with ECDICT & CC-CEDICT, cached per session)
std::string iso639_3ToShortCode(const std::string& code3);
std::string targetLanguageNameToShortCode(const std::string& targetLanguage);
bool parseFreeDictDatabaseJson(const std::string& jsonText, std::vector<OfficialDictSpec>& outSpecs);
bool fetchLiveFreeDictCatalog(std::vector<OfficialDictSpec>& outMergedCatalog,
                              std::string& outError,
                              const std::atomic<bool>* cancelFlag = nullptr);

// Filtering & language list helpers for the Source x Target dictionary selector popup
std::vector<std::string> collectDictCatalogLanguages(const std::vector<OfficialDictSpec>& catalog,
                                                     bool isSource);
std::vector<OfficialDictSpec> filterDictCatalog(const std::vector<OfficialDictSpec>& catalog,
                                                const std::string& sourceFilter,
                                                const std::string& targetFilter,
                                                const std::string& searchQuery = {});

// Returns catalog IDs sorted so dictionaries matching the user's selected source/target languages appear first.
std::vector<std::string> recommendedDictIdsForConfig(const std::vector<std::string>& sourceLanguages,
                                                     const std::string& targetLanguage);

// Pure-C++ dictionary builders & gzip helper (exposed for unit testing)
bool writeHdictFile(const std::wstring& outPath,
                    const std::string& dictName,
                    std::vector<HdictRawEntry> entries,
                    std::string& outError);

bool buildHdictFromEcdictCsv(const std::wstring& csvPath,
                             const std::wstring& outHdictPath,
                             bool compact,
                             const std::atomic<bool>* cancelFlag,
                             std::string& outError);

bool buildHdictFromCedictText(const std::string& utf8Text,
                              const std::wstring& outHdictPath,
                              const std::atomic<bool>* cancelFlag,
                              std::string& outError);

// Pure-C++ streaming ZIP single-file extractor (extracts the first entry ending in `targetExtLow`, e.g. ".mdx").
bool extractFileByExtFromZip(const std::wstring& zipPath,
                             const std::string& targetExtLow,
                             const std::wstring& outFilePath,
                             const std::atomic<bool>* cancelFlag,
                             std::string& outError);

class DictDownloader {
public:
    using ProgressObserver = std::function<void(const DictDownloadSnapshot&)>;

    explicit DictDownloader(std::wstring dictsDir = {});
    ~DictDownloader();

    DictDownloader(const DictDownloader&) = delete;
    DictDownloader& operator=(const DictDownloader&) = delete;

    std::wstring dictsDir() const;

    // Checks if a catalog dictionary already exists on disk and returns its stored relative path if so.
    std::string findInstalledPath(const OfficialDictSpec& spec) const;

    bool startDownload(const OfficialDictSpec& spec, ProgressObserver onUpdate = nullptr);
    void setProgressObserver(ProgressObserver onUpdate);
    uint64_t addProgressObserver(ProgressObserver onUpdate);
    void removeProgressObserver(uint64_t token);
    void cancelDownload();
    void cancelAndJoin();
    DictDownloadSnapshot downloadState() const;
    bool isDownloading() const;

private:
    std::wstring dictsDirOverride_;
    AsyncDownloadSlot<DictDownloadSnapshot> slot_;
};

} // namespace hoverdict
