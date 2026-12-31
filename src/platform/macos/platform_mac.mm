#include "platform/platform.h"
#include "platform/macos/cursor_state_mac.h"
#include "common/utf8.h"

#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/hid/IOHIDKeys.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <sys/qos.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

namespace hoverdict {
namespace platform {

uint64_t monotonicMs() {
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
}

void sleepMs(uint32_t ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

void debugOutput(const std::string& line) {
    if (!line.empty()) {
        std::fwrite(line.data(), 1, line.size(), stderr);
    }
}

std::FILE* openLogFile(const std::string& pathUtf8, bool truncate, size_t& outSizeBytes) {
    outSizeBytes = 0;
    if (pathUtf8.empty()) return nullptr;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(pathUtf8).parent_path(), ec);
    std::FILE* fp = std::fopen(pathUtf8.c_str(), truncate ? "wb" : "ab");
    if (!fp) return nullptr;
    if (fseeko(fp, 0, SEEK_END) == 0) {
        off_t pos = ftello(fp);
        outSizeBytes = (pos > 0) ? static_cast<size_t>(pos) : 0;
    }
    return fp;
}

void getLocalTimeFields(uint32_t& hour, uint32_t& minute, uint32_t& second, uint32_t& millis) {
    auto now = std::chrono::system_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tmLocal{};
    localtime_r(&t, &tmLocal);
    hour = static_cast<uint32_t>(tmLocal.tm_hour);
    minute = static_cast<uint32_t>(tmLocal.tm_min);
    second = static_cast<uint32_t>(tmLocal.tm_sec);
    millis = static_cast<uint32_t>(ms.count() < 0 ? 0 : ms.count());
}

std::string getCurrentExePathUtf8() {
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    if (size == 0) return {};
    std::vector<char> buf(size + 1, '\0');
    if (_NSGetExecutablePath(buf.data(), &size) != 0) return {};
    std::error_code ec;
    auto canonical = std::filesystem::weakly_canonical(std::filesystem::path(buf.data()), ec);
    return ec ? std::string(buf.data()) : canonical.string();
}

std::string getExeDirUtf8() {
    std::string exe = getCurrentExePathUtf8();
    if (exe.empty()) return ".";
    return std::filesystem::path(exe).parent_path().string();
}

std::string getResourceDirUtf8() {
    @autoreleasepool {
        NSBundle* bundle = [NSBundle mainBundle];
        NSString* bundlePath = [bundle bundlePath];
        if (bundlePath && [bundlePath hasSuffix:@".app"]) {
            NSString* resPath = [bundle resourcePath];
            if (resPath && [resPath length] > 0) {
                return std::string([resPath UTF8String]);
            }
        }
    }
    return getExeDirUtf8();
}

std::string getUserDataDirUtf8() {
    if (const char* portable = std::getenv("HOVERDICT_PORTABLE"); portable && portable[0] == '1') {
        return getExeDirUtf8();
    }
    @autoreleasepool {
        NSArray<NSString*>* dirs = NSSearchPathForDirectoriesInDomains(
            NSApplicationSupportDirectory, NSUserDomainMask, YES);
        if (dirs.count > 0) {
            NSString* appDir = [dirs[0] stringByAppendingPathComponent:@"HoverDict"];
            return std::string([appDir UTF8String]);
        }
    }
    return getExeDirUtf8();
}

std::string getAppCacheDirUtf8() {
    @autoreleasepool {
        NSArray<NSString*>* dirs = NSSearchPathForDirectoriesInDomains(
            NSCachesDirectory, NSUserDomainMask, YES);
        if (dirs.count > 0) {
            NSString* cacheDir = [dirs[0] stringByAppendingPathComponent:@"HoverDict"];
            return std::string([cacheDir UTF8String]);
        }
    }
    return getUserDataDirUtf8();
}

std::string defaultLlamaServerRelPath() {
    return "runtime/llama-server";
}

std::string findSystemLlamaServerFallbackUtf8() {
    std::error_code ec;
    if (std::filesystem::exists("/opt/homebrew/bin/llama-server", ec)) return "/opt/homebrew/bin/llama-server";
    if (std::filesystem::exists("/usr/local/bin/llama-server", ec)) return "/usr/local/bin/llama-server";
    return {};
}

std::string detectSystemUiLanguageCode() {
    @autoreleasepool {
        // Read the global OS language list first so choosing "auto" always reflects macOS System Settings
        // even if the app previously stored an explicit per-app AppleLanguages override.
        NSDictionary* globalDom = [[NSUserDefaults standardUserDefaults] persistentDomainForName:NSGlobalDomain];
        id globalLangs = globalDom[@"AppleLanguages"];
        if ([globalLangs isKindOfClass:[NSArray class]]) {
            NSArray* arr = (NSArray*)globalLangs;
            if (arr.count > 0 && [arr[0] isKindOfClass:[NSString class]] && [arr[0] length] > 0) {
                return std::string([(NSString*)arr[0] UTF8String]);
            }
        }
        NSArray<NSString*>* langs = [NSLocale preferredLanguages];
        if (langs.count > 0 && langs[0].length > 0) {
            return std::string([langs[0] UTF8String]);
        }
    }
    return "en";
}

bool isSystemDarkMode() {
    @autoreleasepool {
        NSString* style = [[NSUserDefaults standardUserDefaults] stringForKey:@"AppleInterfaceStyle"];
        return style && [style caseInsensitiveCompare:@"Dark"] == NSOrderedSame;
    }
}

bool openPathInFileManager(const std::string& pathUtf8) {
    if (pathUtf8.empty()) return false;
    @autoreleasepool {
        NSString* nsPath = [NSString stringWithUTF8String:pathUtf8.c_str()];
        if (!nsPath) return false;
        NSURL* url = [NSURL fileURLWithPath:nsPath];
        return [[NSWorkspace sharedWorkspace] openURL:url] == YES;
    }
}

bool openUrlInBrowser(const std::string& urlUtf8) {
    std::string trimmed = trimAscii(urlUtf8);
    std::string low = toLowerAscii(trimmed);
    if (low.rfind("https://", 0) != 0 && low.rfind("http://", 0) != 0) return false;
    @autoreleasepool {
        NSString* nsUrl = [NSString stringWithUTF8String:trimmed.c_str()];
        NSURL* url = nsUrl ? [NSURL URLWithString:nsUrl] : nil;
        return url && [[NSWorkspace sharedWorkspace] openURL:url] == YES;
    }
}

uint32_t currentProcessId() {
    return static_cast<uint32_t>(getpid());
}

std::string getInstallTargetPathUtf8() {
    @autoreleasepool {
        NSString* bundlePath = [[NSBundle mainBundle] bundlePath];
        if (bundlePath && [bundlePath hasSuffix:@".app"]) {
            return std::string([bundlePath UTF8String]);
        }
    }
    return getExeDirUtf8();
}

std::vector<std::string> detectSystemNpuDevices() {
    std::vector<std::string> names;
#if defined(__arm64__) || defined(__aarch64__)
    char brand[128]{};
    size_t sz = sizeof(brand);
    if (sysctlbyname("machdep.cpu.brand_string", brand, &sz, nullptr, 0) == 0 && brand[0] != '\0') {
        names.push_back(std::string(brand) + " Neural Engine");
    } else {
        names.push_back("Apple Neural Engine");
    }
#endif
    return names;
}

namespace {

std::atomic<bool> gMacMouselookCursorLocked{ false };

TouchpadCapabilities queryTouchpadCapabilitiesUncached() {
    TouchpadCapabilities caps{};

    // 1) Built-in MacBook trackpad & external Bluetooth/USB Apple Magic Trackpad
    if (CFMutableDictionaryRef match = IOServiceMatching("AppleMultitouchTrackpadHIDEventDriver")) {
        io_iterator_t it = 0;
        if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &it) == KERN_SUCCESS) {
            io_object_t svc = 0;
            while ((svc = IOIteratorNext(it)) != 0) {
                caps.hasTouchpad = true;
                caps.supportsThreeFingerTap = true;
                if (CFTypeRef act = IORegistryEntryCreateCFProperty(svc, CFSTR("ActuationSupported"), kCFAllocatorDefault, 0)) {
                    if (CFGetTypeID(act) == CFBooleanGetTypeID() && CFBooleanGetValue(static_cast<CFBooleanRef>(act))) {
                        caps.supportsForceClick = true;
                    }
                    CFRelease(act);
                }
                if (!caps.supportsForceClick) {
                    if (CFTypeRef defProps = IORegistryEntryCreateCFProperty(svc, CFSTR("DefaultMultitouchProperties"), kCFAllocatorDefault, 0)) {
                        if (CFGetTypeID(defProps) == CFDictionaryGetTypeID()) {
                            CFTypeRef forceVal = CFDictionaryGetValue(static_cast<CFDictionaryRef>(defProps), CFSTR("ForceSupported"));
                            if (forceVal && CFGetTypeID(forceVal) == CFBooleanGetTypeID() &&
                                CFBooleanGetValue(static_cast<CFBooleanRef>(forceVal))) {
                                caps.supportsForceClick = true;
                            }
                        }
                        CFRelease(defProps);
                    }
                }
                IOObjectRelease(svc);
            }
            IOObjectRelease(it);
        }
    }

