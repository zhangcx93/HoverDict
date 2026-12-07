#include "capture/screen_capture.h"
#include "common/log.h"
#include "common/utf8.h"

#include <dwmapi.h>
#include <wincodec.h>
#include <shellscalingapi.h>
#include <algorithm>
#include <cmath>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

namespace {

float halfToFloat(uint16_t h) {
    uint32_t s = (h >> 15) & 0x1;
    uint32_t e = (h >> 10) & 0x1F;
    uint32_t m = h & 0x3FF;
    uint32_t f = 0;
    if (e == 0) {
        if (m == 0) f = s << 31;
        else {
            while ((m & 0x400) == 0) { m <<= 1; --e; }
            ++e; m &= ~0x400u;
            f = (s << 31) | ((e + 112) << 23) | (m << 13);
        }
    } else if (e == 31) {
        f = (s << 31) | 0x7F800000u | (m << 13);
    } else {
        f = (s << 31) | ((e + 112) << 23) | (m << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &f, 4);
    return out;
}

uint8_t linearHdrToSrgb8(float v) {
    if (!(v > 0.0f)) return 0;
    // Gentle Reinhard-like shoulder for bright HDR UI/games, then sRGB transfer
    if (v > 1.0f) v = v / (1.0f + (v - 1.0f) * 0.5f);
    if (v > 1.0f) v = 1.0f;
    float s = (v <= 0.0031308f) ? (12.92f * v) : (1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f);
    int iv = static_cast<int>(std::round(s * 255.0f));
    return static_cast<uint8_t>(std::max(0, std::min(255, iv)));
}

uint32_t queryMonitorDpi(HMONITOR hMon) {
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, MONITOR_DPI_TYPE, UINT*, UINT*);
    static GetDpiForMonitorFn fn = []() -> GetDpiForMonitorFn {
        HMODULE mod = LoadLibraryW(L"Shcore.dll");
        return mod ? reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(mod, "GetDpiForMonitor")) : nullptr;
    }();
    if (fn) {
        UINT dx = 96, dy = 96;
        if (SUCCEEDED(fn(hMon, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx >= 96) {
            return dx;
        }
    }
    HDC dc = GetDC(nullptr);
    int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(nullptr, dc);
    return dpi > 0 ? static_cast<uint32_t>(dpi) : 96u;
}

bool detectFullscreenOnMonitor(HMONITOR targetMon, const RECT& monRect) {
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    HWND desktop = GetDesktopWindow();
    HWND shell = GetShellWindow();
    if (fg == desktop || fg == shell) return false;

    wchar_t cls[64]{};
    GetClassNameW(fg, cls, static_cast<int>(std::size(cls)));
    if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0) return false;

    if (MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST) != targetMon) return false;

    RECT wr{};
    if (!GetWindowRect(fg, &wr)) return false;
    return wr.left <= monRect.left && wr.top <= monRect.top &&
           wr.right >= monRect.right && wr.bottom >= monRect.bottom;
}

bool isAllBlackBgra(const std::vector<uint8_t>& bgra) {
    if (bgra.empty()) return true;
    for (size_t i = 0; i + 3 < bgra.size(); i += 4) {
        if ((bgra[i] | bgra[i + 1] | bgra[i + 2]) != 0) return false;
    }
    return true;
}

bool isHoverDictInternalClass(const wchar_t* cls) {
    return wcscmp(cls, L"HoverDict_PopupCardWnd") == 0 ||
           wcscmp(cls, L"HoverDict_WordHighlightWnd") == 0 ||
           wcscmp(cls, L"HoverDict_ControllerWnd") == 0;
}

bool isWindowCloaked(HWND hwnd) {
    DWORD cloaked = 0;
    return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
}

std::string queryProcessBasenameUtf8(HWND hwnd) {
    if (!hwnd) return {};
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) return {};
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return {};
    wchar_t pathBuf[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(pathBuf));
    std::string out;
    if (QueryFullProcessImageNameW(hProc, 0, pathBuf, &len) && len > 0) {
        std::wstring full(pathBuf, len);
        size_t slash = full.find_last_of(L"\\/");
        std::wstring base = (slash != std::wstring::npos) ? full.substr(slash + 1) : full;
        out = wideToUtf8(base);
    }
    CloseHandle(hProc);
    return out;
}

std::string sanitizeContextTitleUtf8(std::string s, size_t maxBytes = 120) {
    for (char& c : s) {
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
    }
    s = trimAscii(s);
    if (s.size() > maxBytes) {
        size_t cut = maxBytes;
        while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
        s.resize(cut);
        s = trimAscii(s);
    }
    return s;
}

RectI queryWindowScreenRect(HWND hwnd, const RectI& monitorRect) {
    RECT wr{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &wr, sizeof(wr)))) {
        if (!GetWindowRect(hwnd, &wr)) return {};
    }
    RectI r{
        std::max(monitorRect.left, static_cast<int>(wr.left)),
        std::max(monitorRect.top, static_cast<int>(wr.top)),
        std::min(monitorRect.right, static_cast<int>(wr.right)),
        std::min(monitorRect.bottom, static_cast<int>(wr.bottom))
    };
    return r.empty() ? RectI{} : r;
}

