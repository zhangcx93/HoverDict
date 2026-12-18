#include "platform/platform.h"
#include "common/utf8.h"

#include <windows.h>
#include <objbase.h>
#include <setupapi.h>
#include <shellapi.h>
#include <shlobj.h>

#include <chrono>
#include <mutex>
#include <share.h>
#include <thread>
#include <vector>

namespace hoverdict {
namespace platform {

namespace {

constexpr GUID kGuidComputeAccelerator = {
    0xF01A9D53, 0x3FF6, 0x48D2, { 0x9F, 0x97, 0xC8, 0xA7, 0x00, 0x4B, 0xE1, 0x0C }
};

constexpr GUID kGuidDevClassMouse = {
    0x4D36E96F, 0xE325, 0x11CE, { 0xBF, 0xC1, 0x08, 0x00, 0x2B, 0xE1, 0x03, 0x18 }
};

std::wstring getCurrentExePathWinW() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size() - 1 || buf.size() >= 32768) {
            buf.resize(n);
            return buf;
        }
        buf.resize(buf.size() * 2);
    }
}

} // namespace

uint64_t monotonicMs() {
    return GetTickCount64();
}

void sleepMs(uint32_t ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

void debugOutput(const std::string& line) {
    OutputDebugStringA(line.c_str());
}

std::FILE* openLogFile(const std::string& pathUtf8, bool truncate, size_t& outSizeBytes) {
    outSizeBytes = 0;
    if (pathUtf8.empty()) return nullptr;
    std::wstring pathW = utf8ToWide(pathUtf8);
    std::FILE* fp = _wfsopen(pathW.c_str(), truncate ? L"wb" : L"ab", _SH_DENYNO);
    if (!fp) return nullptr;
    if (_fseeki64(fp, 0, SEEK_END) == 0) {
        __int64 pos = _ftelli64(fp);
        outSizeBytes = (pos > 0) ? static_cast<size_t>(pos) : 0;
    }
    return fp;
}

void getLocalTimeFields(uint32_t& hour, uint32_t& minute, uint32_t& second, uint32_t& millis) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    hour = st.wHour;
    minute = st.wMinute;
    second = st.wSecond;
    millis = st.wMilliseconds;
}

std::string getCurrentExePathUtf8() {
    return wideToUtf8(getCurrentExePathWinW());
}

std::string getExeDirUtf8() {
    std::wstring path = getCurrentExePathWinW();
    if (path.empty()) return ".";
    size_t pos = path.find_last_of(L"\\/");
    if (pos != std::wstring::npos) path.resize(pos);
    return wideToUtf8(path);
}

std::string getResourceDirUtf8() {
    return getExeDirUtf8();
}

std::string getUserDataDirUtf8() {
    return getExeDirUtf8();
}

std::string getAppCacheDirUtf8() {
    wchar_t buf[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, buf)) && buf[0] != 0) {
        return wideToUtf8(std::wstring(buf) + L"\\HoverDict");
    }
    return getUserDataDirUtf8();
}

std::string defaultLlamaServerRelPath() {
    return "runtime/llama-server.exe";
}

std::string detectSystemUiLanguageCode() {
    wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
    LANGID langId = GetUserDefaultUILanguage();
    if (LCIDToLocaleName(MAKELCID(langId, SORT_DEFAULT), name, LOCALE_NAME_MAX_LENGTH, 0) > 0) {
        return wideToUtf8(name);
    }
    if (GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH) > 0) {
        return wideToUtf8(name);
    }
    return "en";
}

bool isSystemDarkMode() {
    DWORD val = 0;
    DWORD sz = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS) {
        return val == 0;
    }
    return true;
}

bool openPathInFileManager(const std::string& pathUtf8) {
    if (pathUtf8.empty()) return false;
    std::wstring w = utf8ToWide(pathUtf8);
    HINSTANCE res = ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<intptr_t>(res) > 32;
}

bool openUrlInBrowser(const std::string& urlUtf8) {
    std::string low = toLowerAscii(trimAscii(urlUtf8));
    if (low.rfind("https://", 0) != 0 && low.rfind("http://", 0) != 0) return false;
    std::wstring w = utf8ToWide(trimAscii(urlUtf8));
    HINSTANCE res = ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<intptr_t>(res) > 32;
}

uint32_t currentProcessId() {
    return static_cast<uint32_t>(GetCurrentProcessId());
}

std::string getInstallTargetPathUtf8() {
    return getExeDirUtf8();
}

