#include "dict/system_dict.h"
#include "common/utf8.h"

#import <CoreServices/CoreServices.h>
#import <Foundation/Foundation.h>

#include <dlfcn.h>
#include <mutex>
#include <string>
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

class MacSystemDictReader final : public IDictReader {
public:
    explicit MacSystemDictReader(std::string accent)
        : name_("macOS Dictionary"), accent_(std::move(accent)) {}

    const std::string& name() const override { return name_; }
    size_t entryCount() const override { return 0; } // Dynamic OS dictionary collection

    bool lookupAllExact(const std::string& lowerKey, std::vector<DictEntry>& outEntries) const override {
        if (lowerKey.empty()) return false;
        @autoreleasepool {
            NSString* nsWord = [NSString stringWithUTF8String:lowerKey.c_str()];
            if (!nsWord || nsWord.length == 0) return false;
            CFRange range = CFRangeMake(0, static_cast<CFIndex>(nsWord.length));
            const DcsApi& api = dcsApi();

            std::vector<std::pair<std::string, std::string>> rawHits;
            {
                std::lock_guard<std::mutex> lock(dcsMutex());
                bool enumerated = false;
                if (api.copyActive) {
                    CFArrayRef active = api.copyActive(nullptr);
                    if (active) {
                        const CFIndex count = CFArrayGetCount(active);
                        if (count > 0) enumerated = true;
                        for (CFIndex i = 0; i < count; ++i) {
                            auto dict = static_cast<DCSDictionaryRef>(CFArrayGetValueAtIndex(active, i));
                            if (!dict) continue;
                            // Skip network-only sources (e.g. Wikipedia) so offline lookup stays instant.
                            if (api.isNetwork && api.isNetwork(dict)) continue;

                            CFStringRef defRef = DCSCopyTextDefinition(dict, (__bridge CFStringRef)nsWord, range);
                            if (!defRef) continue;
                            NSString* nsDef = (__bridge_transfer NSString*)defRef;
                            const char* utf8 = nsDef.UTF8String;
                            if (utf8 && *utf8) {
                                rawHits.emplace_back(resolveDictDisplayName(api, dict), std::string(utf8));
                            }
                        }
                        CFRelease(active);
                    }
                }

                // Graceful fallback to public single-call API if active dictionary enumeration was unavailable
                if (!enumerated) {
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

            size_t added = 0;
            for (const auto& [dictName, rawText] : rawHits) {
                DictEntry parsed;
                if (parseMacSystemDictDefinition(lowerKey, rawText, accent_, parsed, dictName)) {
                    outEntries.push_back(std::move(parsed));
                    ++added;
                }
            }
            return added > 0;
        }
    }

    bool containsExact(const std::string& lowerKey) const override {
        if (lowerKey.empty()) return false;
        @autoreleasepool {
            NSString* nsWord = [NSString stringWithUTF8String:lowerKey.c_str()];
            if (!nsWord || nsWord.length == 0) return false;
            CFRange range = CFRangeMake(0, static_cast<CFIndex>(nsWord.length));
            const DcsApi& api = dcsApi();
            std::lock_guard<std::mutex> lock(dcsMutex());
            if (api.copyActive) {
                CFArrayRef active = api.copyActive(nullptr);
                if (active) {
                    const CFIndex count = CFArrayGetCount(active);
                    for (CFIndex i = 0; i < count; ++i) {
                        auto dict = static_cast<DCSDictionaryRef>(CFArrayGetValueAtIndex(active, i));
                        if (!dict || (api.isNetwork && api.isNetwork(dict))) continue;
                        CFStringRef defRef = DCSCopyTextDefinition(dict, (__bridge CFStringRef)nsWord, range);
                        if (defRef) {
                            Boolean nonEmpty = CFStringGetLength(defRef) > 0;
                            CFRelease(defRef);
                            if (nonEmpty) {
                                CFRelease(active);
                                return true;
                            }
                        }
                    }
                    if (count > 0) {
                        CFRelease(active);
                        return false;
                    }
                    CFRelease(active);
                }
            }
            CFStringRef defRef = DCSCopyTextDefinition(nullptr, (__bridge CFStringRef)nsWord, range);
            if (!defRef) return false;
            Boolean nonEmpty = CFStringGetLength(defRef) > 0;
            CFRelease(defRef);
            return nonEmpty;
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
    std::string name_;
    std::string accent_;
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
