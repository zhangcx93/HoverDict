#include "dict/system_dict.h"
#include "common/utf8.h"
#include "platform/platform.h"

#import <CoreServices/CoreServices.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <dlfcn.h>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace hoverdict {

namespace {

// Dynamic bindings to CoreServices DictionaryServices active-dictionary enumeration symbols
// exported in CoreServices.framework (with graceful fallback to DCSCopyTextDefinition(nullptr, ...)).
struct DcsApi {
    using CopyActiveFn   = CFArrayRef (*)(CFDictionaryRef);
    using GetNameFn      = CFStringRef (*)(DCSDictionaryRef);
    using GetShortNameFn = CFStringRef (*)(DCSDictionaryRef);
    using IsNetworkFn    = Boolean (*)(DCSDictionaryRef);

    CopyActiveFn   copyActive   = nullptr;
    GetNameFn      getName      = nullptr;
    GetShortNameFn getShortName = nullptr;
    IsNetworkFn    isNetwork    = nullptr;

    DcsApi() {
        copyActive   = reinterpret_cast<CopyActiveFn>(dlsym(RTLD_DEFAULT, "DCSCopyActiveDictionaries"));
        getName      = reinterpret_cast<GetNameFn>(dlsym(RTLD_DEFAULT, "DCSDictionaryGetName"));
        getShortName = reinterpret_cast<GetShortNameFn>(dlsym(RTLD_DEFAULT, "DCSDictionaryGetShortName"));
        isNetwork    = reinterpret_cast<IsNetworkFn>(dlsym(RTLD_DEFAULT, "DCSDictionaryIsNetworkService"));
    }
};

const DcsApi& dcsApi() {
    static const DcsApi api;
    return api;
}

std::mutex& dcsMutex() {
    static std::mutex mu;
    return mu;
}

std::string cfStringToUtf8(CFStringRef s) {
    if (!s) return {};
    NSString* ns = (__bridge NSString*)s;
    const char* utf8 = ns.UTF8String;
    return utf8 ? std::string(utf8) : std::string{};
}

std::string resolveDictDisplayName(const DcsApi& api, DCSDictionaryRef dict) {
    if (api.getName) {
        std::string n = cfStringToUtf8(api.getName(dict));
        if (!n.empty()) return n;
    }
    if (api.getShortName) {
        std::string n = cfStringToUtf8(api.getShortName(dict));
        if (!n.empty()) return n;
    }
    return "macOS Dictionary";
}

bool isPureAsciiLatinKey(const std::string& s) {
    bool hasAlpha = false;
    for (unsigned char c : s) {
        if (c >= 0x80) return false;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) hasAlpha = true;
    }
    return hasAlpha;
}

bool isPureCjkIdeographKey(const std::string& s) {
    bool hasCjk = false;
    for (size_t pos = 0; pos < s.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        if ((cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3400 && cp <= 0x4DBF) ||
            (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0x20000 && cp <= 0x2FA1F)) {
            hasCjk = true;
        } else {
            return false;
        }
    }
    return hasCjk;
}

bool dcsHasProbeWord(DCSDictionaryRef dict, NSString* probe) {
    if (!dict || !probe || probe.length == 0) return false;
    CFRange range = CFRangeMake(0, static_cast<CFIndex>(probe.length));
    CFStringRef defRef = DCSCopyTextDefinition(dict, (__bridge CFStringRef)probe, range);
    if (!defRef) return false;
    const bool nonEmpty = CFStringGetLength(defRef) > 0;
    CFRelease(defRef);
    return nonEmpty;
}

struct DictScriptClass {
    bool hasLatin = false;
    bool hasCjk = false;
};

std::unordered_map<std::string, DictScriptClass>& dictScriptClassCache() {
    static std::unordered_map<std::string, DictScriptClass> cache;
    return cache;
}