std::vector<std::string> detectSystemNpuDevices() {
    std::vector<std::string> names;
    HDEVINFO hDevInfo = SetupDiGetClassDevsW(&kGuidComputeAccelerator, nullptr, nullptr, DIGCF_PRESENT);
    if (hDevInfo == INVALID_HANDLE_VALUE) return names;
    SP_DEVINFO_DATA devData{};
    devData.cbSize = sizeof(devData);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(hDevInfo, i, &devData); ++i) {
        wchar_t buf[256]{};
        DWORD regType = 0;
        auto readProp = [&](DWORD prop) {
            return SetupDiGetDeviceRegistryPropertyW(hDevInfo, &devData, prop, &regType,
                reinterpret_cast<PBYTE>(buf), sizeof(buf), nullptr) != FALSE && buf[0] != 0;
        };
        if (readProp(SPDRP_FRIENDLYNAME) || readProp(SPDRP_DEVICEDESC)) {
            std::string utf8 = trimAscii(wideToUtf8(buf));
            if (!utf8.empty()) names.push_back(std::move(utf8));
        }
    }
    SetupDiDestroyDeviceInfoList(hDevInfo);
    return names;
}

bool hasPrecisionTouchpadRawInput() {
    static std::once_flag sOnce;
    static bool sHasPtp = false;
    std::call_once(sOnce, []() {
        UINT numDevices = 0;
        if (GetRawInputDeviceList(nullptr, &numDevices, sizeof(RAWINPUTDEVICELIST)) == 0 && numDevices > 0) {
            std::vector<RAWINPUTDEVICELIST> list(numDevices);
            if (GetRawInputDeviceList(list.data(), &numDevices, sizeof(RAWINPUTDEVICELIST)) != static_cast<UINT>(-1)) {
                for (UINT i = 0; i < numDevices; ++i) {
                    if (list[i].dwType != RIM_TYPEHID) continue;
                    RID_DEVICE_INFO info{};
                    info.cbSize = sizeof(info);
                    UINT cb = sizeof(info);
                    if (GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICEINFO, &info, &cb) != static_cast<UINT>(-1) &&
                        info.dwType == RIM_TYPEHID &&
                        info.hid.usUsagePage == 0x0D && info.hid.usUsage == 0x05) {
                        sHasPtp = true;
                        return;
                    }
                }
            }
        }
    });
    return sHasPtp;
}

bool hasLegacyTouchpadCached() {
    static std::once_flag sOnce;
    static bool sHasLegacy = false;
    std::call_once(sOnce, []() {
        HDEVINFO hDevInfo = SetupDiGetClassDevsW(&kGuidDevClassMouse, nullptr, nullptr, DIGCF_PRESENT);
        if (hDevInfo == INVALID_HANDLE_VALUE) return;
        SP_DEVINFO_DATA devData{};
        devData.cbSize = sizeof(devData);
        for (DWORD i = 0; SetupDiEnumDeviceInfo(hDevInfo, i, &devData); ++i) {
            wchar_t buf[256]{};
            DWORD regType = 0;
            auto checkProp = [&](DWORD prop) {
                if (SetupDiGetDeviceRegistryPropertyW(hDevInfo, &devData, prop, &regType,
                        reinterpret_cast<PBYTE>(buf), sizeof(buf), nullptr) == FALSE || buf[0] == 0) {
                    return false;
                }
                std::string low = toLowerAscii(wideToUtf8(buf));
                return low.find("touchpad") != std::string::npos ||
                       low.find("trackpad") != std::string::npos ||
                       low.find("clickpad") != std::string::npos ||
                       low.find("synaptics") != std::string::npos ||
                       low.find("elan") != std::string::npos;
            };
            if (checkProp(SPDRP_FRIENDLYNAME) || checkProp(SPDRP_DEVICEDESC)) {
                sHasLegacy = true;
                break;
            }
        }
        SetupDiDestroyDeviceInfoList(hDevInfo);
    });
    return sHasLegacy;
}

TouchpadCapabilities detectTouchpadCapabilities() {
    TouchpadCapabilities caps{};
    if (hasPrecisionTouchpadRawInput() || hasLegacyTouchpadCached()) {
        caps.hasTouchpad = true;
        caps.supportsThreeFingerTap = true;
    }
    return caps;
}

uint32_t toSimplifiedChineseCodepoint(uint32_t cp) {
    if (cp >= 0x3400 && cp <= 0x9FFF) {
        wchar_t inCh = static_cast<wchar_t>(cp);
        wchar_t outCh = inCh;
        if (LCMapStringEx(L"zh-CN", LCMAP_SIMPLIFIED_CHINESE, &inCh, 1, &outCh, 1, nullptr, nullptr, 0) == 1) {
            return static_cast<uint32_t>(outCh);
        }
    }
    return cp;
}

void setCurrentThreadLowPriority() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
}

ScopedThreadInit::ScopedThreadInit(bool comMta) {
    if (comMta) {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        initialized_ = SUCCEEDED(hr);
    }
}

ScopedThreadInit::~ScopedThreadInit() {
    if (initialized_) {
        CoUninitialize();
    }
}

} // namespace platform
} // namespace hoverdict
