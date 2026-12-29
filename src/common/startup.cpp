#include "common/startup.h"
#include "common/utf8.h"
#include "platform/platform.h"
#include "platform/startup_platform.h"

namespace hoverdict {

namespace {

std::wstring trimOuterWhitespaceAndQuotes(const std::wstring& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'\r' || s[a] == L'\n')) ++a;
    while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t' || s[b - 1] == L'\r' || s[b - 1] == L'\n')) --b;
    if (b - a >= 2 && s[a] == L'"' && s[b - 1] == L'"') { ++a; --b; }
    return s.substr(a, b - a);
}

} // namespace

std::string getCurrentExePathUtf8() {
    return platform::getCurrentExePathUtf8();
}

std::wstring getCurrentExePathW() {
    return utf8ToWide(platform::getCurrentExePathUtf8());
}

std::wstring buildStartupCommand(const std::wstring& exePath) {
    std::wstring clean = trimOuterWhitespaceAndQuotes(exePath);
    return clean.empty() ? std::wstring{} : (L"\"" + clean + L"\"");
}

bool resolveStartMinimized(bool cfgStartMinimized, bool cliMinimized,
                           bool cliShow, bool forceOnboarding) {
    if (forceOnboarding) return false;
    if (cliMinimized) return true;
    if (cliShow) return false;
    return cfgStartMinimized;
}

bool syncStartupRegistration(bool enable, bool clearDisabledApproval,
                             std::string* outErr, bool runAsAdmin) {
    return platform::syncStartupRegistrationPlatform(enable, clearDisabledApproval, outErr, runAsAdmin);
}

} // namespace hoverdict