class MacSystemDictReader final : public IDictReader {
public:
    explicit MacSystemDictReader(std::string accent)
        : name_("macOS Dictionary"), accent_(std::move(accent)) {
        // Pre-warm active OS dictionary enumeration & script classification off the lookup
        // hot path (DictManager::loadFromPaths runs on the background dict-loading worker).
        @autoreleasepool {
            std::lock_guard<std::mutex> lock(dcsMutex());
            refreshActiveLocked(platform::monotonicMs());
        }
    }

    ~MacSystemDictReader() override {
        std::lock_guard<std::mutex> lock(dcsMutex());
        if (activeArray_) {
            CFRelease(activeArray_);
            activeArray_ = nullptr;
        }
        activeDicts_.clear();
    }

    const std::string& name() const override { return name_; }
    size_t entryCount() const override { return 0; } // Dynamic OS dictionary collection

    bool lookupAllExact(const std::string& lowerKey, std::vector<DictEntry>& outEntries) const override {
        if (lowerKey.empty()) return false;
        const uint64_t nowMs = platform::monotonicMs();
        const bool pureAscii = isPureAsciiLatinKey(lowerKey);
        const bool pureCjk = !pureAscii && isPureCjkIdeographKey(lowerKey);

        @autoreleasepool {
            std::vector<std::pair<std::string, std::string>> rawHits;
            {
                std::lock_guard<std::mutex> lock(dcsMutex());
                refreshActiveLocked(nowMs);

                auto cacheIt = lookupMap_.find(lowerKey);
                if (cacheIt != lookupMap_.end()) {
                    lookupLru_.splice(lookupLru_.begin(), lookupLru_, cacheIt->second);
                    const auto& cached = cacheIt->second->second;
                    if (cached.empty()) return false;
                    outEntries.insert(outEntries.end(), cached.begin(), cached.end());
                    return true;
                }

                NSString* nsWord = [NSString stringWithUTF8String:lowerKey.c_str()];
                if (!nsWord || nsWord.length == 0) return false;
                CFRange range = CFRangeMake(0, static_cast<CFIndex>(nsWord.length));

                if (!activeDicts_.empty()) {
                    for (const auto& d : activeDicts_) {
                        if (shouldSkipDictForQuery(d, pureAscii, pureCjk)) continue;
                        CFStringRef defRef = DCSCopyTextDefinition(d.dict, (__bridge CFStringRef)nsWord, range);
                        if (!defRef) continue;
                        NSString* nsDef = (__bridge_transfer NSString*)defRef;
                        const char* utf8 = nsDef.UTF8String;
                        if (utf8 && *utf8) {
                            rawHits.emplace_back(d.displayName, std::string(utf8));
                        }
                    }
                } else {
                    // Graceful fallback to public single-call API if active dictionary enumeration was unavailable
                    CFStringRef defRef = DCSCopyTextDefinition(nullptr, (__bridge CFStringRef)nsWord, range);
                    if (defRef) {
                        NSString* nsDef = (__bridge_transfer NSString*)defRef;
                        const char* utf8 = nsDef.UTF8String;
                        if (utf8 && *utf8) {
                            rawHits.emplace_back("macOS Dictionary", std::string(utf8));
                        }
                    }
                }
            }

            std::vector<DictEntry> parsedHits;
            parsedHits.reserve(rawHits.size());
            for (const auto& [dictName, rawText] : rawHits) {
                DictEntry parsed;
                if (parseMacSystemDictDefinition(lowerKey, rawText, accent_, parsed, dictName)) {
                    parsedHits.push_back(std::move(parsed));
                }
            }

            {
                std::lock_guard<std::mutex> lock(dcsMutex());
                putContainsCacheLocked(lowerKey, !parsedHits.empty());
                putLookupCacheLocked(lowerKey, parsedHits);
            }

            if (parsedHits.empty()) return false;
            outEntries.insert(outEntries.end(),
                              std::make_move_iterator(parsedHits.begin()),
                              std::make_move_iterator(parsedHits.end()));
            return true;
        }
    }