void captureScreenContextAtCursor(int cursorX,
                                  int cursorY,
                                  const RectI& monitorRect,
                                  bool isFullscreenApp,
                                  ScreenContext& outCtx,
                                  uintptr_t* outRootHwnd = nullptr) {
    outCtx = ScreenContext{};
    if (outRootHwnd) *outRootHwnd = 0;
    POINT pt{ cursorX, cursorY };
    HWND hHit = WindowFromPoint(pt);
    HWND hRoot = hHit ? GetAncestor(hHit, GA_ROOT) : nullptr;
    if (!hRoot) hRoot = hHit;

    auto readClass = [](HWND h) -> std::wstring {
        wchar_t cls[96]{};
        if (h) GetClassNameW(h, cls, static_cast<int>(std::size(cls)));
        return cls;
    };

    std::wstring rootCls = readClass(hRoot);
    if (hRoot && isHoverDictInternalClass(rootCls.c_str())) {
        // Skip HoverDict's own popup/controller if cursor happened to overlap it during re-trigger
        HWND walk = GetWindow(hRoot, GW_HWNDNEXT);
        HWND found = nullptr;
        while (walk) {
            if (IsWindowVisible(walk) && !isWindowCloaked(walk)) {
                std::wstring wc = readClass(walk);
                if (!isHoverDictInternalClass(wc.c_str())) {
                    RECT wr{};
                    if (GetWindowRect(walk, &wr) && PtInRect(&wr, pt)) {
                        found = walk;
                        break;
                    }
                }
            }
            walk = GetWindow(walk, GW_HWNDNEXT);
        }
        hRoot = found;
        hHit = found;
        rootCls = readClass(hRoot);
    }

    if (!hRoot) {
        outCtx.surfaceKind = isFullscreenApp ? "fullscreen" : "desktop";
        return;
    }

    std::wstring hitCls = readClass(hHit);
    const bool isDesktop =
        rootCls == L"Progman" || rootCls == L"WorkerW" ||
        hitCls == L"SHELLDLL_DefView" ||
        (hitCls == L"SysListView32" && (rootCls == L"Progman" || rootCls == L"WorkerW"));
    if (isDesktop) {
        outCtx.surfaceKind = "desktop";
        outCtx.windowTitle = "Windows Desktop";
        outCtx.processName = "explorer.exe";
        return;
    }

    const bool isTaskbar =
        rootCls == L"Shell_TrayWnd" || rootCls == L"Shell_SecondaryTrayWnd" ||
        rootCls == L"NotifyIconOverflowWindow" ||
        rootCls == L"TopLevelWindowForOverflowXamlIsland";
    if (isTaskbar) {
        outCtx.surfaceKind = "taskbar";
        outCtx.windowTitle = "Windows Taskbar";
        outCtx.processName = "explorer.exe";
        return;
    }

    outCtx.surfaceKind = isFullscreenApp ? "fullscreen" : "window";
    if (outRootHwnd) *outRootHwnd = reinterpret_cast<uintptr_t>(hRoot);

    wchar_t titleBuf[256]{};
    int tlen = GetWindowTextW(hRoot, titleBuf, static_cast<int>(std::size(titleBuf)));
    if (tlen > 0) {
        outCtx.windowTitle = sanitizeContextTitleUtf8(wideToUtf8(std::wstring(titleBuf, tlen)));
    }

    outCtx.processName = queryProcessBasenameUtf8(hRoot);
    // For UWP apps hosted inside ApplicationFrameHost.exe, probe the hovered child or CoreWindow for the real app binary
    if (toLowerAscii(outCtx.processName) == "applicationframehost.exe") {
        std::string childProc = (hHit && hHit != hRoot) ? queryProcessBasenameUtf8(hHit) : "";
        if (!childProc.empty() && toLowerAscii(childProc) != "applicationframehost.exe") {
            outCtx.processName = std::move(childProc);
        } else {
            HWND core = FindWindowExW(hRoot, nullptr, L"Windows.UI.Core.CoreWindow", nullptr);
            if (core) {
                std::string coreProc = queryProcessBasenameUtf8(core);
                if (!coreProc.empty() && toLowerAscii(coreProc) != "applicationframehost.exe") {
                    outCtx.processName = std::move(coreProc);
                }
            }
        }
    }

    if (!isFullscreenApp) {
        outCtx.targetWindowRect = queryWindowScreenRect(hRoot, monitorRect);
    }
}

} // namespace

ScreenCapture::ScreenCapture() = default;
ScreenCapture::~ScreenCapture() {
    releaseDuplicator(true);
}

void ScreenCapture::invalidate() {
    // 100% non-blocking on UI thread: bump atomic generation so next capture resets cleanly!
    uint64_t g = invalidGen_.fetch_add(1, std::memory_order_acq_rel) + 1;
    std::unique_lock<std::mutex> lock(mu_, std::try_to_lock);
    if (lock.owns_lock()) {
        releaseDuplicator(true);
        appliedGen_ = g;
    }
}

void ScreenCapture::releaseDuplicator(bool resetDevice) {
    duplication_.Reset();
    cachedFrame_.Reset();
    cachedFormat_ = DXGI_FORMAT_UNKNOWN;
    hasCachedFrame_ = false;
    cachedFrameTick_ = 0;
    cachedFullscreenHwnd_ = nullptr;
    activeDeviceName_.clear();
    outputWidth_ = 0;
    outputHeight_ = 0;
    if (resetDevice) {
        if (context_) {
            context_->ClearState();
            context_->Flush();
        }
        context_.Reset();
        device_.Reset();
    }
}

