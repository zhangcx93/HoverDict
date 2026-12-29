#pragma once

#include "common/types.h"
#include "dict/dict_codec.h"

#include <memory>
#include <string>
#include <vector>

namespace hoverdict {

// Virtual dictionary path tokens representing the host OS built-in dictionaries (macOS DictionaryServices):
// - Umbrella token: "system:macos" (all active OS dictionaries)
// - Individual dictionary token: "system:macos:<bundle-identifier>" (e.g. "system:macos:com.apple.dictionary.zh_CN-en.OCD")
inline constexpr const char* kMacSystemDictToken  = "system:macos";
inline constexpr const char* kMacSystemDictPrefix = "system:macos:";

inline bool isMacSystemDictUmbrellaToken(const std::string& path) {
    return path == kMacSystemDictToken;
}

inline bool isMacSystemDictItemToken(const std::string& path) {
    return path.size() > 13 && path.compare(0, 13, kMacSystemDictPrefix) == 0;
}

inline bool isMacSystemDictToken(const std::string& path) {
    return isMacSystemDictUmbrellaToken(path) || isMacSystemDictItemToken(path);
}

inline std::string extractMacSystemDictId(const std::string& path) {
    return isMacSystemDictItemToken(path) ? path.substr(13) : std::string{};
}

inline std::string makeMacSystemDictToken(const std::string& dictId) {
    return dictId.empty() ? std::string(kMacSystemDictToken) : (std::string(kMacSystemDictPrefix) + dictId);
}

struct SystemDictInfo {
    std::string id;          // e.g. "com.apple.dictionary.zh_CN-en.OCD"
    std::string token;       // e.g. "system:macos:com.apple.dictionary.zh_CN-en.OCD"
    std::string displayName; // e.g. "牛津英汉汉英词典", "Oxford Dictionary of English"
    std::string shortName;   // e.g. "简体中文-英文", "英式英文"
    bool activeInOs = false; // Enabled in macOS Dictionary.app
};

// Parses raw plain-text output from macOS DictionaryServices into a structured HoverDict DictEntry
// containing both concise senses and complete untruncated fullSections.
// Pure cross-platform helper so it can be unit-tested on all platforms.
bool parseMacSystemDictDefinition(const std::string& queriedWord,
                                  const std::string& rawText,
                                  const std::string& accent,
                                  DictEntry& out,
                                  const std::string& sourceName = "macOS Dictionary");

// Merges an additional homograph or base-lemma record from the same macOS dictionary into `dst`,
// placing primary POS sections ahead of appendices so collapsed sense-reels and AI sense matching
// cover all homographs (e.g. bank 1 + bank 2, present 1 + present 2, 行 háng + 行 xíng).
void mergeMacSystemDictHomograph(DictEntry& dst, DictEntry&& extra, bool extraMatchesExactQuery = false);

// Creates a reader backed by macOS CoreServices DictionaryServices.
// When `specificDictId` is non-empty, binds strictly to that single macOS dictionary;
// when empty, queries all active OS dictionaries. Returns nullptr on non-macOS platforms.
std::unique_ptr<IDictReader> createSystemDictReader(const std::string& accent = "us",
                                                    const std::string& specificDictId = {});

bool isSystemDictAvailable();

// Returns all locally installed macOS dictionaries on disk (active Dictionary.app ones first).
std::vector<SystemDictInfo> listInstalledSystemDictionaries();

// Returns the active offline system dictionaries enabled in macOS Dictionary.app.
std::vector<SystemDictInfo> listActiveSystemDictionaries();

// Returns the display names of active offline system dictionaries. Empty on non-macOS platforms.
std::vector<std::string> listActiveSystemDictionaryNames();

// Upgrades legacy umbrella `useSystemDictionary` / `"system:macos"` config state into explicit per-dictionary
// `"system:macos:<id>"` entries in `cfg.dictionaries`, and keeps `cfg.useSystemDictionary` synchronized.
void normalizeSystemDictionariesInConfig(AppConfig& cfg);

} // namespace hoverdict