    // 2) Fallback: third-party USB/Bluetooth HID Digitizer TouchPad (UsagePage 0x0D, Usage 0x05)
    if (!caps.hasTouchpad) {
        if (CFMutableDictionaryRef match = IOServiceMatching("IOHIDDevice")) {
            io_iterator_t it = 0;
            if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &it) == KERN_SUCCESS) {
                io_object_t svc = 0;
                while ((svc = IOIteratorNext(it)) != 0) {
                    int page = 0, usage = 0;
                    if (CFTypeRef p = IORegistryEntryCreateCFProperty(svc, CFSTR(kIOHIDPrimaryUsagePageKey), kCFAllocatorDefault, 0)) {
                        if (CFGetTypeID(p) == CFNumberGetTypeID()) CFNumberGetValue(static_cast<CFNumberRef>(p), kCFNumberIntType, &page);
                        CFRelease(p);
                    }
                    if (CFTypeRef u = IORegistryEntryCreateCFProperty(svc, CFSTR(kIOHIDPrimaryUsageKey), kCFAllocatorDefault, 0)) {
                        if (CFGetTypeID(u) == CFNumberGetTypeID()) CFNumberGetValue(static_cast<CFNumberRef>(u), kCFNumberIntType, &usage);
                        CFRelease(u);
                    }
                    IOObjectRelease(svc);
                    if (page == 0x0D && usage == 0x05) {
                        caps.hasTouchpad = true;
                        caps.supportsThreeFingerTap = true;
                        break;
                    }
                }
                IOObjectRelease(it);
            }
        }
    }
    return caps;
}

} // namespace