    bool containsExact(const std::string& lowerKey) const override {
        if (lowerKey.empty()) return false;
        const uint64_t nowMs = platform::monotonicMs();
        const bool pureAscii = isPureAsciiLatinKey(lowerKey);
        const bool pureCjk = !pureAscii && isPureCjkIdeographKey(lowerKey);

        @autoreleasepool {
            std::lock_guard<std::mutex> lock(dcsMutex());
            refreshActiveLocked(nowMs);

            auto cit = containsCache_.find(lowerKey);
            if (cit != containsCache_.end()) return cit->second;

            NSString* nsWord = [NSString stringWithUTF8String:lowerKey.c_str()];
            if (!nsWord || nsWord.length == 0) return false;
            CFRange range = CFRangeMake(0, static_cast<CFIndex>(nsWord.length));

            bool found = false;
            if (!activeDicts_.empty()) {
                for (const auto& d : activeDicts_) {
                    if (shouldSkipDictForQuery(d, pureAscii, pureCjk)) continue;
                    CFStringRef defRef = DCSCopyTextDefinition(d.dict, (__bridge CFStringRef)nsWord, range);
                    if (defRef) {
                        const bool nonEmpty = CFStringGetLength(defRef) > 0;
                        CFRelease(defRef);
                        if (nonEmpty) {
                            found = true;
                            break;
                        }
                    }
                }
            } else {
                CFStringRef defRef = DCSCopyTextDefinition(nullptr, (__bridge CFStringRef)nsWord, range);
                if (defRef) {
                    found = CFStringGetLength(defRef) > 0;
                    CFRelease(defRef);
                }
            }

            putContainsCacheLocked(lowerKey, found);
            return found;
        }
    }

    bool lookupExact(const std::string& lowerKey, DictEntry& outEntry) const override {
        std::vector<DictEntry> all;
        if (!lookupAllExact(lowerKey, all) || all.empty()) return false;
        outEntry = std::move(all[0]);
        for (size_t i = 1; i < all.size(); ++i) {
            for (auto& blk : all[i].dictBlocks) {
                outEntry.dictBlocks.push_back(std::move(blk));
            }
        }
        return true;
    }

private:
    static constexpr uint64_t kActiveDictTtlMs = 30000ULL;
    static constexpr size_t kMaxContainsCacheEntries = 2048;
    static constexpr size_t kMaxLookupCacheEntries = 128;

    struct CachedActiveDict {
        DCSDictionaryRef dict = nullptr;
        std::string displayName;
        bool hasLatin = false;
        bool hasCjk = false;
    };

    static bool shouldSkipDictForQuery(const CachedActiveDict& d, bool pureAscii, bool pureCjk) {
        if (pureAscii && d.hasCjk && !d.hasLatin) return true;
        if (pureCjk && d.hasLatin && !d.hasCjk) return true;
        return false;
    }

