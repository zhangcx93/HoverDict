#include "platform/startup_platform.h"
#include "platform/platform.h"
#include "common/fs_utils.h"

#import <Foundation/Foundation.h>
#import <ServiceManagement/ServiceManagement.h>
#include <filesystem>
#include <fstream>
#include <string>

namespace hoverdict {

namespace {

std::string xmlEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char c : s) {
        switch (c) {
            case '&':  out += "&amp;"; break;
            case '<':  out += "&lt;"; break;
            case '>':  out += "&gt;"; break;
            case '"':  out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default:   out.push_back(c); break;
        }
    }
    return out;
}

std::string launchAgentPlistPath() {
    @autoreleasepool {
        NSString* home = NSHomeDirectory();
        if (!home || home.length == 0) return {};
        NSString* path = [home stringByAppendingPathComponent:@"Library/LaunchAgents/com.hoverdict.app.plist"];
        return std::string([path UTF8String]);
    }
}

} // namespace

std::string buildMacLaunchAgentPlist(const std::string& label, const std::string& exePath) {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
           "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
           "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
           "<plist version=\"1.0\">\n"
           "<dict>\n"
           "  <key>Label</key>\n"
           "  <string>" + xmlEscape(label) + "</string>\n"
           "  <key>ProgramArguments</key>\n"
           "  <array>\n"
           "    <string>" + xmlEscape(exePath) + "</string>\n"
           "  </array>\n"
           "  <key>RunAtLoad</key>\n"
           "  <true/>\n"
           "</dict>\n"
           "</plist>\n";
}

namespace platform {

bool syncStartupRegistrationPlatform(bool enable, bool /*clearDisabledApproval*/,
                                     std::string* outErr, bool /*runAsAdmin*/) {
    @autoreleasepool {
        // Always clean up any legacy LaunchAgent plist so macOS does not display duplicate
        // "Background Items Added" entries alongside SMAppService.
        std::string plistPath = launchAgentPlistPath();
        if (!plistPath.empty()) {
            std::error_code ec;
            if (std::filesystem::exists(plistPath, ec)) {
                std::filesystem::remove(plistPath, ec);
            }
        }

        NSString* bundlePath = [[NSBundle mainBundle] bundlePath];
        const bool isAppBundle = (bundlePath != nil && [bundlePath hasSuffix:@".app"]);

        if (@available(macOS 13.0, *)) {
            if (isAppBundle) {
                SMAppService* svc = [SMAppService mainAppService];
                SMAppServiceStatus st = svc.status;
                NSError* err = nil;
                if (enable) {
                    if (st == SMAppServiceStatusEnabled) return true;
                    BOOL ok = [svc registerAndReturnError:&err];
                    if (!ok && err && outErr) {
                        *outErr = std::string([[err localizedDescription] UTF8String] ?: "SMAppService register failed");
                    }
                    return ok == YES;
                } else {
                    if (st != SMAppServiceStatusEnabled && st != SMAppServiceStatusRequiresApproval) {
                        return true;
                    }
                    BOOL ok = [svc unregisterAndReturnError:&err];
                    if (!ok && err && outErr) {
                        *outErr = std::string([[err localizedDescription] UTF8String] ?: "SMAppService unregister failed");
                    }
                    return ok == YES;
                }
            }
        }

        // Fallback for non-bundle command-line builds (or macOS < 13)
        if (!enable) return true;
        if (plistPath.empty()) {
            if (outErr) *outErr = "Unable to resolve LaunchAgents directory";
            return false;
        }
        std::string exePath = getCurrentExePathUtf8();
        if (exePath.empty()) {
            if (outErr) *outErr = "Empty executable path";
            return false;
        }
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(plistPath).parent_path(), ec);
        std::ofstream f(plistPath, std::ios::binary | std::ios::trunc);
        if (!f.is_open()) {
            if (outErr) *outErr = "Failed to write LaunchAgent plist";
            return false;
        }
        std::string content = buildMacLaunchAgentPlist("com.hoverdict.app", exePath);
        f.write(content.data(), static_cast<std::streamsize>(content.size()));
        return f.good();
    }
}

} // namespace platform
} // namespace hoverdict
