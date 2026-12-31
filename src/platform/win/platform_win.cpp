#include "platform/platform.h"
#include "platform/win/win32_window_utils.h"
#include "common/utf8.h"

#include <windows.h>
#include <objbase.h>
#include <exdisp.h>
#include <setupapi.h>
#include <shellapi.h>
#include <shldisp.h>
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
    static std::once_flag sOnce;
    static std::string sCachedDir;
    std::call_once(sOnce, []() {
        const std::string exeDir = getExeDirUtf8();
        const std::wstring exeDirW = utf8ToWide(exeDir);
        const std::wstring cfgW = exeDirW + L"\\config.json";
        if (GetFileAttributesW(cfgW.c_str()) != INVALID_FILE_ATTRIBUTES) {
            HANDLE hCfg = CreateFileW(cfgW.c_str(), GENERIC_WRITE,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hCfg != INVALID_HANDLE_VALUE) {
                CloseHandle(hCfg);
                sCachedDir = exeDir;
                return;
            }
        } else {
            const std::wstring probeW = exeDirW + L"\\.hd_write_probe_" + std::to_wstring(GetCurrentProcessId());
            HANDLE hProbe = CreateFileW(probeW.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                        FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
            if (hProbe != INVALID_HANDLE_VALUE) {
                CloseHandle(hProbe);
                sCachedDir = exeDir;
                return;
            }
        }
        wchar_t appData[MAX_PATH]{};
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, appData)) &&
            appData[0] != 0) {
            std::wstring userW = std::wstring(appData) + L"\\HoverDict";
            CreateDirectoryW(userW.c_str(), nullptr);
            sCachedDir = wideToUtf8(userW);
            return;
        }
        sCachedDir = exeDir;
    });
    return sCachedDir;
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

std::string findSystemLlamaServerFallbackUtf8() {
    return {};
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

bool isCursorVisible() {
    return win32::isHardwareCursorVisible();
}

bool tryShellOpenViaDesktopExplorer(const std::wstring& targetW,
                                    const std::wstring& argsW = L"",
                                    const std::wstring& dirW = L"") {
    if (!win32::isCurrentProcessElevated() || targetW.empty()) return false;
    const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool needUninit = (hrCo == S_OK || hrCo == S_FALSE);
    bool launched = false;

    IShellWindows* psw = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&psw))) && psw) {
        VARIANT vEmpty{};
        VariantInit(&vEmpty);
        long hwndShell = 0;
        IDispatch* dispDesktop = nullptr;
        if (psw->FindWindowSW(&vEmpty, &vEmpty, SWC_DESKTOP, &hwndShell, SWFO_NEEDDISPATCH, &dispDesktop) == S_OK &&
            dispDesktop) {
            IShellBrowser* psb = nullptr;
            IServiceProvider* psp = nullptr;
            if (SUCCEEDED(dispDesktop->QueryInterface(IID_PPV_ARGS(&psp))) && psp) {
                psp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&psb));
                psp->Release();
            }
            if (psb) {
                IShellView* psv = nullptr;
                if (SUCCEEDED(psb->QueryActiveShellView(&psv)) && psv) {
                    IDispatch* dispView = nullptr;
                    if (SUCCEEDED(psv->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&dispView))) && dispView) {
                        IShellFolderViewDual* psfvd = nullptr;
                        if (SUCCEEDED(dispView->QueryInterface(IID_PPV_ARGS(&psfvd))) && psfvd) {
                            IDispatch* dispApp = nullptr;
                            if (SUCCEEDED(psfvd->get_Application(&dispApp)) && dispApp) {
                                IShellDispatch2* psd = nullptr;
                                if (SUCCEEDED(dispApp->QueryInterface(IID_PPV_ARGS(&psd))) && psd) {
                                    BSTR bTarget = SysAllocString(targetW.c_str());
                                    BSTR bArgs = argsW.empty() ? nullptr : SysAllocString(argsW.c_str());
                                    BSTR bDir = dirW.empty() ? nullptr : SysAllocString(dirW.c_str());
                                    BSTR bVerb = SysAllocString(L"open");
                                    VARIANT vArgs{}, vDir{}, vVerb{}, vShow{};
                                    VariantInit(&vArgs); VariantInit(&vDir);
                                    if (bArgs) { vArgs.vt = VT_BSTR; vArgs.bstrVal = bArgs; }
                                    if (bDir)  { vDir.vt = VT_BSTR;  vDir.bstrVal = bDir; }
                                    vVerb.vt = VT_BSTR; vVerb.bstrVal = bVerb;
                                    vShow.vt = VT_INT;  vShow.intVal = SW_SHOWNORMAL;
                                    if (bTarget && bVerb && SUCCEEDED(psd->ShellExecute(bTarget, vArgs, vDir, vVerb, vShow))) {
                                        launched = true;
                                    }
                                    if (bVerb) SysFreeString(bVerb);
                                    if (bDir) SysFreeString(bDir);
                                    if (bArgs) SysFreeString(bArgs);
                                    if (bTarget) SysFreeString(bTarget);
                                    psd->Release();
                                }
                                dispApp->Release();
                            }
                            psfvd->Release();
                        }
                        dispView->Release();
                    }
                    psv->Release();
                }
                psb->Release();
            }
            dispDesktop->Release();
        }
        psw->Release();
    }
    if (needUninit) CoUninitialize();
    return launched;
}

