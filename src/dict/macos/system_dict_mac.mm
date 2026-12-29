#include "dict/system_dict.h"
#include "common/utf8.h"
#include "platform/platform.h"

#import <CoreServices/CoreServices.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <cctype>
#include <dlfcn.h>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace hoverdict {

namespace {

// Dynamic bindings to CoreServices DictionaryServices enumeration & multi-record lookup symbols
// exported in CoreServices.framework (with graceful fallback to DCSCopyTextDefinition).
struct DcsApi {
    using CopyActiveFn       = CFArrayRef (*)(CFDictionaryRef);
    using CopyAvailableFn    = CFSetRef (*)();
    using GetIdFn            = CFStringRef (*)(DCSDictionaryRef);
    using GetNameFn          = CFStringRef (*)(DCSDictionaryRef);
    using GetShortNameFn     = CFStringRef (*)(DCSDictionaryRef);
    using GetUrlFn           = CFURLRef (*)(DCSDictionaryRef);
    using IsNetworkFn        = Boolean (*)(DCSDictionaryRef);
    using CopyRecordsFn      = CFArrayRef (*)(DCSDictionaryRef, CFStringRef, CFIndex, CFIndex);
    using RecGetHeadwordFn   = CFStringRef (*)(CFTypeRef);
    using RecCopyDataFn      = CFStringRef (*)(CFTypeRef, CFIndex);

    CopyActiveFn     copyActive    = nullptr;
    CopyAvailableFn  copyAvailable = nullptr;
    GetIdFn          getId         = nullptr;
    GetNameFn        getName       = nullptr;
    GetShortNameFn   getShortName  = nullptr;
    GetUrlFn         getUrl        = nullptr;
    IsNetworkFn      isNetwork     = nullptr;
    CopyRecordsFn    copyRecords   = nullptr;
    RecGetHeadwordFn recGetHead    = nullptr;
    RecGetHeadwordFn recGetRawHead = nullptr;
    RecCopyDataFn    recCopyData   = nullptr;

