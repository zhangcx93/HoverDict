#pragma once

#include "dict/dict_codec.h"

#include <memory>
#include <string>
#include <vector>

namespace hoverdict {

// Virtual dictionary path token representing the host OS built-in dictionary (macOS DictionaryServices).
inline constexpr const char* kMacSystemDictToken = "system:macos";

inline bool isMacSystemDictToken(const std::string& path) {
    return path == kMacSystemDictToken;
}

// Parses raw plain-text output from macOS DictionaryServices (DCSCopyTextDefinition)
// into a structured HoverDict DictEntry containing both concise senses and complete
// untruncated fullSections (all senses, examples, collocations, PHRASES, DERIVATIVES, ORIGIN).
// Pure cross-platform helper so it can be unit-tested on all platforms.
bool parseMacSystemDictDefinition(const std::string& queriedWord,
                                  const std::string& rawText,
                                  const std::string& accent,
                                  DictEntry& out,
                                  const std::string& sourceName = "macOS Dictionary");

// Creates a reader backed by macOS CoreServices DictionaryServices (all active OS dictionaries).
// Returns nullptr on platforms without a built-in system dictionary API.
std::unique_ptr<IDictReader> createSystemDictReader(const std::string& accent = "us");

bool isSystemDictAvailable();

// Returns the display names of active offline system dictionaries (e.g. "牛津英汉汉英词典",
// "Oxford Dictionary of English", "Apple Dictionary"). Empty on non-macOS platforms.
std::vector<std::string> listActiveSystemDictionaryNames();

} // namespace hoverdict