bool ScreenCapture::ensureDuplicatorForMonitor(HMONITOR /*hMon*/, const std::wstring& deviceName) {
    if (duplication_ && activeDeviceName_ == deviceName) {
        return true;
    }
    releaseDuplicator();

    if (!device_) {
        D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL created{};
        HRESULT hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
            &device_, &created, &context_);
        if (FAILED(hr)) {
            logWarn("D3D11CreateDevice failed for DXGI capture; using BitBlt fallback");
            return false;
        }
    }

    ComPtr<IDXGIDevice> dxgiDevice;
    if (FAILED(device_.As(&dxgiDevice))) return false;

    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgiDevice->GetAdapter(&adapter))) return false;

    // Search all adapters & outputs for matching display device name
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) return false;

    for (UINT ai = 0; ; ++ai) {
        ComPtr<IDXGIAdapter1> ad;
        if (factory->EnumAdapters1(ai, &ad) == DXGI_ERROR_NOT_FOUND) break;

        for (UINT oi = 0; ; ++oi) {
            ComPtr<IDXGIOutput> output;
            if (ad->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND) break;

            DXGI_OUTPUT_DESC desc{};
            if (FAILED(output->GetDesc(&desc))) continue;
            if (!desc.AttachedToDesktop) continue;
            if (deviceName != desc.DeviceName) continue;

            // Recreate D3D11 device on matching adapter if needed
            ComPtr<ID3D11Device> targetDev = device_;
            ComPtr<ID3D11DeviceContext> targetCtx = context_;
            DXGI_ADAPTER_DESC curDesc{}, matchDesc{};
            adapter->GetDesc(&curDesc);
            ad->GetDesc(&matchDesc);
            if (curDesc.AdapterLuid.LowPart != matchDesc.AdapterLuid.LowPart ||
                curDesc.AdapterLuid.HighPart != matchDesc.AdapterLuid.HighPart) {
                D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0 };
                D3D_FEATURE_LEVEL created{};
                if (FAILED(D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                             D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                             levels, 1, D3D11_SDK_VERSION,
                                             &targetDev, &created, &targetCtx))) {
                    return false;
                }
                device_ = targetDev;
                context_ = targetCtx;
            }

            // Prefer IDXGIOutput5::DuplicateOutput1 so Windows 11 HDR (FP16) & 10-bit modes work seamlessly!
            HRESULT hr = E_FAIL;
            ComPtr<IDXGIOutput5> output5;
            if (SUCCEEDED(output.As(&output5))) {
                const DXGI_FORMAT fmts[] = {
                    DXGI_FORMAT_B8G8R8A8_UNORM,
                    DXGI_FORMAT_R16G16B16A16_FLOAT,
                    DXGI_FORMAT_R10G10B10A2_UNORM
                };
                hr = output5->DuplicateOutput1(device_.Get(), 0,
                                               static_cast<UINT>(std::size(fmts)), fmts, &duplication_);
            }
            if (FAILED(hr)) {
                ComPtr<IDXGIOutput1> output1;
                if (SUCCEEDED(output.As(&output1))) {
                    hr = output1->DuplicateOutput(device_.Get(), &duplication_);
                }
            }
            if (FAILED(hr)) {
                return false;
            }

            activeDeviceName_ = deviceName;
            outputDesktopRect_ = {
                desc.DesktopCoordinates.left,
                desc.DesktopCoordinates.top,
                desc.DesktopCoordinates.right,
                desc.DesktopCoordinates.bottom
            };
            outputWidth_ = desc.DesktopCoordinates.right - desc.DesktopCoordinates.left;
            outputHeight_ = desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top;
            return true;
        }
    }
    return false;
}

bool ScreenCapture::copyTextureRoiToImage(ID3D11Texture2D* srcTex, const RectI& roi, CapturedImage& outImg) {
    if (!srcTex || !device_ || !context_) return false;

    D3D11_TEXTURE2D_DESC srcDesc{};
    srcTex->GetDesc(&srcDesc);

    // Map virtual desktop ROI to output texture space (handles non-native resolution scaling!)
    int desktopW = std::max(1, outputDesktopRect_.width());
    int desktopH = std::max(1, outputDesktopRect_.height());
    double scaleX = static_cast<double>(srcDesc.Width) / static_cast<double>(desktopW);
    double scaleY = static_cast<double>(srcDesc.Height) / static_cast<double>(desktopH);

    int relL = static_cast<int>(std::floor((roi.left - outputDesktopRect_.left) * scaleX));
    int relT = static_cast<int>(std::floor((roi.top - outputDesktopRect_.top) * scaleY));
    int relR = static_cast<int>(std::ceil((roi.right - outputDesktopRect_.left) * scaleX));
    int relB = static_cast<int>(std::ceil((roi.bottom - outputDesktopRect_.top) * scaleY));

    relL = std::max(0, std::min(static_cast<int>(srcDesc.Width) - 1, relL));
    relT = std::max(0, std::min(static_cast<int>(srcDesc.Height) - 1, relT));
    relR = std::max(relL + 1, std::min(static_cast<int>(srcDesc.Width), relR));
    relB = std::max(relT + 1, std::min(static_cast<int>(srcDesc.Height), relB));

    int cropW = relR - relL;
    int cropH = relB - relT;

    D3D11_TEXTURE2D_DESC stDesc{};
    stDesc.Width = static_cast<UINT>(cropW);
    stDesc.Height = static_cast<UINT>(cropH);
    stDesc.MipLevels = 1;
    stDesc.ArraySize = 1;
    stDesc.Format = srcDesc.Format;
    stDesc.SampleDesc.Count = 1;
    stDesc.Usage = D3D11_USAGE_STAGING;
    stDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device_->CreateTexture2D(&stDesc, nullptr, &staging))) return false;

    D3D11_BOX box{};
    box.left = static_cast<UINT>(relL);
    box.top = static_cast<UINT>(relT);
    box.right = static_cast<UINT>(relR);
    box.bottom = static_cast<UINT>(relB);
    box.front = 0;
    box.back = 1;

    context_->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, srcTex, 0, &box);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;

    outImg.width = cropW;
    outImg.height = cropH;
    outImg.screenX = outputDesktopRect_.left + static_cast<int>(std::round(relL / scaleX));
    outImg.screenY = outputDesktopRect_.top + static_cast<int>(std::round(relT / scaleY));
    outImg.bgra.resize(static_cast<size_t>(cropW) * cropH * 4);

    const uint8_t* srcRow = static_cast<const uint8_t*>(mapped.pData);
    uint8_t* dstRow = outImg.bgra.data();
    const size_t rowBytes = static_cast<size_t>(cropW) * 4;

    if (srcDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        // Windows 11 HDR desktop / HDR game (64bpp float RGBA -> 8-bit sRGB BGRA)
        for (int y = 0; y < cropH; ++y) {
            const auto* s16 = reinterpret_cast<const uint16_t*>(srcRow + y * mapped.RowPitch);
            uint8_t* d = dstRow + y * rowBytes;
            for (int x = 0; x < cropW; ++x) {
                d[x * 4 + 2] = linearHdrToSrgb8(halfToFloat(s16[x * 4 + 0]));
                d[x * 4 + 1] = linearHdrToSrgb8(halfToFloat(s16[x * 4 + 1]));
                d[x * 4 + 0] = linearHdrToSrgb8(halfToFloat(s16[x * 4 + 2]));
                d[x * 4 + 3] = 255;
            }
        }
    } else if (srcDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
        // 10-bit wide-color display
        for (int y = 0; y < cropH; ++y) {
            const auto* s32 = reinterpret_cast<const uint32_t*>(srcRow + y * mapped.RowPitch);
            uint8_t* d = dstRow + y * rowBytes;
            for (int x = 0; x < cropW; ++x) {
                uint32_t px = s32[x];
                d[x * 4 + 2] = static_cast<uint8_t>((px & 0x3FFu) >> 2);
                d[x * 4 + 1] = static_cast<uint8_t>(((px >> 10) & 0x3FFu) >> 2);
                d[x * 4 + 0] = static_cast<uint8_t>(((px >> 20) & 0x3FFu) >> 2);
                d[x * 4 + 3] = 255;
            }
        }
    } else if (srcDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
               srcDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
        for (int y = 0; y < cropH; ++y) {
            const uint8_t* s = srcRow + y * mapped.RowPitch;
            uint8_t* d = dstRow + y * rowBytes;
            for (int x = 0; x < cropW; ++x) {
                d[x * 4 + 0] = s[x * 4 + 2];
                d[x * 4 + 1] = s[x * 4 + 1];
                d[x * 4 + 2] = s[x * 4 + 0];
                d[x * 4 + 3] = 255;
            }
        }
    } else {
        // Standard DXGI_FORMAT_B8G8R8A8_UNORM / _SRGB
        for (int y = 0; y < cropH; ++y) {
            std::memcpy(dstRow + y * rowBytes, srcRow + y * mapped.RowPitch, rowBytes);
        }
    }
    context_->Unmap(staging.Get(), 0);
    return true;
}