    DcsApi() {
        copyActive    = reinterpret_cast<CopyActiveFn>(dlsym(RTLD_DEFAULT, "DCSCopyActiveDictionaries"));
        copyAvailable = reinterpret_cast<CopyAvailableFn>(dlsym(RTLD_DEFAULT, "DCSCopyAvailableDictionaries"));
        getId         = reinterpret_cast<GetIdFn>(dlsym(RTLD_DEFAULT, "DCSDictionaryGetIdentifier"));
        getName       = reinterpret_cast<GetNameFn>(dlsym(RTLD_DEFAULT, "DCSDictionaryGetName"));
        getShortName  = reinterpret_cast<GetShortNameFn>(dlsym(RTLD_DEFAULT, "DCSDictionaryGetShortName"));
        getUrl        = reinterpret_cast<GetUrlFn>(dlsym(RTLD_DEFAULT, "DCSDictionaryGetURL"));
        isNetwork     = reinterpret_cast<IsNetworkFn>(dlsym(RTLD_DEFAULT, "DCSDictionaryIsNetworkService"));
        copyRecords   = reinterpret_cast<CopyRecordsFn>(dlsym(RTLD_DEFAULT, "DCSCopyRecordsForSearchString"));
        recGetHead    = reinterpret_cast<RecGetHeadwordFn>(dlsym(RTLD_DEFAULT, "DCSRecordGetHeadword"));
        recGetRawHead = reinterpret_cast<RecGetHeadwordFn>(dlsym(RTLD_DEFAULT, "DCSRecordGetRawHeadword"));
        recCopyData   = reinterpret_cast<RecCopyDataFn>(dlsym(RTLD_DEFAULT, "DCSRecordCopyData"));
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

std::string resolveDictIdentifier(const DcsApi& api, DCSDictionaryRef dict) {
    return (dict && api.getId) ? cfStringToUtf8(api.getId(dict)) : std::string{};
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

std::string resolveDictShortName(const DcsApi& api, DCSDictionaryRef dict) {
    return (dict && api.getShortName) ? cfStringToUtf8(api.getShortName(dict)) : std::string{};
}

bool isInternalHiddenSystemDictId(const std::string& id) {
    return id == "com.apple.accessibility.dictionary.TTY";
}

bool isDictBundlePresentOnDisk(const DcsApi& api, DCSDictionaryRef dict) {
    if (!dict) return false;
    if (!api.getUrl) return true;
    CFURLRef url = api.getUrl(dict);
    if (!url) return false;
    NSURL* nsUrl = (__bridge NSURL*)url;
    NSString* path = nsUrl.path;
    if (!path || path.length == 0) return false;
    return [[NSFileManager defaultManager] fileExistsAtPath:path] == YES;
}

bool isPureAsciiLatinKey(const std::string& s) {
    bool hasAlpha = false;
    for (unsigned char c : s) {
        if (c >= 0x80) return false;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) hasAlpha = true;
    }
    return hasAlpha;
}

bool isPureAsciiLowercaseKey(const std::string& s) {
    bool hasLower = false;
    for (unsigned char c : s) {
        if (c >= 0x80 || (c >= 'A' && c <= 'Z')) return false;
        if (c >= 'a' && c <= 'z') hasLower = true;
    }
    return hasLower;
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

bool dcsHasProbeWord(const DcsApi& api, DCSDictionaryRef dict, NSString* probe) {
    if (!dict || !probe || probe.length == 0) return false;
    if (api.copyRecords) {
        CFArrayRef recs = api.copyRecords(dict, (__bridge CFStringRef)probe, 0, 0);
        if (recs) {
            const bool nonEmpty = CFArrayGetCount(recs) > 0;
            CFRelease(recs);
            return nonEmpty;
        }
        return false;
    }
    CFRange range = CFRangeMake(0, static_cast<CFIndex>(probe.length));
    CFStringRef defRef = DCSCopyTextDefinition(dict, (__bridge CFStringRef)probe, range);
    if (!defRef) return false;
    const bool nonEmpty = CFStringGetLength(defRef) > 0;
    CFRelease(defRef);
    return nonEmpty;
}

struct DictScriptClass {
    bool latinKnown = false;
    bool hasLatin = false;
    bool cjkKnown = false;
    bool hasCjk = false;
};

std::unordered_map<std::string, DictScriptClass>& dictScriptClassCache() {
    static std::unordered_map<std::string, DictScriptClass> cache;
    return cache;
}

struct RawRecordText {
    std::string rawHeadword;
    std::string plainText;
};

void copyMatchingRecordsLocked(const DcsApi& api,
                               DCSDictionaryRef dict,
                               NSString* nsWord,
                               CFRange range,
                               const std::string& lowerKey,
                               std::vector<RawRecordText>& outRecords) {
    outRecords.clear();
    if (api.copyRecords && api.recCopyData) {
        CFArrayRef recs = api.copyRecords(dict, (__bridge CFStringRef)nsWord, 0, 0);
        if (recs) {
            const CFIndex rcnt = CFArrayGetCount(recs);
            struct CandRec {
                std::string hw;
                std::string text;
                bool startsLower = false;
            };
            std::vector<CandRec> cands;
            cands.reserve(static_cast<size_t>(std::max<CFIndex>(0, rcnt)));
            bool anyLowerCommon = false;

            for (CFIndex r = 0; r < rcnt; ++r) {
                CFTypeRef rec = CFArrayGetValueAtIndex(recs, r);
                if (!rec) continue;
                std::string hw;
                if (api.recGetRawHead) hw = trimAscii(cfStringToUtf8(api.recGetRawHead(rec)));
                if (hw.empty() && api.recGetHead) hw = trimAscii(cfStringToUtf8(api.recGetHead(rec)));

                CFStringRef dataRef = api.recCopyData(rec, 3 /* plain text */);
                if (!dataRef) continue;
                std::string txt = cfStringToUtf8(dataRef);
                CFRelease(dataRef);
                if (txt.empty()) continue;

                const bool sl = !hw.empty() && (static_cast<unsigned char>(hw[0]) >= 0x80 ||
                                                (hw[0] >= 'a' && hw[0] <= 'z'));
                if (sl) anyLowerCommon = true;
                cands.push_back({ std::move(hw), std::move(txt), sl });
            }
            CFRelease(recs);

            const bool filterUpperProper = isPureAsciiLowercaseKey(lowerKey) && anyLowerCommon;
            for (auto& c : cands) {
                if (filterUpperProper && !c.hw.empty() && c.hw[0] >= 'A' && c.hw[0] <= 'Z') {
                    continue;
                }
                bool dup = false;
                for (const auto& prev : outRecords) {
                    if (prev.plainText == c.text) { dup = true; break; }
                }
                if (!dup) {
                    outRecords.push_back({ std::move(c.hw), std::move(c.text) });
                }
            }
            return;
        }
    }

    CFStringRef defRef = DCSCopyTextDefinition(dict, (__bridge CFStringRef)nsWord, range);
    if (defRef) {
        NSString* nsDef = (__bridge_transfer NSString*)defRef;
        const char* utf8 = nsDef.UTF8String;
        if (utf8 && *utf8) {
            outRecords.push_back({ {}, std::string(utf8) });
        }
    }
}

class MacSystemDictReader final : public IDictReader {
public:
    MacSystemDictReader(std::string accent, std::string targetDictId)
        : name_("macOS Dictionary"),
          accent_(std::move(accent)),
          targetDictId_(std::move(targetDictId)) {
        @autoreleasepool {
            std::lock_guard<std::mutex> lock(dcsMutex());
            refreshActiveLocked(platform::monotonicMs());
            if (!targetDictId_.empty() && !activeDicts_.empty() && !activeDicts_[0].displayName.empty()) {
                name_ = activeDicts_[0].displayName;
            }
        }
    }

    ~MacSystemDictReader() override {
        std::lock_guard<std::mutex> lock(dcsMutex());
        releaseRetainedDictsLocked();
    }

    const std::string& name() const override { return name_; }
    size_t entryCount() const override { return 0; }

    bool lookupAllExact(const std::string& lowerKey, std::vector<DictEntry>& outEntries) const override {
        if (lowerKey.empty()) return false;
        const uint64_t nowMs = platform::monotonicMs();
        const bool pureAscii = isPureAsciiLatinKey(lowerKey);
        const bool pureCjk = !pureAscii && isPureCjkIdeographKey(lowerKey);

        @autoreleasepool {
            struct DictRawBatch {
                std::string dictName;
                std::vector<RawRecordText> records;
            };
            std::vector<DictRawBatch> rawBatches;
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
                const DcsApi& api = dcsApi();

                if (!activeDicts_.empty()) {
                    for (auto& d : activeDicts_) {
                        if (shouldSkipDictForQuery(d, pureAscii, pureCjk)) continue;
                        std::vector<RawRecordText> recs;
                        copyMatchingRecordsLocked(api, d.dict, nsWord, range, lowerKey, recs);
                        if (!recs.empty()) {
                            recordDictScriptOnHitLocked(d, pureAscii, pureCjk);
                            rawBatches.push_back({ d.displayName, std::move(recs) });
                        } else {
                            classifyDictScriptOnMissLocked(api, d, pureAscii, pureCjk);
                        }
                    }
                } else if (targetDictId_.empty()) {
                    CFStringRef defRef = DCSCopyTextDefinition(nullptr, (__bridge CFStringRef)nsWord, range);
                    if (defRef) {
                        NSString* nsDef = (__bridge_transfer NSString*)defRef;
                        const char* utf8 = nsDef.UTF8String;
                        if (utf8 && *utf8) {
                            rawBatches.push_back({ "macOS Dictionary", { { {}, std::string(utf8) } } });
                        }
                    }
                }
            }

            std::vector<DictEntry> parsedHits;
            parsedHits.reserve(rawBatches.size());
            for (const auto& batch : rawBatches) {
                DictEntry merged;
                bool hasMerged = false;
                for (const auto& rec : batch.records) {
                    DictEntry parsed;
                    if (!parseMacSystemDictDefinition(lowerKey, rec.plainText, accent_, parsed, batch.dictName)) {
                        continue;
                    }
                    const bool exactMatch = !rec.rawHeadword.empty() &&
                                            toLowerUtf8(rec.rawHeadword, false) == lowerKey;
                    if (!hasMerged) {
                        merged = std::move(parsed);
                        hasMerged = true;
                    } else {
                        mergeMacSystemDictHomograph(merged, std::move(parsed), exactMatch);
                    }
                }
                if (hasMerged) {
                    parsedHits.push_back(std::move(merged));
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
            const DcsApi& api = dcsApi();

            bool found = false;
            if (!activeDicts_.empty()) {
                for (auto& d : activeDicts_) {
                    if (shouldSkipDictForQuery(d, pureAscii, pureCjk)) continue;
                    bool hit = false;
                    if (api.copyRecords) {
                        CFArrayRef recs = api.copyRecords(d.dict, (__bridge CFStringRef)nsWord, 0, 0);
                        if (recs) {
                            hit = CFArrayGetCount(recs) > 0;
                            CFRelease(recs);
                        }
                    } else {
                        CFStringRef defRef = DCSCopyTextDefinition(d.dict, (__bridge CFStringRef)nsWord, range);
                        if (defRef) {
                            hit = CFStringGetLength(defRef) > 0;
                            CFRelease(defRef);
                        }
                    }
                    if (hit) {
                        recordDictScriptOnHitLocked(d, pureAscii, pureCjk);
                        found = true;
                        break;
                    }
                    classifyDictScriptOnMissLocked(api, d, pureAscii, pureCjk);
                }
            } else if (targetDictId_.empty()) {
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
        std::string id;
        std::string displayName;
        bool latinKnown = false;
        bool hasLatin = false;
        bool cjkKnown = false;
        bool hasCjk = false;
    };

    void releaseRetainedDictsLocked() const {
        for (auto& d : activeDicts_) {
            if (d.dict) CFRelease(d.dict);
        }
        activeDicts_.clear();
    }

    static bool shouldSkipDictForQuery(const CachedActiveDict& d, bool pureAscii, bool pureCjk) {
        if (pureAscii && d.latinKnown && !d.hasLatin) return true;
        if (pureCjk && d.cjkKnown && !d.hasCjk) return true;
        return false;
    }

    static std::string scriptCacheKey(const CachedActiveDict& d) {
        return !d.id.empty() ? d.id : d.displayName;
    }

    static void recordDictScriptOnHitLocked(CachedActiveDict& d, bool pureAscii, bool pureCjk) {
        const std::string key = scriptCacheKey(d);
        if (pureAscii && (!d.latinKnown || !d.hasLatin)) {
            d.latinKnown = true;
            d.hasLatin = true;
            auto& entry = dictScriptClassCache()[key];
            entry.latinKnown = true;
            entry.hasLatin = true;
        } else if (pureCjk && (!d.cjkKnown || !d.hasCjk)) {
            d.cjkKnown = true;
            d.hasCjk = true;
            auto& entry = dictScriptClassCache()[key];
            entry.cjkKnown = true;
            entry.hasCjk = true;
        }
    }

    static void classifyDictScriptOnMissLocked(const DcsApi& api, CachedActiveDict& d, bool pureAscii, bool pureCjk) {
        const std::string key = scriptCacheKey(d);
        if (pureAscii && !d.latinKnown) {
            d.hasLatin = dcsHasProbeWord(api, d.dict, @"the") || dcsHasProbeWord(api, d.dict, @"hello");
            d.latinKnown = true;
            auto& entry = dictScriptClassCache()[key];
            entry.latinKnown = true;
            entry.hasLatin = d.hasLatin;
        } else if (pureCjk && !d.cjkKnown) {
            d.hasCjk = dcsHasProbeWord(api, d.dict, @"的") || dcsHasProbeWord(api, d.dict, @"中国");
            d.cjkKnown = true;
            auto& entry = dictScriptClassCache()[key];
            entry.cjkKnown = true;
            entry.hasCjk = d.hasCjk;
        }
    }

    static CachedActiveDict makeCachedItemLocked(const DcsApi& api, DCSDictionaryRef dict) {
        CachedActiveDict item;
        CFRetain(dict);
        item.dict = dict;
        item.id = resolveDictIdentifier(api, dict);
        item.displayName = resolveDictDisplayName(api, dict);
        auto& clsCache = dictScriptClassCache();
        auto clsIt = clsCache.find(scriptCacheKey(item));
        if (clsIt != clsCache.end()) {
            item.latinKnown = clsIt->second.latinKnown;
            item.hasLatin = clsIt->second.hasLatin;
            item.cjkKnown = clsIt->second.cjkKnown;
            item.hasCjk = clsIt->second.hasCjk;
        }
        return item;
    }

    void refreshActiveLocked(uint64_t nowMs) const {
        if (activeChecked_ && nowMs >= activeLoadedAtMs_ && (nowMs - activeLoadedAtMs_) < kActiveDictTtlMs) {
            return;
        }
        if (!targetDictId_.empty() && activeChecked_ && !activeDicts_.empty()) {
            activeLoadedAtMs_ = nowMs;
            return;
        }
        activeChecked_ = true;
        activeLoadedAtMs_ = nowMs;

        const DcsApi& api = dcsApi();
        std::vector<CachedActiveDict> freshDicts;
        std::string sig;

        if (!targetDictId_.empty()) {
            DCSDictionaryRef matched = nullptr;
            CFArrayRef activeArr = api.copyActive ? api.copyActive(nullptr) : nullptr;
            if (activeArr) {
                const CFIndex cnt = CFArrayGetCount(activeArr);
                for (CFIndex i = 0; i < cnt; ++i) {
                    auto d = static_cast<DCSDictionaryRef>(CFArrayGetValueAtIndex(activeArr, i));
                    if (!d || (api.isNetwork && api.isNetwork(d))) continue;
                    if (!isDictBundlePresentOnDisk(api, d)) continue;
                    const std::string id = resolveDictIdentifier(api, d);
                    if (isInternalHiddenSystemDictId(id)) continue;
                    if (id == targetDictId_ || resolveDictDisplayName(api, d) == targetDictId_) {
                        matched = d;
                        freshDicts.push_back(makeCachedItemLocked(api, d));
                        sig = targetDictId_;
                        break;
                    }
                }
                CFRelease(activeArr);
            }
            if (!matched && api.copyAvailable) {
                CFSetRef availSet = api.copyAvailable();
                if (availSet) {
                    const CFIndex cnt = CFSetGetCount(availSet);
                    if (cnt > 0) {
                        std::vector<const void*> vals(static_cast<size_t>(cnt), nullptr);
                        CFSetGetValues(availSet, vals.data());
                        for (CFIndex i = 0; i < cnt; ++i) {
                            auto d = static_cast<DCSDictionaryRef>(vals[static_cast<size_t>(i)]);
                            if (!d || (api.isNetwork && api.isNetwork(d))) continue;
                            if (!isDictBundlePresentOnDisk(api, d)) continue;
                            if (resolveDictIdentifier(api, d) == targetDictId_ ||
                                resolveDictDisplayName(api, d) == targetDictId_) {
                                freshDicts.push_back(makeCachedItemLocked(api, d));
                                sig = targetDictId_;
                                break;
                            }
                        }
                    }
                    CFRelease(availSet);
                }
            }
        } else {
            CFArrayRef freshArr = api.copyActive ? api.copyActive(nullptr) : nullptr;
            if (freshArr) {
                const CFIndex count = CFArrayGetCount(freshArr);
                freshDicts.reserve(static_cast<size_t>(std::max<CFIndex>(0, count)));
                for (CFIndex i = 0; i < count; ++i) {
                    auto dict = static_cast<DCSDictionaryRef>(CFArrayGetValueAtIndex(freshArr, i));
                    if (!dict) continue;
                    if (api.isNetwork && api.isNetwork(dict)) continue;
                    if (!isDictBundlePresentOnDisk(api, dict)) continue;
                    if (isInternalHiddenSystemDictId(resolveDictIdentifier(api, dict))) continue;
                    auto item = makeCachedItemLocked(api, dict);
                    sig += !item.id.empty() ? item.id : item.displayName;
                    sig.push_back('\n');
                    freshDicts.push_back(std::move(item));
                }
                CFRelease(freshArr);
            }
        }

        releaseRetainedDictsLocked();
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
    std::string targetDictId_;
    mutable std::vector<CachedActiveDict> activeDicts_;
    mutable std::string activeSignature_;
    mutable uint64_t activeLoadedAtMs_ = 0;
    mutable bool activeChecked_ = false;
    mutable std::unordered_map<std::string, bool> containsCache_;
    mutable std::list<std::pair<std::string, std::vector<DictEntry>>> lookupLru_;
    mutable std::unordered_map<std::string, std::list<std::pair<std::string, std::vector<DictEntry>>>::iterator> lookupMap_;
};

} // namespace

std::unique_ptr<IDictReader> createSystemDictReader(const std::string& accent,
                                                    const std::string& specificDictId) {
    return std::make_unique<MacSystemDictReader>(accent, specificDictId);
}

bool isSystemDictAvailable() {
    return true;
}

std::vector<SystemDictInfo> listActiveSystemDictionaries() {
    std::vector<SystemDictInfo> out;
    @autoreleasepool {
        const DcsApi& api = dcsApi();
        if (!api.copyActive) return out;
        std::lock_guard<std::mutex> lock(dcsMutex());
        CFArrayRef active = api.copyActive(nullptr);
        if (!active) return out;
        const CFIndex count = CFArrayGetCount(active);
        std::unordered_set<std::string> seenIds;
        for (CFIndex i = 0; i < count; ++i) {
            auto dict = static_cast<DCSDictionaryRef>(CFArrayGetValueAtIndex(active, i));
            if (!dict) continue;
            if (api.isNetwork && api.isNetwork(dict)) continue;
            if (!isDictBundlePresentOnDisk(api, dict)) continue;
            std::string name = resolveDictDisplayName(api, dict);
            std::string id = resolveDictIdentifier(api, dict);
            if (id.empty()) id = name;
            if (id.empty() || isInternalHiddenSystemDictId(id) || !seenIds.insert(id).second) continue;
            SystemDictInfo info;
            info.id = id;
            info.token = makeMacSystemDictToken(id);
            info.displayName = std::move(name);
            info.shortName = resolveDictShortName(api, dict);
            info.activeInOs = true;
            out.push_back(std::move(info));
        }
        CFRelease(active);
    }
    return out;
}

std::vector<SystemDictInfo> listInstalledSystemDictionaries() {
    std::vector<SystemDictInfo> out = listActiveSystemDictionaries();
    std::unordered_set<std::string> seenIds;
    for (const auto& d : out) seenIds.insert(d.id);

    @autoreleasepool {
        const DcsApi& api = dcsApi();
        if (!api.copyAvailable) return out;
        std::lock_guard<std::mutex> lock(dcsMutex());
        CFSetRef avail = api.copyAvailable();
        if (!avail) return out;
        const CFIndex cnt = CFSetGetCount(avail);
        std::vector<SystemDictInfo> inactive;
        if (cnt > 0) {
            std::vector<const void*> vals(static_cast<size_t>(cnt), nullptr);
            CFSetGetValues(avail, vals.data());
            for (CFIndex i = 0; i < cnt; ++i) {
                auto dict = static_cast<DCSDictionaryRef>(vals[static_cast<size_t>(i)]);
                if (!dict) continue;
                if (api.isNetwork && api.isNetwork(dict)) continue;
                if (!isDictBundlePresentOnDisk(api, dict)) continue;
                std::string name = resolveDictDisplayName(api, dict);
                std::string id = resolveDictIdentifier(api, dict);
                if (id.empty()) id = name;
                if (id.empty() || isInternalHiddenSystemDictId(id) || !seenIds.insert(id).second) continue;
                SystemDictInfo info;
                info.id = id;
                info.token = makeMacSystemDictToken(id);
                info.displayName = std::move(name);
                info.shortName = resolveDictShortName(api, dict);
                info.activeInOs = false;
                inactive.push_back(std::move(info));
            }
        }
        CFRelease(avail);
        std::sort(inactive.begin(), inactive.end(), [](const SystemDictInfo& a, const SystemDictInfo& b) {
            return a.displayName < b.displayName;
        });
        for (auto& d : inactive) out.push_back(std::move(d));
    }
    return out;
}

std::vector<std::string> listActiveSystemDictionaryNames() {
    std::vector<std::string> names;
    for (auto& d : listActiveSystemDictionaries()) {
        if (!d.displayName.empty()) names.push_back(std::move(d.displayName));
    }
    return names;
}

void normalizeSystemDictionariesInConfig(AppConfig& cfg) {
    bool sawExplicitItem = false;
    bool sawUmbrella = false;
    for (const auto& p : cfg.dictionaries) {
        if (isMacSystemDictItemToken(p)) sawExplicitItem = true;
        else if (isMacSystemDictUmbrellaToken(p)) sawUmbrella = true;
    }

    if (sawUmbrella || (cfg.useSystemDictionary && !sawExplicitItem)) {
        const auto active = listActiveSystemDictionaries();
        if (!active.empty()) {
            std::vector<std::string> next;
            std::unordered_set<std::string> seen;
            auto pushUnique = [&](const std::string& p) {
                if (!p.empty() && seen.insert(p).second) next.push_back(p);
            };
            if (!sawUmbrella && cfg.useSystemDictionary && !sawExplicitItem) {
                for (const auto& d : active) pushUnique(d.token);
            }
            for (const auto& p : cfg.dictionaries) {
                if (isMacSystemDictUmbrellaToken(p)) {
                    for (const auto& d : active) pushUnique(d.token);
                } else {
                    pushUnique(p);
                }
            }
            cfg.dictionaries = std::move(next);
            sawExplicitItem = true;
        }
    }

    bool anySys = false;
    for (const auto& p : cfg.dictionaries) {
        if (isMacSystemDictToken(p)) { anySys = true; break; }
    }
    if (anySys) {
        cfg.useSystemDictionary = true;
    } else if (sawExplicitItem || sawUmbrella) {
        cfg.useSystemDictionary = false;
    }
}

} // namespace hoverdict