TouchpadCapabilities detectTouchpadCapabilities() {
    static std::mutex sMu;
    static TouchpadCapabilities sCached{};
    static uint64_t sCachedAtMs = 0;
    static bool sInitialized = false;

    const uint64_t now = monotonicMs();
    {
        std::lock_guard<std::mutex> lk(sMu);
        if (sInitialized && now >= sCachedAtMs && (now - sCachedAtMs) < 60000ULL) {
            return sCached;
        }
    }
    TouchpadCapabilities fresh = queryTouchpadCapabilitiesUncached();
    {
        std::lock_guard<std::mutex> lk(sMu);
        sCached = fresh;
        sCachedAtMs = now;
        sInitialized = true;
    }
    return fresh;
}

uint32_t toSimplifiedChineseCodepoint(uint32_t cp) {
    static constexpr uint32_t kBase = 0x3400u;
    static constexpr uint32_t kEnd  = 0x9FFFu;
    static constexpr uint32_t kCount = kEnd - kBase + 1u;
    if (cp < kBase || cp > kEnd) return cp;

    static uint16_t sTable[kCount];
    static std::once_flag sOnce;
    std::call_once(sOnce, []() {
        for (uint32_t i = 0; i < kCount; ++i) {
            sTable[i] = static_cast<uint16_t>(kBase + i);
        }
        @autoreleasepool {
            // Separate each codepoint with '\n' so ICU "Traditional-Simplified" processes all
            // 27,648 BMP CJK codepoints in a single batch call without cross-character phrase rules.
            std::vector<unichar> inBuf(static_cast<size_t>(kCount) * 2u);
            for (uint32_t i = 0; i < kCount; ++i) {
                inBuf[static_cast<size_t>(i) * 2u] = static_cast<unichar>(kBase + i);
                inBuf[static_cast<size_t>(i) * 2u + 1u] = static_cast<unichar>('\n');
            }
            NSString* src = [[NSString alloc] initWithCharacters:inBuf.data() length:inBuf.size()];
            NSString* simp = [src stringByApplyingTransform:@"Traditional-Simplified" reverse:NO];
            if (simp && simp.length > 0) {
                const NSUInteger len = simp.length;
                std::vector<unichar> outBuf(len);
                [simp getCharacters:outBuf.data() range:NSMakeRange(0, len)];
                uint32_t idx = 0;
                NSUInteger segStart = 0;
                for (NSUInteger p = 0; p < len && idx < kCount; ++p) {
                    if (outBuf[p] == static_cast<unichar>('\n')) {
                        if (p == segStart + 1u) {
                            sTable[idx] = static_cast<uint16_t>(outBuf[segStart]);
                        }
                        segStart = p + 1u;
                        ++idx;
                    }
                }
            }
        }
    });
    return static_cast<uint32_t>(sTable[cp - kBase]);
}

void setCurrentThreadLowPriority() {
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
}

void setMacMouselookCursorLocked(bool locked) {
    gMacMouselookCursorLocked.store(locked, std::memory_order_release);
}

bool isMacMouselookCursorLocked() {
    return gMacMouselookCursorLocked.load(std::memory_order_acquire);
}

bool isCursorVisible() {
    return !isMacMouselookCursorLocked();
}

ScopedThreadInit::ScopedThreadInit(bool /*comMta*/) : initialized_(false) {}
ScopedThreadInit::~ScopedThreadInit() = default;

} // namespace platform
} // namespace hoverdict