bool ScreenCapture::tryCaptureDxgi(const RectI& roi, CapturedImage& outImg) {
    if (!duplication_) return false;

    ComPtr<ID3D11Texture2D> srcTex;
    bool acquired = false;
    bool gotFreshImage = false;

    // Drain non-image metadata / pointer-only frames (LastPresentTime == 0) within a tight budget.
    // If no fresh desktop image is presented (static desktop or pointer-only updates), return false
    // so captureAroundCursor uses live GDI BitBlt instead of ever serving a stale cachedFrame_!
    const uint64_t tStart = GetTickCount64();
    const uint64_t maxBudgetMs = outImg.isFullscreenApp ? 64ULL : 32ULL;
    const int maxAttempts = outImg.isFullscreenApp ? 6 : 4;
    for (int attempt = 0; attempt < maxAttempts; ++attempt) {
        uint64_t elapsed = GetTickCount64() - tStart;
        if (attempt > 0 && elapsed >= maxBudgetMs) break;

        DXGI_OUTDUPL_FRAME_INFO frameInfo{};
        ComPtr<IDXGIResource> desktopRes;
        UINT timeoutMs = (attempt == 0)
            ? (outImg.isFullscreenApp ? 40u : 16u)
            : static_cast<UINT>(std::min<uint64_t>(16ULL, maxBudgetMs - elapsed));

        HRESULT hr = duplication_->AcquireNextFrame(timeoutMs, &frameInfo, &desktopRes);
        if (SUCCEEDED(hr)) {
            if (frameInfo.LastPresentTime.QuadPart == 0) {
                desktopRes.Reset();
                duplication_->ReleaseFrame();
                continue;
            }
            acquired = true;
            if (SUCCEEDED(desktopRes.As(&srcTex))) {
                gotFreshImage = true;
            }
            break;
        } else if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            break;
        } else {
            // Access lost / GPU reset (e.g., resolution switch, HDR toggle, monitor change, UAC/lock)
            bool devLost = (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET);
            releaseDuplicator(devLost);
            return false;
        }
    }

    if (!gotFreshImage || !srcTex) {
        if (acquired) {
            srcTex.Reset();
            duplication_->ReleaseFrame();
        }
        return false;
    }

    bool ok = copyTextureRoiToImage(srcTex.Get(), roi, outImg);
    if (ok) {
        if (isAllBlackBgra(outImg.bgra)) {
            // Guard against GPU drivers returning an uninitialized/glitch all-black DXGI surface:
            // never cache it; let captureAroundCursor verify via BitBlt (if the screen is truly black,
            // BitBlt will return the authentic live image anyway).
            outImg.bgra.clear();
            outImg.width = 0;
            outImg.height = 0;
            ok = false;
        } else {
            D3D11_TEXTURE2D_DESC srcDesc{};
            srcTex->GetDesc(&srcDesc);
            if (!cachedFrame_ || static_cast<int>(srcDesc.Width) != outputWidth_ ||
                static_cast<int>(srcDesc.Height) != outputHeight_ || cachedFormat_ != srcDesc.Format) {
                outputWidth_ = static_cast<int>(srcDesc.Width);
                outputHeight_ = static_cast<int>(srcDesc.Height);
                cachedFormat_ = srcDesc.Format;
                D3D11_TEXTURE2D_DESC cd = srcDesc;
                cd.BindFlags = 0;
                cd.MiscFlags = 0;
                cd.Usage = D3D11_USAGE_DEFAULT;
                cd.CPUAccessFlags = 0;
                cachedFrame_.Reset();
                hasCachedFrame_ = false;
                device_->CreateTexture2D(&cd, nullptr, &cachedFrame_);
            }
            if (cachedFrame_) {
                context_->CopyResource(cachedFrame_.Get(), srcTex.Get());
                hasCachedFrame_ = true;
                cachedFrameTick_ = GetTickCount64();
                cachedFullscreenHwnd_ = outImg.isFullscreenApp ? GetForegroundWindow() : nullptr;
            }
        }
    }

    if (acquired) {
        srcTex.Reset();
        duplication_->ReleaseFrame();
    }
    return ok;
}

bool ScreenCapture::tryCopyRecentCachedFullscreenFrame(const RectI& roi, CapturedImage& outImg) {
    if (!outImg.isFullscreenApp || !hasCachedFrame_ || !cachedFrame_) return false;
    const uint64_t ageMs = GetTickCount64() - cachedFrameTick_;
    if (ageMs > 5000ULL) return false;
    HWND fg = GetForegroundWindow();
    if (!fg || fg != cachedFullscreenHwnd_) return false;
    if (!copyTextureRoiToImage(cachedFrame_.Get(), roi, outImg)) return false;
    if (isAllBlackBgra(outImg.bgra)) {
        outImg.bgra.clear();
        outImg.width = 0;
        outImg.height = 0;
        return false;
    }
    return true;
}