bool tryRelaunchCurrentProcessDeElevated(const std::wstring& extraArgs) {
    const std::wstring selfExeW = getCurrentExePathWinW();
    if (selfExeW.empty() || GetFileAttributesW(selfExeW.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    return tryShellOpenViaDesktopExplorer(selfExeW, extraArgs, utf8ToWide(getExeDirUtf8()));
}

bool openPathInFileManager(const std::string& pathUtf8) {
    if (pathUtf8.empty()) return false;
    std::wstring w = utf8ToWide(pathUtf8);
    if (tryShellOpenViaDesktopExplorer(w)) return true;
    HINSTANCE res = ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<intptr_t>(res) > 32;
}

bool openUrlInBrowser(const std::string& urlUtf8) {
    std::string low = toLowerAscii(trimAscii(urlUtf8));
    if (low.rfind("https://", 0) != 0 && low.rfind("http://", 0) != 0) return false;
    std::wstring w = utf8ToWide(trimAscii(urlUtf8));
    if (tryShellOpenViaDesktopExplorer(w)) return true;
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

bool queryPrecisionTouchpadRawInputUncached() {
    UINT numDevices = 0;
    if (GetRawInputDeviceList(nullptr, &numDevices, sizeof(RAWINPUTDEVICELIST)) != 0 || numDevices == 0) {
        return false;
    }
    std::vector<RAWINPUTDEVICELIST> list(numDevices);
    const UINT got = GetRawInputDeviceList(list.data(), &numDevices, sizeof(RAWINPUTDEVICELIST));
    if (got == static_cast<UINT>(-1)) return false;
    for (UINT i = 0; i < got; ++i) {
        if (list[i].dwType != RIM_TYPEHID) continue;
        RID_DEVICE_INFO info{};
        info.cbSize = sizeof(info);
        UINT cb = sizeof(info);
        if (GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICEINFO, &info, &cb) != static_cast<UINT>(-1) &&
            info.dwType == RIM_TYPEHID &&
            info.hid.usUsagePage == 0x0D && info.hid.usUsage == 0x05) {
            return true;
        }
    }
    return false;
}

bool queryLegacyTouchpadUncached() {
    HDEVINFO hDevInfo = SetupDiGetClassDevsW(&kGuidDevClassMouse, nullptr, nullptr, DIGCF_PRESENT);
    if (hDevInfo == INVALID_HANDLE_VALUE) return false;
    bool found = false;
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
            found = true;
            break;
        }
    }
    SetupDiDestroyDeviceInfoList(hDevInfo);
    return found;
}

TouchpadCapabilities detectTouchpadCapabilities() {
    static std::mutex sMu;
    static TouchpadCapabilities sCached{};
    static uint64_t sLastFalseCheckMs = 0;
    static bool sInitialized = false;

    const uint64_t now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lk(sMu);
        if (sInitialized) {
            if (sCached.hasTouchpad) return sCached;
            if (now >= sLastFalseCheckMs && (now - sLastFalseCheckMs) < 60000ULL) {
                return sCached;
            }
        }
    }

    TouchpadCapabilities fresh{};
    if (queryPrecisionTouchpadRawInputUncached() || queryLegacyTouchpadUncached()) {
        fresh.hasTouchpad = true;
        fresh.supportsThreeFingerTap = true;
    }

    std::lock_guard<std::mutex> lk(sMu);
    if (!sCached.hasTouchpad) {
        sCached = fresh;
        sLastFalseCheckMs = GetTickCount64();
        sInitialized = true;
    }
    return sCached;
}

uint32_t toSimplifiedChineseCodepoint(uint32_t cp) {
    static constexpr uint32_t kBase = 0x3400u;
    static constexpr uint32_t kEnd  = 0x9FFFu;
    static constexpr uint32_t kCount = kEnd - kBase + 1u; // 27,648 BMP CJK codepoints (55 KB)
    if (cp < kBase || cp > kEnd) return cp;

    static uint16_t sTable[kCount];
    static std::once_flag sOnce;
    std::call_once(sOnce, []() {
        std::vector<wchar_t> inBuf(kCount);
        for (uint32_t i = 0; i < kCount; ++i) {
            const wchar_t ch = static_cast<wchar_t>(kBase + i);
            inBuf[i] = ch;
            sTable[i] = static_cast<uint16_t>(ch);
        }
        std::vector<wchar_t> outBuf(kCount);
        if (LCMapStringEx(L"zh-CN", LCMAP_SIMPLIFIED_CHINESE,
                          inBuf.data(), static_cast<int>(kCount),
                          outBuf.data(), static_cast<int>(kCount),
                          nullptr, nullptr, 0) == static_cast<int>(kCount)) {
            for (uint32_t i = 0; i < kCount; ++i) {
                sTable[i] = static_cast<uint16_t>(outBuf[i]);
            }
        } else {
            for (uint32_t i = 0; i < kCount; ++i) {
                wchar_t outCh = inBuf[i];
                if (LCMapStringEx(L"zh-CN", LCMAP_SIMPLIFIED_CHINESE,
                                  &inBuf[i], 1, &outCh, 1, nullptr, nullptr, 0) == 1) {
                    sTable[i] = static_cast<uint16_t>(outCh);
                }
            }
        }
    });
    return static_cast<uint32_t>(sTable[cp - kBase]);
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
