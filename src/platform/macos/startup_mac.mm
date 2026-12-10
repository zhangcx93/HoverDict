#include "platform/startup_platform.h"
#include "platform/platform.h"
#include "common/fs_utils.h"

#import <Foundation/Foundation.h>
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

bool syncStartupRegistrationPlatform(bool enable, bool /*clearDisabledApproval*/, std::string* outErr) {
    std::string plistPath = launchAgentPlistPath();
    if (plistPath.empty()) {
        if (outErr) *outErr = "Unable to resolve LaunchAgents directory";
        return false;
    }

    if (!enable) {
        std::error_code ec;
        if (!std::filesystem::exists(plistPath, ec)) return true;
        std::filesystem::remove(plistPath, ec);
        if (ec) {
            if (outErr) *outErr = "Failed to remove LaunchAgent plist: " + ec.message();
            return false;
        }
        return true;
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

} // namespace platform
} // namespace hoverdict