bool ScreenCapture::captureBitBlt(const RectI& roi, CapturedImage& outImg) {
    int w = roi.width();
    int h = roi.height();
    if (w <= 0 || h <= 0) return false;

    HDC screenDc = GetDC(nullptr);
    if (!screenDc) return false;
    HDC memDc = CreateCompatibleDC(screenDc);
    if (!memDc) {
        ReleaseDC(nullptr, screenDc);
        return false;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; // Top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    if (bmp && bits) {
        HGDIOBJ old = SelectObject(memDc, bmp);
        BOOL bltOk = BitBlt(memDc, 0, 0, w, h, screenDc, roi.left, roi.top, SRCCOPY | CAPTUREBLT);
        if (!bltOk) {
            bltOk = BitBlt(memDc, 0, 0, w, h, screenDc, roi.left, roi.top, SRCCOPY);
        }
        if (bltOk) {
            outImg.width = w;
            outImg.height = h;
            outImg.screenX = roi.left;
            outImg.screenY = roi.top;
            outImg.bgra.resize(static_cast<size_t>(w) * h * 4);
            std::memcpy(outImg.bgra.data(), bits, outImg.bgra.size());
            // Ensure alpha = 255 for GDI BitBlt output
            for (size_t i = 3; i < outImg.bgra.size(); i += 4) {
                outImg.bgra[i] = 255;
            }
            ok = true;
        }
        SelectObject(memDc, old);
    }
    if (bmp) DeleteObject(bmp);

    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
    return ok;
}

bool ScreenCapture::captureWindowFallback(int cursorX, int cursorY, const RectI& roi, CapturedImage& outImg) {
    POINT pt{ cursorX, cursorY };
    HWND target = WindowFromPoint(pt);
    if (!target) return false;
    HWND root = GetAncestor(target, GA_ROOT);
    if (root) target = root;

    RECT wr{};
    if (!GetWindowRect(target, &wr)) return false;
    int ww = wr.right - wr.left;
    int wh = wr.bottom - wr.top;
    if (ww <= 0 || wh <= 0 || ww > 8192 || wh > 8192) return false;

    HDC sdc = GetDC(nullptr);
    if (!sdc) return false;
    HDC mdc = CreateCompatibleDC(sdc);
    if (!mdc) { ReleaseDC(nullptr, sdc); return false; }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = ww;
    bmi.bmiHeader.biHeight = -wh;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(mdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    if (bmp && bits) {
        HGDIOBJ old = SelectObject(mdc, bmp);
        BOOL prOk = PrintWindow(target, mdc, PW_RENDERFULLCONTENT);
        if (!prOk) prOk = PrintWindow(target, mdc, 0);
        if (prOk) {
            int cl = std::max<int>(wr.left, roi.left);
            int ct = std::max<int>(wr.top, roi.top);
            int cr = std::min<int>(wr.right, roi.right);
            int cb = std::min<int>(wr.bottom, roi.bottom);
            if (cr > cl && cb > ct) {
                int cw = cr - cl;
                int ch = cb - ct;
                int ox = cl - wr.left;
                int oy = ct - wr.top;
                outImg.width = cw;
                outImg.height = ch;
                outImg.screenX = cl;
                outImg.screenY = ct;
                outImg.bgra.resize(static_cast<size_t>(cw) * ch * 4);
                const auto* src = static_cast<const uint8_t*>(bits);
                for (int y = 0; y < ch; ++y) {
                    const uint8_t* sRow = src + (static_cast<size_t>(oy + y) * ww + ox) * 4;
                    uint8_t* dRow = outImg.bgra.data() + static_cast<size_t>(y) * cw * 4;
                    std::memcpy(dRow, sRow, static_cast<size_t>(cw) * 4);
                    for (int x = 0; x < cw; ++x) dRow[x * 4 + 3] = 255;
                }
                ok = true;
            }
        }
        SelectObject(mdc, old);
    }
    if (bmp) DeleteObject(bmp);

    DeleteDC(mdc);
    ReleaseDC(nullptr, sdc);
    return ok;
}

bool ScreenCapture::captureAroundCursor(int cursorX, int cursorY, CapturedImage& outImg) {
    std::lock_guard<std::mutex> lock(mu_);

    uint64_t g = invalidGen_.load(std::memory_order_acquire);
    if (g != appliedGen_) {
        releaseDuplicator(true);
        appliedGen_ = g;
    }

    POINT pt{ cursorX, cursorY };
    HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hMon, &mi)) {
        return false;
    }

    uint32_t dpi = queryMonitorDpi(hMon);
    float dpiScale = static_cast<float>(dpi) / 96.0f;

    outImg = CapturedImage{};
    outImg.cursorX = cursorX;
    outImg.cursorY = cursorY;
    outImg.dpi = dpi;
    outImg.monitorRect = { mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom };
    outImg.workRect = { mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom };
    outImg.isFullscreenApp = detectFullscreenOnMonitor(hMon, mi.rcMonitor);
    outImg.foregroundHwnd = reinterpret_cast<uintptr_t>(GetForegroundWindow());
    captureScreenContextAtCursor(cursorX, cursorY, outImg.monitorRect, outImg.isFullscreenApp,
                                 outImg.context, &outImg.targetRootHwnd);

    // Generous visual-context ROI (~1680 x 960 DIPs centered on cursor) so both:
    //  1) WinRT OCR can slice a fast 1680 x 480 DIP strip around the cursor with zero latency cost, AND
    //  2) Vision LLMs can see rich surrounding UI/game/desktop/web visuals (menus, icons, artwork, player bars)
    //     captured atomically from the exact same frame before HoverDict's popup appears!
    int halfW = static_cast<int>(840.0f * dpiScale);
    int halfH = static_cast<int>(480.0f * dpiScale);

    RectI roi;
    roi.left   = std::max(outImg.monitorRect.left,   cursorX - halfW);
    roi.top    = std::max(outImg.monitorRect.top,    cursorY - halfH);
    roi.right  = std::min(outImg.monitorRect.right,  cursorX + halfW);
    roi.bottom = std::min(outImg.monitorRect.bottom, cursorY + halfH);

    // Rebalance if clamped near monitor edge so we keep full capture width/height when possible
    int targetW = std::min(halfW * 2, outImg.monitorRect.width());
    int targetH = std::min(halfH * 2, outImg.monitorRect.height());
    if (roi.width() < targetW) {
        if (roi.left == outImg.monitorRect.left) roi.right = std::min(outImg.monitorRect.right, roi.left + targetW);
        else roi.left = std::max(outImg.monitorRect.left, roi.right - targetW);
    }
    if (roi.height() < targetH) {
        if (roi.top == outImg.monitorRect.top) roi.bottom = std::min(outImg.monitorRect.bottom, roi.top + targetH);
        else roi.top = std::max(outImg.monitorRect.top, roi.bottom - targetH);
    }

    // Try DXGI Desktop Duplication first (works on FSO & non-native fullscreen games)
    std::wstring devName(mi.szDevice);
    if (ensureDuplicatorForMonitor(hMon, devName)) {
        if (tryCaptureDxgi(roi, outImg)) {
            outImg.capturedViaDxgi = true;
            outImg.capturedHdr = (cachedFormat_ == DXGI_FORMAT_R16G16B16A16_FLOAT);
            return true;
        }
        // Retry once if access was lost due to a fullscreen resolution switch
        if (!duplication_ && ensureDuplicatorForMonitor(hMon, devName)) {
            if (tryCaptureDxgi(roi, outImg)) {
                outImg.capturedViaDxgi = true;
                outImg.capturedHdr = (cachedFormat_ == DXGI_FORMAT_R16G16B16A16_FLOAT);
                return true;
            }
        }
    }

    // Fallback 1: fast GDI BitBlt (instant & always 100% live on static desktop/browser/PDF/FSO)
    if (captureBitBlt(roi, outImg)) {
        if (outImg.isFullscreenApp && isAllBlackBgra(outImg.bgra)) {
            CapturedImage cachedImg = outImg;
            cachedImg.bgra.clear();
            cachedImg.width = 0;
            cachedImg.height = 0;
            if (tryCopyRecentCachedFullscreenFrame(roi, cachedImg)) {
                cachedImg.capturedViaDxgi = true;
                cachedImg.capturedHdr = (cachedFormat_ == DXGI_FORMAT_R16G16B16A16_FLOAT);
                outImg = std::move(cachedImg);
            }
        }
        return true;
    }

    // Fallback 2: recent cached DXGI frame ONLY for fullscreen exclusive apps when BitBlt fails
    if (tryCopyRecentCachedFullscreenFrame(roi, outImg)) {
        outImg.capturedViaDxgi = true;
        outImg.capturedHdr = (cachedFormat_ == DXGI_FORMAT_R16G16B16A16_FLOAT);
        return true;
    }

    // Fallback 3: direct PrintWindow capture of the window under cursor
    return captureWindowFallback(cursorX, cursorY, roi, outImg);
}