    void refreshActiveLocked(uint64_t nowMs) const {
        if (activeChecked_ && nowMs >= activeLoadedAtMs_ && (nowMs - activeLoadedAtMs_) < kActiveDictTtlMs) {
            return;
        }
        activeChecked_ = true;
        activeLoadedAtMs_ = nowMs;

        const DcsApi& api = dcsApi();
        CFArrayRef freshArr = api.copyActive ? api.copyActive(nullptr) : nullptr;
        std::vector<CachedActiveDict> freshDicts;
        std::string sig;
        if (freshArr) {
            const CFIndex count = CFArrayGetCount(freshArr);
            freshDicts.reserve(static_cast<size_t>(std::max<CFIndex>(0, count)));
            for (CFIndex i = 0; i < count; ++i) {
                auto dict = static_cast<DCSDictionaryRef>(CFArrayGetValueAtIndex(freshArr, i));
                if (!dict) continue;
                // Skip network-only sources (e.g. Wikipedia) so offline lookup stays instant.
                if (api.isNetwork && api.isNetwork(dict)) continue;

                CachedActiveDict item;
                item.dict = dict;
                item.displayName = resolveDictDisplayName(api, dict);
                // Classify each OS dictionary once per process (cached by display name) so English
                // lookups skip pure-CJK dictionaries and CJK lookups skip pure-Latin dictionaries
                // without re-running synchronous DCS probes on every 30s TTL refresh.
                auto& clsCache = dictScriptClassCache();
                auto clsIt = clsCache.find(item.displayName);
                if (clsIt != clsCache.end()) {
                    item.hasLatin = clsIt->second.hasLatin;
                    item.hasCjk = clsIt->second.hasCjk;
                } else {
                    item.hasLatin = dcsHasProbeWord(dict, @"hello") || dcsHasProbeWord(dict, @"the");
                    item.hasCjk = dcsHasProbeWord(dict, @"中国") || dcsHasProbeWord(dict, @"的");
                    clsCache[item.displayName] = { item.hasLatin, item.hasCjk };
                }
                sig += item.displayName;
                sig.push_back('\n');
                freshDicts.push_back(std::move(item));
            }
        }

        if (activeArray_) {
            CFRelease(activeArray_);
            activeArray_ = nullptr;
        }
        activeArray_ = freshArr;
        activeDicts_ = std::move(freshDicts);

        if (sig != activeSignature_) {
            activeSignature_ = std::move(sig);
            containsCache_.clear();
            lookupMap_.clear();
            lookupLru_.clear();
        }
    }

    void putContainsCacheLocked(const std::string& key, bool found) const {
        if (containsCache_.size() >= kMaxContainsCacheEntries) {
            containsCache_.clear();
        }
        containsCache_[key] = found;
    }

    void putLookupCacheLocked(const std::string& key, const std::vector<DictEntry>& entries) const {
        auto it = lookupMap_.find(key);
        if (it != lookupMap_.end()) {
            it->second->second = entries;
            lookupLru_.splice(lookupLru_.begin(), lookupLru_, it->second);
            return;
        }
        while (lookupLru_.size() >= kMaxLookupCacheEntries) {
            lookupMap_.erase(lookupLru_.back().first);
            lookupLru_.pop_back();
        }
        lookupLru_.emplace_front(key, entries);
        lookupMap_[key] = lookupLru_.begin();
    }

    std::string name_;
    std::string accent_;
    mutable CFArrayRef activeArray_ = nullptr;
    mutable std::vector<CachedActiveDict> activeDicts_;
    mutable std::string activeSignature_;
    mutable uint64_t activeLoadedAtMs_ = 0;
    mutable bool activeChecked_ = false;
    mutable std::unordered_map<std::string, bool> containsCache_;
    mutable std::list<std::pair<std::string, std::vector<DictEntry>>> lookupLru_;
    mutable std::unordered_map<std::string, std::list<std::pair<std::string, std::vector<DictEntry>>>::iterator> lookupMap_;
};

} // namespace

std::unique_ptr<IDictReader> createSystemDictReader(const std::string& accent) {
    return std::make_unique<MacSystemDictReader>(accent);
}

bool isSystemDictAvailable() {
    return true;
}

std::vector<std::string> listActiveSystemDictionaryNames() {
    std::vector<std::string> names;
    @autoreleasepool {
        const DcsApi& api = dcsApi();
        if (!api.copyActive) return names;
        std::lock_guard<std::mutex> lock(dcsMutex());
        CFArrayRef active = api.copyActive(nullptr);
        if (!active) return names;
        const CFIndex count = CFArrayGetCount(active);
        for (CFIndex i = 0; i < count; ++i) {
            auto dict = static_cast<DCSDictionaryRef>(CFArrayGetValueAtIndex(active, i));
            if (!dict) continue;
            if (api.isNetwork && api.isNetwork(dict)) continue;
            std::string n = resolveDictDisplayName(api, dict);
            if (!n.empty()) names.push_back(std::move(n));
        }
        CFRelease(active);
    }
    return names;
}

} // namespace hoverdict