bool ScreenCapture::tryCaptureFreshPatchDxgi(const RectI& patchRect, CapturedImage& outPatch, bool& outUnchanged) {
    outUnchanged = false;
    if (patchRect.empty()) return false;

    std::unique_lock<std::mutex> lock(mu_, std::try_to_lock);
    if (!lock.owns_lock()) return false;

    uint64_t g = invalidGen_.load(std::memory_order_acquire);
    if (g != appliedGen_) return false;
    if (!duplication_ || !device_ || !context_) return false;

    if (patchRect.right <= outputDesktopRect_.left || patchRect.left >= outputDesktopRect_.right ||
        patchRect.bottom <= outputDesktopRect_.top || patchRect.top >= outputDesktopRect_.bottom) {
        return false;
    }

    ComPtr<ID3D11Texture2D> srcTex;
    bool acquired = false;
    bool gotFreshImage = false;

    for (int attempt = 0; attempt < 3; ++attempt) {
        DXGI_OUTDUPL_FRAME_INFO frameInfo{};
        ComPtr<IDXGIResource> desktopRes;
        HRESULT hr = duplication_->AcquireNextFrame(0, &frameInfo, &desktopRes);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            outUnchanged = true;
            return true;
        }
        if (FAILED(hr)) {
            bool devLost = (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET);
            releaseDuplicator(devLost);
            return false;
        }
        if (frameInfo.LastPresentTime.QuadPart == 0) {
            desktopRes.Reset();
            duplication_->ReleaseFrame();
            continue;
        }
        acquired = true;
        if (SUCCEEDED(desktopRes.As(&srcTex))) {
            gotFreshImage = true;
        }
        break;
    }

    if (!gotFreshImage || !srcTex) {
        if (acquired) {
            srcTex.Reset();
            duplication_->ReleaseFrame();
        }
        outUnchanged = true;
        return true;
    }

    outPatch = CapturedImage{};
    bool ok = copyTextureRoiToImage(srcTex.Get(), patchRect, outPatch);
    if (ok) {
        if (isAllBlackBgra(outPatch.bgra)) {
            outPatch.bgra.clear();
            outPatch.width = 0;
            outPatch.height = 0;
            ok = false;
        } else if (cachedFrame_) {
            D3D11_TEXTURE2D_DESC srcDesc{};
            srcTex->GetDesc(&srcDesc);
            if (static_cast<int>(srcDesc.Width) == outputWidth_ &&
                static_cast<int>(srcDesc.Height) == outputHeight_ &&
                cachedFormat_ == srcDesc.Format) {
                context_->CopyResource(cachedFrame_.Get(), srcTex.Get());
                hasCachedFrame_ = true;
                cachedFrameTick_ = GetTickCount64();
            }
        }
    }

    if (acquired) {
        srcTex.Reset();
        duplication_->ReleaseFrame();
    }
    return ok;
}

bool ScreenCapture::encodeRoiWithCursorMarkerJpeg(const CapturedImage& img,
                                                  std::vector<uint8_t>& outJpeg,
                                                  int maxWidth,
                                                  int jpegQuality,
                                                  const RectI* focusScreenRect,
                                                  VlmCropMode cropMode,
                                                  int maxHeight) {
    if (!img.valid()) return false;

    const float dpiScale = std::max(1.0f, static_cast<float>(img.dpi) / 96.0f);
    const int cursorImgX = img.cursorX - img.screenX;
    const int cursorImgY = img.cursorY - img.screenY;

    int cropL = 0;
    int cropT = 0;
    int cropR = img.width;
    int cropB = img.height;

    if (cropMode == VlmCropMode::ProseParagraph && focusScreenRect && !focusScreenRect->empty()) {
        // Prose/sentence mode: keep the full paragraph razor-sharp while preserving generous
        // surrounding visual margins (>= 720 x 400 DIPs around cursor) so the VLM also sees
        // scene cues (game subtitle box, browser dialog, IDE editor, PDF figure, etc.).
        const int padX = static_cast<int>(std::round(64.0f * dpiScale));
        const int padY = static_cast<int>(std::round(72.0f * dpiScale));
        const int minCurX = static_cast<int>(std::round(360.0f * dpiScale));
        const int minCurY = static_cast<int>(std::round(200.0f * dpiScale));

        int fL = std::min(focusScreenRect->left - img.screenX - padX, cursorImgX - minCurX);
        int fT = std::min(focusScreenRect->top - img.screenY - padY, cursorImgY - minCurY);
        int fR = std::max(focusScreenRect->right - img.screenX + padX, cursorImgX + minCurX);
        int fB = std::max(focusScreenRect->bottom - img.screenY + padY, cursorImgY + minCurY);

        cropL = std::max(0, std::min(img.width - 1, fL));
        cropT = std::max(0, std::min(img.height - 1, fT));
        cropR = std::max(cropL + 1, std::min(img.width, fR));
        cropB = std::max(cropT + 1, std::min(img.height, fB));
    } else {
        // VisualScene mode (confirmed non-sentence UI button, game menu/HUD, music player, desktop icon, web UI):
        // preserve a broad 1280 x 720 DIP visual context around the cursor.
        // VisionFallback mode (WinRT OCR missed — e.g. tiny dense serif PDF, unselected Arabic/CJK/Kana, or stylized UI):
        // use a balanced 960 x 520 DIP crop so small glyphs keep ~33% more pixel detail on HiDPI screens while still
        // showing the full surrounding paragraph or UI controls.
        int boundL = 0;
        int boundT = 0;
        int boundR = img.width;
        int boundB = img.height;

        if (img.context.surfaceKind == "window" && !img.context.targetWindowRect.empty()) {
            int wL = std::max(0, img.context.targetWindowRect.left - img.screenX);
            int wT = std::max(0, img.context.targetWindowRect.top - img.screenY);
            int wR = std::min(img.width, img.context.targetWindowRect.right - img.screenX);
            int wB = std::min(img.height, img.context.targetWindowRect.bottom - img.screenY);
            const int minAppW = static_cast<int>(std::round(420.0f * dpiScale));
            const int minAppH = static_cast<int>(std::round(260.0f * dpiScale));
            if (cursorImgX >= wL && cursorImgX <= wR && cursorImgY >= wT && cursorImgY <= wB &&
                (wR - wL) >= minAppW && (wB - wT) >= minAppH) {
                boundL = wL;
                boundT = wT;
                boundR = wR;
                boundB = wB;
            }
        }

        const float halfWDips = (cropMode == VlmCropMode::VisionFallback) ? 480.0f : 640.0f;
        const float halfHDips = (cropMode == VlmCropMode::VisionFallback) ? 260.0f : 360.0f;
        const int halfW = static_cast<int>(std::round(halfWDips * dpiScale));
        const int halfH = static_cast<int>(std::round(halfHDips * dpiScale));
        cropL = std::max(boundL, std::min(boundR - 1, cursorImgX - halfW));
        cropT = std::max(boundT, std::min(boundB - 1, cursorImgY - halfH));
        cropR = std::max(cropL + 1, std::min(boundR, cursorImgX + halfW));
        cropB = std::max(cropT + 1, std::min(boundB, cursorImgY + halfH));

        // Rebalance near window/monitor edges to keep maximum visual scene coverage
        const int wantW = std::min(halfW * 2, boundR - boundL);
        const int wantH = std::min(halfH * 2, boundB - boundT);
        if (cropR - cropL < wantW) {
            if (cropL == boundL) cropR = std::min(boundR, boundL + wantW);
            else cropL = std::max(boundL, cropR - wantW);
        }
        if (cropB - cropT < wantH) {
            if (cropT == boundT) cropB = std::min(boundB, boundT + wantH);
            else cropT = std::max(boundT, cropB - wantH);
        }
    }

    const int cropW = cropR - cropL;
    const int cropH = cropB - cropT;

    // Optionally downscale for compact/fast VLM upload while preserving crisp text readability
    double scale = 1.0;
    if (maxWidth > 0 && cropW > maxWidth) {
        scale = std::min(scale, static_cast<double>(maxWidth) / static_cast<double>(cropW));
    }
    if (maxHeight > 0 && cropH > maxHeight) {
        scale = std::min(scale, static_cast<double>(maxHeight) / static_cast<double>(cropH));
    }
    const int dstW = std::max(1, static_cast<int>(std::round(cropW * scale)));
    const int dstH = std::max(1, static_cast<int>(std::round(cropH * scale)));
    const double scaleX = static_cast<double>(dstW) / static_cast<double>(cropW);
    const double scaleY = static_cast<double>(dstH) / static_cast<double>(cropH);

    std::vector<uint8_t> buf(static_cast<size_t>(dstW) * dstH * 4);
    if (dstW == cropW && dstH == cropH) {
        const size_t rowBytes = static_cast<size_t>(cropW) * 4;
        for (int y = 0; y < cropH; ++y) {
            const uint8_t* sRow = img.bgra.data() + (static_cast<size_t>(cropT + y) * img.width + cropL) * 4;
            uint8_t* dRow = buf.data() + static_cast<size_t>(y) * rowBytes;
            std::memcpy(dRow, sRow, rowBytes);
        }
    } else {
        // Fast bilinear downscale over cropped sub-rect
        for (int y = 0; y < dstH; ++y) {
            double sy = static_cast<double>(cropT) + (y + 0.5) / scaleY - 0.5;
            int y0 = std::max(cropT, std::min(cropB - 1, static_cast<int>(std::floor(sy))));
            int y1 = std::min(cropB - 1, y0 + 1);
            double fy = std::max(0.0, std::min(1.0, sy - y0));
            for (int x = 0; x < dstW; ++x) {
                double sx = static_cast<double>(cropL) + (x + 0.5) / scaleX - 0.5;
                int x0 = std::max(cropL, std::min(cropR - 1, static_cast<int>(std::floor(sx))));
                int x1 = std::min(cropR - 1, x0 + 1);
                double fx = std::max(0.0, std::min(1.0, sx - x0));

                const uint8_t* p00 = &img.bgra[(y0 * img.width + x0) * 4];
                const uint8_t* p10 = &img.bgra[(y0 * img.width + x1) * 4];
                const uint8_t* p01 = &img.bgra[(y1 * img.width + x0) * 4];
                const uint8_t* p11 = &img.bgra[(y1 * img.width + x1) * 4];
                uint8_t* dst = &buf[(y * dstW + x) * 4];
                for (int c = 0; c < 3; ++c) {
                    double v = (1 - fx) * (1 - fy) * p00[c] + fx * (1 - fy) * p10[c] +
                               (1 - fx) * fy * p01[c] + fx * fy * p11[c];
                    dst[c] = static_cast<uint8_t>(std::max(0.0, std::min(255.0, v)));
                }
                dst[3] = 255;
            }
        }
    }

    // Draw a crisp hollow crimson ring + small outer cross ticks at the exact cursor coordinate.
    // The hollow center keeps every letter under the cursor 100% legible to the Vision LLM!
    int cx = static_cast<int>(std::round((cursorImgX - cropL) * scaleX));
    int cy = static_cast<int>(std::round((cursorImgY - cropT) * scaleY));

    auto blendPixel = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b, float a) {
        if (x < 0 || y < 0 || x >= dstW || y >= dstH) return;
        uint8_t* p = &buf[(y * dstW + x) * 4];
        p[0] = static_cast<uint8_t>(p[0] * (1.0f - a) + b * a);
        p[1] = static_cast<uint8_t>(p[1] * (1.0f - a) + g * a);
        p[2] = static_cast<uint8_t>(p[2] * (1.0f - a) + r * a);
        p[3] = 255;
    };

    const float outerR = 14.0f;
    const float innerR = 11.5f;
    for (int dy = -16; dy <= 16; ++dy) {
        for (int dx = -16; dx <= 16; ++dx) {
            float d = std::sqrt(static_cast<float>(dx * dx + dy * dy));
            if (d >= innerR && d <= outerR) {
                blendPixel(cx + dx, cy + dy, 255, 45, 85, 0.92f);
            } else if (d > outerR && d <= outerR + 1.4f) {
                blendPixel(cx + dx, cy + dy, 255, 255, 255, 0.65f);
            }
        }
    }
    // Tiny center dot (1.5px) + 4 outer tick marks
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            blendPixel(cx + dx, cy + dy, 255, 45, 85, 0.75f);
        }
    }
    for (int k = 16; k <= 22; ++k) {
        blendPixel(cx + k, cy, 255, 45, 85, 0.9f);
        blendPixel(cx - k, cy, 255, 45, 85, 0.9f);
        blendPixel(cx, cy + k, 255, 45, 85, 0.9f);
        blendPixel(cx, cy - k, 255, 45, 85, 0.9f);
    }

    // Encode to JPEG in memory using Windows Imaging Component (WIC)
    ComPtr<IWICImagingFactory> wic;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&wic));
    if (FAILED(hr)) return false;

    ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))) return false;

    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder))) return false;
    if (FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;

    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    if (FAILED(encoder->CreateNewFrame(&frame, &props))) return false;

    PROPBAG2 opt{};
    opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
    VARIANT var{};
    var.vt = VT_R4;
    var.fltVal = std::max(0.1f, std::min(1.0f, static_cast<float>(jpegQuality) / 100.0f));
    props->Write(1, &opt, &var);

    if (FAILED(frame->Initialize(props.Get()))) return false;
    if (FAILED(frame->SetSize(static_cast<UINT>(dstW), static_cast<UINT>(dstH)))) return false;

    WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
    if (FAILED(frame->SetPixelFormat(&pf))) return false;

    // Convert BGRA -> BGR24 for JPEG encoder
    std::vector<uint8_t> bgr(static_cast<size_t>(dstW) * dstH * 3);
    for (size_t i = 0, j = 0; i < buf.size(); i += 4, j += 3) {
        bgr[j]     = buf[i];
        bgr[j + 1] = buf[i + 1];
        bgr[j + 2] = buf[i + 2];
    }

    UINT stride = static_cast<UINT>(dstW * 3);
    if (FAILED(frame->WritePixels(static_cast<UINT>(dstH), stride,
                                  static_cast<UINT>(bgr.size()), bgr.data()))) {
        return false;
    }
    if (FAILED(frame->Commit())) return false;
    if (FAILED(encoder->Commit())) return false;

    STATSTG stat{};
    if (FAILED(stream->Stat(&stat, STATFLAG_NONAME))) return false;
    size_t sz = static_cast<size_t>(stat.cbSize.QuadPart);
    outJpeg.resize(sz);

    LARGE_INTEGER zero{};
    stream->Seek(zero, STREAM_SEEK_SET, nullptr);
    ULONG read = 0;
    if (FAILED(stream->Read(outJpeg.data(), static_cast<ULONG>(sz), &read))) return false;
    outJpeg.resize(read);
    return !outJpeg.empty();
}

} // namespace hoverdict
