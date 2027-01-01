#include "capture/win/screen_capture_win.h"
#include "capture/win/screen_context_win.h"
#include "capture/win/wgc_capture_win.h"
#include "common/log.h"
#include "platform/platform.h"
#include "platform/win/win32_window_utils.h"

#include <algorithm>
#include <cmath>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

void populateSceneWindowContextWin32(HWND hRoot, DWORD rootPid, const RectI& clippedRect,
                                     bool isFullscreenApp, ScreenContext& outCtx);

namespace {

bool isAllBlackBgra(const std::vector<uint8_t>& bgra) {
    if (bgra.empty()) return true;
    for (size_t i = 0; i + 3 < bgra.size(); i += 4) {
        if ((bgra[i] | bgra[i + 1] | bgra[i + 2]) != 0) return false;
    }
    return true;
}

// Single-pass row copy + alpha=255 + non-black RGB check (eliminates 3 separate memory sweeps).
bool copyBgraRowsForceAlphaAndCheckNonBlack(const uint8_t* srcBase,
                                            size_t srcStrideBytes,
                                            int w,
                                            int h,
                                            std::vector<uint8_t>& dstBgra) {
    const size_t rowBytes = static_cast<size_t>(w) * 4;
    dstBgra.resize(rowBytes * static_cast<size_t>(h));
    uint64_t anyRgbBits = 0;
    constexpr uint64_t kAlphaMask64 = 0xFF000000FF000000ULL;
    constexpr uint64_t kRgbMask64   = 0x00FFFFFF00FFFFFFULL;

    for (int y = 0; y < h; ++y) {
        const uint8_t* sRow = srcBase + static_cast<size_t>(y) * srcStrideBytes;
        uint8_t* dRow = dstBgra.data() + static_cast<size_t>(y) * rowBytes;
        int x = 0;
        for (; x + 1 < w; x += 2) {
            uint64_t pair = 0;
            std::memcpy(&pair, sRow + static_cast<size_t>(x) * 4, sizeof(uint64_t));
            anyRgbBits |= (pair & kRgbMask64);
            pair |= kAlphaMask64;
            std::memcpy(dRow + static_cast<size_t>(x) * 4, &pair, sizeof(uint64_t));
        }
        if (x < w) {
            uint32_t px = 0;
            std::memcpy(&px, sRow + static_cast<size_t>(x) * 4, sizeof(uint32_t));
            anyRgbBits |= (px & 0x00FFFFFFu);
            px |= 0xFF000000u;
            std::memcpy(dRow + static_cast<size_t>(x) * 4, &px, sizeof(uint32_t));
        }
    }
    return anyRgbBits != 0;
}

HWND findCapturableRootWindowAtPoint(POINT pt) {
    HWND target = WindowFromPoint(pt);
    if (HWND root = target ? GetAncestor(target, GA_ROOT) : nullptr) target = root;
    if (target && (platform::win32::isHoverDictOverlayWindow(target) ||
                   !IsWindowVisible(target) || IsIconic(target) ||
                   platform::win32::isWindowCloaked(target))) {
        target = platform::win32::findWindowBelowHoverDict(target, pt, true, true, true, true);
    }
    return target;
}

} // namespace

bool ScreenCapture::DibBuffer::ensure(int w, int h) {
    if (w <= 0 || h <= 0) return false;
    if (memDc && bmp && bits && w <= capW && h <= capH &&
        capW <= std::max(w * 2, w + 512) && capH <= std::max(h * 2, h + 384)) {
        return true;
    }
    release();
    memDc = CreateCompatibleDC(nullptr);
    if (!memDc) return false;
    const int allocW = ((w + 63) / 64) * 64;
    const int allocH = ((h + 63) / 64) * 64;
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = allocW;
    bmi.bmiHeader.biHeight = -allocH; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* rawBits = nullptr;
    bmp = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &rawBits, nullptr, 0);
    if (!bmp || !rawBits) {
        release();
        return false;
    }
    oldObj = SelectObject(memDc, bmp);
    bits = static_cast<uint8_t*>(rawBits);
    capW = allocW;
    capH = allocH;
    return true;
}

void ScreenCapture::DibBuffer::release() {
    if (memDc && oldObj) SelectObject(memDc, oldObj);
    oldObj = nullptr;
    if (bmp) { DeleteObject(bmp); bmp = nullptr; }
    if (memDc) { DeleteDC(memDc); memDc = nullptr; }
    bits = nullptr;
    capW = 0;
    capH = 0;
}

ScreenCapture::ScreenCapture() = default;
ScreenCapture::~ScreenCapture() { releaseDuplicator(true); }

void ScreenCapture::setDuplicatorActivatedCallback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(cbMu_);
    onDuplicatorActivated_ = std::move(cb);
}

void ScreenCapture::fireDuplicatorActivated() {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lk(cbMu_);
        cb = onDuplicatorActivated_;
    }
    if (cb) cb();
}

void ScreenCapture::invalidate() {
    uint64_t g = invalidGen_.fetch_add(1, std::memory_order_acq_rel) + 1;
    std::unique_lock<std::mutex> lock(mu_, std::try_to_lock);
    if (lock.owns_lock()) {
        releaseDuplicator(true);
        appliedGen_ = g;
    }
}

void ScreenCapture::releaseIdleDuplicator(uint64_t idleMs) {
    std::unique_lock<std::mutex> lock(mu_, std::try_to_lock);
    if (!lock.owns_lock()) return;
    const uint64_t now = GetTickCount64();

    if (bitBltDib_.valid() &&
        (lastBitBltUseTick_ == 0 || (now >= lastBitBltUseTick_ && (now - lastBitBltUseTick_) >= idleMs))) {
        bitBltDib_.release();
        lastBitBltUseTick_ = 0;
    }

    const bool deviceIdleExpired =
        (idleMs >= 120000ULL) ||
        (lastDeviceUseTick_ == 0) ||
        (now >= lastDeviceUseTick_ && (now - lastDeviceUseTick_) >= 120000ULL);

    if (duplication_) {
        if (lastDuplicatorUseTick_ == 0 ||
            (now >= lastDuplicatorUseTick_ && (now - lastDuplicatorUseTick_) >= idleMs)) {
            releaseDuplicator(/*resetDevice=*/deviceIdleExpired);
        }
    } else if (device_ && deviceIdleExpired) {
        releaseDuplicator(/*resetDevice=*/true);
    }
}

uint64_t ScreenCapture::nextIdleReleaseDeadlineMs(uint64_t idleMs, bool deferDuplicatorRelease) const {
    if (deferDuplicatorRelease) return 0;
    const uint64_t monoNow = platform::monotonicMs();
    std::unique_lock<std::mutex> lock(mu_, std::try_to_lock);
    if (!lock.owns_lock()) return std::max<uint64_t>(1ULL, monoNow + idleMs);
    const uint64_t tickNow = GetTickCount64();
    uint64_t earliest = 0;
    auto merge = [&](uint64_t lastTick, uint64_t waitMs) {
        const uint64_t rem = (lastTick > 0 && tickNow < lastTick + waitMs) ? (lastTick + waitMs - tickNow) : 0;
        const uint64_t dl = std::max<uint64_t>(1ULL, monoNow + rem);
        if (earliest == 0 || dl < earliest) earliest = dl;
    };
    if (duplication_) merge(lastDuplicatorUseTick_, idleMs);
    if (bitBltDib_.valid()) merge(lastBitBltUseTick_, idleMs);
    if (device_) merge(lastDeviceUseTick_, 120000ULL);
    return earliest;
}

void ScreenCapture::releaseDuplicator(bool resetDevice) {
    duplication_.Reset();
    cachedFrame_.Reset();
    stagingTex_.Reset();
    stagingW_ = 0;
    stagingH_ = 0;
    stagingFmt_ = DXGI_FORMAT_UNKNOWN;
    lastDxgiFormat_ = DXGI_FORMAT_UNKNOWN;
    cachedFormat_ = DXGI_FORMAT_UNKNOWN;
    hasCachedFrame_ = false;
    cachedFrameTick_ = 0;
    lastDuplicatorUseTick_ = 0;
    cachedFullscreenHwnd_ = nullptr;
    activeDeviceName_.clear();
    outputWidth_ = 0;
    outputHeight_ = 0;
    if (resetDevice) {
        bitBltDib_.release();
        lastBitBltUseTick_ = 0;
        lastDeviceUseTick_ = 0;
        monitorHdrCache_.clear();
        monitorSdrWhiteCache_.clear();
        if (context_) { context_->ClearState(); context_->Flush(); }
        context_.Reset();
        device_.Reset();
    }
}

bool ScreenCapture::isMonitorHdr(const std::wstring& deviceName) {
    if (auto it = monitorHdrCache_.find(deviceName); it != monitorHdrCache_.end()) {
        return it->second;
    }
    bool hdr = false;
    ComPtr<IDXGIFactory1> factory;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory) {
        for (UINT ai = 0; ; ++ai) {
            ComPtr<IDXGIAdapter1> ad;
            if (factory->EnumAdapters1(ai, &ad) == DXGI_ERROR_NOT_FOUND) break;
            for (UINT oi = 0; ; ++oi) {
                ComPtr<IDXGIOutput> output;
                if (ad->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND) break;
                DXGI_OUTPUT_DESC desc{};
                if (FAILED(output->GetDesc(&desc)) || !desc.AttachedToDesktop || deviceName != desc.DeviceName) continue;
                ComPtr<IDXGIOutput6> output6;
                if (SUCCEEDED(output.As(&output6)) && output6) {
                    DXGI_OUTPUT_DESC1 desc1{};
                    if (SUCCEEDED(output6->GetDesc1(&desc1))) {
                        hdr = (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
                    }
                }
                monitorHdrCache_[deviceName] = hdr;
                return hdr;
            }
        }
    }
    monitorHdrCache_[deviceName] = hdr;
    return hdr;
}

float ScreenCapture::queryMonitorSdrWhiteScale(const std::wstring& deviceName) {
    if (auto it = monitorSdrWhiteCache_.find(deviceName); it != monitorSdrWhiteCache_.end()) {
        return it->second;
    }
    float scale = isMonitorHdr(deviceName) ? 2.5f : 1.0f;
    UINT32 numPaths = 0, numModes = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &numPaths, &numModes) == ERROR_SUCCESS && numPaths > 0) {
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(numPaths);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(numModes);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &numPaths, paths.data(), &numModes, modes.data(), nullptr) == ERROR_SUCCESS) {
            for (UINT32 i = 0; i < numPaths; ++i) {
                DISPLAYCONFIG_SOURCE_DEVICE_NAME srcName{};
                srcName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                srcName.header.size = sizeof(srcName);
                srcName.header.adapterId = paths[i].sourceInfo.adapterId;
                srcName.header.id = paths[i].sourceInfo.id;
                if (DisplayConfigGetDeviceInfo(&srcName.header) != ERROR_SUCCESS ||
                    deviceName != srcName.viewGdiDeviceName) {
                    continue;
                }
                DISPLAYCONFIG_SDR_WHITE_LEVEL whiteLevel{};
                whiteLevel.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
                whiteLevel.header.size = sizeof(whiteLevel);
                whiteLevel.header.adapterId = paths[i].targetInfo.adapterId;
                whiteLevel.header.id = paths[i].targetInfo.id;
                if (DisplayConfigGetDeviceInfo(&whiteLevel.header) == ERROR_SUCCESS && whiteLevel.SDRWhiteLevel >= 1000) {
                    scale = std::clamp(static_cast<float>(whiteLevel.SDRWhiteLevel) / 1000.0f, 1.0f, 12.5f);
                }
                break;
            }
        }
    }
    monitorSdrWhiteCache_[deviceName] = scale;
    return scale;
}

bool ScreenCapture::ensureDeviceForMonitor(const std::wstring& deviceName, RectI& outDesktopRect) {
    if (!device_) {
        D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL created{};
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                     D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                                     static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                                     &device_, &created, &context_))) {
            logWarn("D3D11CreateDevice failed for GPU capture; using BitBlt fallback");
            return false;
        }
    }

    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(device_.As(&dxgiDevice)) || FAILED(dxgiDevice->GetAdapter(&adapter)) ||
        FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) {
        return false;
    }

    for (UINT ai = 0; ; ++ai) {
        ComPtr<IDXGIAdapter1> ad;
        if (factory->EnumAdapters1(ai, &ad) == DXGI_ERROR_NOT_FOUND) break;
        for (UINT oi = 0; ; ++oi) {
            ComPtr<IDXGIOutput> output;
            if (ad->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC desc{};
            if (FAILED(output->GetDesc(&desc)) || !desc.AttachedToDesktop || deviceName != desc.DeviceName) continue;

            DXGI_ADAPTER_DESC curDesc{}, matchDesc{};
            adapter->GetDesc(&curDesc);
            ad->GetDesc(&matchDesc);
            if (curDesc.AdapterLuid.LowPart != matchDesc.AdapterLuid.LowPart ||
                curDesc.AdapterLuid.HighPart != matchDesc.AdapterLuid.HighPart) {
                releaseDuplicator(false);
                ComPtr<ID3D11Device> targetDev;
                ComPtr<ID3D11DeviceContext> targetCtx;
                D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
                D3D_FEATURE_LEVEL created{};
                if (FAILED(D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                             D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                                             static_cast<UINT>(std::size(levels)),
                                             D3D11_SDK_VERSION, &targetDev, &created, &targetCtx))) {
                    return false;
                }
                device_ = targetDev;
                context_ = targetCtx;
            }
            outDesktopRect = { desc.DesktopCoordinates.left, desc.DesktopCoordinates.top,
                               desc.DesktopCoordinates.right, desc.DesktopCoordinates.bottom };
            return true;
        }
    }
    return false;
}

bool ScreenCapture::ensureDuplicatorForMonitor(HMONITOR /*hMon*/, const std::wstring& deviceName) {
    if (isRunningOnHiddenQaDesktop()) return false;
    if (duplication_ && activeDeviceName_ == deviceName) return true;
    releaseDuplicator();

    RectI monRect{};
    if (!ensureDeviceForMonitor(deviceName, monRect)) return false;

    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(device_.As(&dxgiDevice)) || FAILED(dxgiDevice->GetAdapter(&adapter))) {
        return false;
    }

    for (UINT oi = 0; ; ++oi) {
        ComPtr<IDXGIOutput> output;
        if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_OUTPUT_DESC desc{};
        if (FAILED(output->GetDesc(&desc)) || !desc.AttachedToDesktop || deviceName != desc.DeviceName) continue;

        HRESULT hr = E_FAIL;
        ComPtr<IDXGIOutput5> output5;
        if (SUCCEEDED(output.As(&output5))) {
            const DXGI_FORMAT fmts[] = {
                DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R10G10B10A2_UNORM
            };
            hr = output5->DuplicateOutput1(device_.Get(), 0, static_cast<UINT>(std::size(fmts)), fmts, &duplication_);
        }
        if (FAILED(hr)) {
            ComPtr<IDXGIOutput1> output1;
            if (SUCCEEDED(output.As(&output1))) hr = output1->DuplicateOutput(device_.Get(), &duplication_);
        }
        if (FAILED(hr)) return false;

        activeDeviceName_ = deviceName;
        outputDesktopRect_ = monRect;
        outputWidth_ = outputDesktopRect_.width();
        outputHeight_ = outputDesktopRect_.height();
        const uint64_t nowTick = GetTickCount64();
        lastDuplicatorUseTick_ = nowTick;
        lastDeviceUseTick_ = nowTick;
        return true;
    }
    return false;
}

bool ScreenCapture::copyTextureRoiToImage(ID3D11Texture2D* srcTex, const RectI& roi, float sdrWhiteScale, CapturedImage& outImg) {
    if (!srcTex || !device_ || !context_) return false;
    D3D11_TEXTURE2D_DESC srcDesc{};
    srcTex->GetDesc(&srcDesc);

    double scaleX = static_cast<double>(srcDesc.Width) / std::max(1, outputDesktopRect_.width());
    double scaleY = static_cast<double>(srcDesc.Height) / std::max(1, outputDesktopRect_.height());
    int relL = std::clamp(static_cast<int>(std::floor((roi.left - outputDesktopRect_.left) * scaleX)),
                          0, static_cast<int>(srcDesc.Width) - 1);
    int relT = std::clamp(static_cast<int>(std::floor((roi.top - outputDesktopRect_.top) * scaleY)),
                          0, static_cast<int>(srcDesc.Height) - 1);
    int relR = std::clamp(static_cast<int>(std::ceil((roi.right - outputDesktopRect_.left) * scaleX)),
                          relL + 1, static_cast<int>(srcDesc.Width));
    int relB = std::clamp(static_cast<int>(std::ceil((roi.bottom - outputDesktopRect_.top) * scaleY)),
                          relT + 1, static_cast<int>(srcDesc.Height));
    int cropW = relR - relL, cropH = relB - relT;
    lastDxgiFormat_ = srcDesc.Format;

    const UINT wantW = static_cast<UINT>(cropW);
    const UINT wantH = static_cast<UINT>(cropH);
    if (!stagingTex_ || stagingFmt_ != srcDesc.Format || stagingW_ < wantW || stagingH_ < wantH) {
        const UINT allocW = (stagingFmt_ == srcDesc.Format) ? std::max(stagingW_, wantW) : wantW;
        const UINT allocH = (stagingFmt_ == srcDesc.Format) ? std::max(stagingH_, wantH) : wantH;
        D3D11_TEXTURE2D_DESC stDesc{};
        stDesc.Width = std::min(allocW, srcDesc.Width);
        stDesc.Height = std::min(allocH, srcDesc.Height);
        stDesc.MipLevels = 1;
        stDesc.ArraySize = 1;
        stDesc.Format = srcDesc.Format;
        stDesc.SampleDesc.Count = 1;
        stDesc.Usage = D3D11_USAGE_STAGING;
        stDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        stagingTex_.Reset();
        if (FAILED(device_->CreateTexture2D(&stDesc, nullptr, &stagingTex_))) {
            stagingW_ = stagingH_ = 0;
            stagingFmt_ = DXGI_FORMAT_UNKNOWN;
            return false;
        }
        stagingW_ = stDesc.Width;
        stagingH_ = stDesc.Height;
        stagingFmt_ = stDesc.Format;
    }

    D3D11_BOX box{ static_cast<UINT>(relL), static_cast<UINT>(relT), 0,
                   static_cast<UINT>(relR), static_cast<UINT>(relB), 1 };
    context_->CopySubresourceRegion(stagingTex_.Get(), 0, 0, 0, 0, srcTex, 0, &box);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(stagingTex_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;

    outImg.width = cropW;
    outImg.height = cropH;
    outImg.screenX = outputDesktopRect_.left + static_cast<int>(std::round(relL / scaleX));
    outImg.screenY = outputDesktopRect_.top + static_cast<int>(std::round(relT / scaleY));
    outImg.bgra.resize(static_cast<size_t>(cropW) * cropH * 4);

    const uint8_t* srcRow = static_cast<const uint8_t*>(mapped.pData);
    uint8_t* dstRow = outImg.bgra.data();
    const size_t rowBytes = static_cast<size_t>(cropW) * 4;

    if (srcDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        const uint8_t* lut = fp16ToSrgb8HdrLut(sdrWhiteScale);
        for (int y = 0; y < cropH; ++y) {
            const auto* s16 = reinterpret_cast<const uint16_t*>(srcRow + y * mapped.RowPitch);
            uint8_t* d = dstRow + y * rowBytes;
            for (int x = 0; x < cropW; ++x) {
                d[x * 4 + 2] = lut[s16[x * 4 + 0]];
                d[x * 4 + 1] = lut[s16[x * 4 + 1]];
                d[x * 4 + 0] = lut[s16[x * 4 + 2]];
                d[x * 4 + 3] = 255;
            }
        }
    } else if (srcDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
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
                d[x * 4 + 0] = s[x * 4 + 2]; d[x * 4 + 1] = s[x * 4 + 1];
                d[x * 4 + 2] = s[x * 4 + 0]; d[x * 4 + 3] = 255;
            }
        }
    } else {
        for (int y = 0; y < cropH; ++y) {
            std::memcpy(dstRow + y * rowBytes, srcRow + y * mapped.RowPitch, rowBytes);
        }
    }
    context_->Unmap(stagingTex_.Get(), 0);
    return true;
}

bool ScreenCapture::acquireFreshDxgiFrame(int maxAttempts, uint64_t maxBudgetMs, UINT firstTimeoutMs,
                                          ComPtr<ID3D11Texture2D>& outTex, bool& outTimedOut) {
    outTex.Reset();
    outTimedOut = false;
    if (!duplication_) return false;
    const uint64_t tStart = GetTickCount64();
    for (int attempt = 0; attempt < maxAttempts; ++attempt) {
        uint64_t elapsed = GetTickCount64() - tStart;
        if (attempt > 0 && maxBudgetMs > 0 && elapsed >= maxBudgetMs) { outTimedOut = true; return true; }
        UINT timeoutMs = (attempt == 0) ? firstTimeoutMs
            : (maxBudgetMs > 0 ? static_cast<UINT>(std::min<uint64_t>(16ULL, maxBudgetMs - elapsed)) : 0u);
        DXGI_OUTDUPL_FRAME_INFO info{};
        ComPtr<IDXGIResource> res;
        HRESULT hr = duplication_->AcquireNextFrame(timeoutMs, &info, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) { outTimedOut = true; return true; }
        if (FAILED(hr)) {
            releaseDuplicator(hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET);
            return false;
        }
        if (info.LastPresentTime.QuadPart == 0) {
            res.Reset();
            duplication_->ReleaseFrame();
            continue;
        }
        if (SUCCEEDED(res.As(&outTex)) && outTex) return true;
        res.Reset();
        duplication_->ReleaseFrame();
        outTimedOut = true;
        return true;
    }
    outTimedOut = true;
    return true;
}

void ScreenCapture::updateCachedFrame(ID3D11Texture2D* srcTex, bool allowCreate, HWND cacheOwnerHwnd) {
    D3D11_TEXTURE2D_DESC sd{};
    srcTex->GetDesc(&sd);
    const bool matches = cachedFrame_ && static_cast<int>(sd.Width) == outputWidth_ &&
                         static_cast<int>(sd.Height) == outputHeight_ && cachedFormat_ == sd.Format;
    if (!matches) {
        if (!allowCreate) return;
        outputWidth_ = static_cast<int>(sd.Width);
        outputHeight_ = static_cast<int>(sd.Height);
        cachedFormat_ = sd.Format;
        D3D11_TEXTURE2D_DESC cd = sd;
        cd.BindFlags = 0; cd.MiscFlags = 0; cd.Usage = D3D11_USAGE_DEFAULT; cd.CPUAccessFlags = 0;
        cachedFrame_.Reset();
        hasCachedFrame_ = false;
        device_->CreateTexture2D(&cd, nullptr, &cachedFrame_);
    }
    if (cachedFrame_) {
        context_->CopyResource(cachedFrame_.Get(), srcTex);
        hasCachedFrame_ = true;
        cachedFrameTick_ = GetTickCount64();
        if (allowCreate) cachedFullscreenHwnd_ = cacheOwnerHwnd;
    }
}

bool ScreenCapture::tryCaptureWgc(HMONITOR hMon, const std::wstring& deviceName, const RectI& roi,
                                  bool isHdr, float sdrWhiteScale, HWND cacheOwnerHwnd, CapturedImage& outImg) {
    if (!isBorderlessWgcSupportedWin11()) return false;
    RectI monDesktopRect{};
    if (!ensureDeviceForMonitor(deviceName, monDesktopRect)) return false;
    outputDesktopRect_ = monDesktopRect;
    lastDeviceUseTick_ = GetTickCount64();

    bool ok = tryCaptureSingleMonitorFrameWgc(device_.Get(), hMon, isHdr, [&](ID3D11Texture2D* frameTex) {
        if (!copyTextureRoiToImage(frameTex, roi, sdrWhiteScale, outImg)) return false;
        if (isAllBlackBgra(outImg.bgra)) {
            outImg.bgra.clear(); outImg.width = 0; outImg.height = 0;
            return false;
        }
        lastDeviceUseTick_ = GetTickCount64();
        if (cacheOwnerHwnd) {
            updateCachedFrame(frameTex, true, cacheOwnerHwnd);
        }
        return true;
    });
    return ok;
}

bool ScreenCapture::tryCaptureDxgi(const RectI& roi, float sdrWhiteScale, HWND cacheOwnerHwnd, CapturedImage& outImg) {
    const uint64_t nowTick = GetTickCount64();
    lastDuplicatorUseTick_ = nowTick;
    lastDeviceUseTick_ = nowTick;

    ComPtr<ID3D11Texture2D> srcTex;
    bool timedOut = false;
    const bool gameOrFs = (cacheOwnerHwnd != nullptr);
    if (!acquireFreshDxgiFrame(gameOrFs ? 6 : 4, gameOrFs ? 64ULL : 32ULL,
                               gameOrFs ? 40u : 16u, srcTex, timedOut) || !srcTex) {
        return false;
    }
    const uint64_t postTick = GetTickCount64();
    lastDuplicatorUseTick_ = postTick;
    lastDeviceUseTick_ = postTick;
    bool ok = copyTextureRoiToImage(srcTex.Get(), roi, sdrWhiteScale, outImg);
    if (ok && isAllBlackBgra(outImg.bgra)) {
        outImg.bgra.clear(); outImg.width = 0; outImg.height = 0;
        ok = false;
    } else if (ok) {
        if (cacheOwnerHwnd) {
            updateCachedFrame(srcTex.Get(), true, cacheOwnerHwnd);
        } else if (cachedFrame_) {
            cachedFrame_.Reset();
            hasCachedFrame_ = false;
            cachedFullscreenHwnd_ = nullptr;
        }
    }
    srcTex.Reset();
    duplication_->ReleaseFrame();
    return ok;
}

bool ScreenCapture::tryCopyRecentCachedFullscreenFrame(const RectI& roi, float sdrWhiteScale,
                                                       HWND expectedHwnd, CapturedImage& outImg) {
    if (!expectedHwnd || !hasCachedFrame_ || !cachedFrame_) return false;
    const uint64_t nowTick = GetTickCount64();
    if ((nowTick - cachedFrameTick_) > 30000ULL) return false;
    if (expectedHwnd != cachedFullscreenHwnd_ || !IsWindow(expectedHwnd)) return false;
    if (!copyTextureRoiToImage(cachedFrame_.Get(), roi, sdrWhiteScale, outImg)) return false;
    if (isAllBlackBgra(outImg.bgra)) {
        outImg.bgra.clear(); outImg.width = 0; outImg.height = 0;
        return false;
    }
    lastDeviceUseTick_ = nowTick;
    if (duplication_) lastDuplicatorUseTick_ = nowTick;
    return true;
}

bool ScreenCapture::captureBitBlt(const RectI& roi, CapturedImage& outImg, bool allowCaptureBlt, bool& outNonBlack) {
    outNonBlack = false;
    const int w = roi.width(), h = roi.height();
    if (w <= 0 || h <= 0) return false;
    HDC screenDc = GetDC(nullptr);
    if (!screenDc) return false;
    struct ScreenDcRelease {
        HDC dc = nullptr;
        ~ScreenDcRelease() { if (dc) ReleaseDC(nullptr, dc); }
    } dcGuard{ screenDc };

    if (!bitBltDib_.ensure(w, h)) return false;
    lastBitBltUseTick_ = GetTickCount64();

    BOOL bltOk = FALSE;
    if (allowCaptureBlt) {
        bltOk = BitBlt(bitBltDib_.memDc, 0, 0, w, h, screenDc, roi.left, roi.top, SRCCOPY | CAPTUREBLT);
    }
    if (!bltOk) bltOk = BitBlt(bitBltDib_.memDc, 0, 0, w, h, screenDc, roi.left, roi.top, SRCCOPY);
    if (!bltOk) return false;

    outImg.width = w; outImg.height = h;
    outImg.screenX = roi.left; outImg.screenY = roi.top;
    outNonBlack = copyBgraRowsForceAlphaAndCheckNonBlack(
        bitBltDib_.bits, static_cast<size_t>(bitBltDib_.capW) * 4, w, h, outImg.bgra);
    return true;
}

bool ScreenCapture::captureWindowFallback(int cursorX, int cursorY, const RectI& roi, CapturedImage& outImg) {
    HWND target = findCapturableRootWindowAtPoint(POINT{ cursorX, cursorY });
    if (!target || !IsWindowVisible(target) || IsIconic(target) || platform::win32::isWindowCloaked(target)) {
        return false;
    }
    wchar_t targetCls[96]{};
    GetClassNameW(target, targetCls, static_cast<int>(std::size(targetCls)));
    if (platform::win32::isKnownGameEngineWindowClass(targetCls)) return false;
    DWORD pid = 0;
    const DWORD targetTid = GetWindowThreadProcessId(target, &pid);
    if (pid == 0 || IsHungAppWindow(target)) return false;
    if (targetTid != GetCurrentThreadId()) {
        DWORD_PTR pingAck = 0;
        if (!SendMessageTimeoutW(target, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 50, &pingAck)) {
            return false;
        }
    }
    RECT wr{};
    if (!GetWindowRect(target, &wr)) return false;
    int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
    if (ww <= 0 || wh <= 0 || ww > 8192 || wh > 8192) return false;

    int cl = std::max<int>(wr.left, roi.left), ct = std::max<int>(wr.top, roi.top);
    int cr = std::min<int>(wr.right, roi.right), cb = std::min<int>(wr.bottom, roi.bottom);
    if (cr <= cl || cb <= ct) return false;
    int cw = cr - cl, ch = cb - ct, ox = cl - wr.left, oy = ct - wr.top;

    DibBuffer dib;
    if (!dib.ensure(ww, wh)) return false;
    const size_t dibStride = static_cast<size_t>(dib.capW) * 4;

    auto extractCrop = [&]() -> bool {
        outImg.width = cw; outImg.height = ch; outImg.screenX = cl; outImg.screenY = ct;
        const uint8_t* srcBase = dib.bits + static_cast<size_t>(oy) * dibStride + static_cast<size_t>(ox) * 4;
        return copyBgraRowsForceAlphaAndCheckNonBlack(srcBase, dibStride, cw, ch, outImg.bgra);
    };

    BOOL prOk = PrintWindow(target, dib.memDc, PW_RENDERFULLCONTENT);
    if (prOk && extractCrop()) return true;

    std::memset(dib.bits, 0, dibStride * static_cast<size_t>(dib.capH));
    prOk = PrintWindow(target, dib.memDc, 0);
    if (!prOk || !extractCrop()) {
        outImg.bgra.clear(); outImg.width = 0; outImg.height = 0;
        return false;
    }
    return true;
}

bool ScreenCapture::captureMonitorRoi(HMONITOR hMon, int focusX, int focusY,
                                      const RectI* explicitRegion, CapturedImage& outImg,
                                      bool allowWindowFallback,
                                      bool populateCursorContext,
                                      bool releaseTransientDuplicator) {
    bool notifyDuplicatorActivated = false;
    struct DupActivatedNotifier {
        ScreenCapture* self = nullptr;
        bool* flag = nullptr;
        ~DupActivatedNotifier() {
            if (self && flag && *flag) self->fireDuplicatorActivated();
        }
    } dupNotifier{ this, &notifyDuplicatorActivated };

    std::lock_guard<std::mutex> lock(mu_);
    uint64_t g = invalidGen_.load(std::memory_order_acquire);
    if (g != appliedGen_) { releaseDuplicator(true); appliedGen_ = g; }

    const bool hadDuplicatorBefore = (duplication_ != nullptr);
    struct CheckDupTransition {
        ScreenCapture* self = nullptr;
        bool hadBefore = false;
        bool* outNotify = nullptr;
        ~CheckDupTransition() {
            if (self && outNotify && !hadBefore && self->duplication_ != nullptr) {
                *outNotify = true;
            }
        }
    } checkDupTransition{ this, hadDuplicatorBefore, &notifyDuplicatorActivated };

    struct TransientDupGuard {
        ScreenCapture* self = nullptr;
        bool active = false;
        ~TransientDupGuard() {
            if (active && self && self->duplication_) self->releaseDuplicator(false);
        }
    } transientDupGuard{ this, releaseTransientDuplicator && !hadDuplicatorBefore };

    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hMon, &mi)) return false;

    const uint32_t dpi = platform::win32::queryMonitorDpi(hMon);
    const float dpiScale = static_cast<float>(dpi) / 96.0f;

    outImg = CapturedImage{};
    outImg.cursorX = focusX;
    outImg.cursorY = focusY;
    outImg.dpi = dpi;
    outImg.monitorRect = { mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom };
    outImg.workRect = { mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom };
    outImg.isFullscreenApp = detectFullscreenOnMonitor(hMon, mi.rcMonitor);
    outImg.foregroundHwnd = reinterpret_cast<uintptr_t>(GetForegroundWindow());
    if (populateCursorContext) {
        captureScreenContextAtCursor(focusX, focusY, outImg.monitorRect, outImg.isFullscreenApp,
                                     outImg.context, &outImg.targetRootHwnd);
    }

    RectI roi{};
    if (explicitRegion) {
        const int padPx = static_cast<int>(std::round(4.0f * std::max(1.0f, dpiScale)));
        roi = {
            std::max(outImg.monitorRect.left,   explicitRegion->left - padPx),
            std::max(outImg.monitorRect.top,    explicitRegion->top - padPx),
            std::min(outImg.monitorRect.right,  explicitRegion->right + padPx),
            std::min(outImg.monitorRect.bottom, explicitRegion->bottom + padPx)
        };
        if (roi.empty()) return false;
    } else {
        RectI capBounds = outImg.monitorRect;
        const RectI& winR = outImg.context.targetWindowRect;
        const int minWinW = static_cast<int>(std::round(480.0f * dpiScale));
        if (outImg.context.surfaceKind == "window" && !winR.empty() &&
            winR.contains(focusX, focusY) && winR.width() >= minWinW) {
            capBounds.left = std::max(capBounds.left, winR.left);
            capBounds.right = std::min(capBounds.right, winR.right);
        }
        // Wide horizontal capture (up to 2560 DIPs) ensures fit-width PDFs and wide documents
        // on 4K/ultrawide displays never chop off the left half of lines when hovering the right edge.
        roi = clampAndRebalanceRect(focusX, focusY,
                                    static_cast<int>(std::round(1280.0f * dpiScale)),
                                    static_cast<int>(std::round(360.0f * dpiScale)),
                                    capBounds);
    }

    auto markGpu = [&](CapturedImage& img) {
        img.capturedViaDxgi = true;
        img.capturedHdr = (lastDxgiFormat_ == DXGI_FORMAT_R16G16B16A16_FLOAT);
    };
    std::wstring devName(mi.szDevice);
    const bool isHdr = isMonitorHdr(devName);
    const float sdrWhiteScale = isHdr ? queryMonitorSdrWhiteScale(devName) : 1.0f;

    HWND targetHwnd = reinterpret_cast<HWND>(outImg.targetRootHwnd);
    if (!targetHwnd && populateCursorContext) {
        targetHwnd = findCapturableRootWindowAtPoint(POINT{ focusX, focusY });
    }
    wchar_t targetCls[96]{};
    if (targetHwnd) GetClassNameW(targetHwnd, targetCls, static_cast<int>(std::size(targetCls)));
    const bool isGameWindow = platform::win32::isKnownGameEngineWindowClass(targetCls);
    HWND cacheOwnerHwnd = isGameWindow ? targetHwnd
                                       : (outImg.isFullscreenApp ? (targetHwnd ? targetHwnd : GetForegroundWindow()) : nullptr);
    const bool preferGpuCapture = outImg.isFullscreenApp || isHdr || isGameWindow;

    auto tryGpuCapture = [&]() -> bool {
        if (isRunningOnHiddenQaDesktop()) return false;
        // On Windows 11+, ephemeral borderless WGC captures static & paused flip-model/HDR game frames
        // directly from DWM in ~3-5 ms without opening a persistent DXGI duplicator.
        if (!duplication_ && tryCaptureWgc(hMon, devName, roi, isHdr, sdrWhiteScale, cacheOwnerHwnd, outImg)) {
            markGpu(outImg);
            return true;
        }
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!ensureDuplicatorForMonitor(hMon, devName)) break;
            if (tryCaptureDxgi(roi, sdrWhiteScale, cacheOwnerHwnd, outImg)) { markGpu(outImg); return true; }
            if (duplication_) break; // Still valid — just no fresh frame presented on static screen
        }
        // If DXGI timed out on a static paused frame, try ephemeral Win11 WGC or retained VRAM cache
        // before ever falling back to GDI BitBlt.
        if (duplication_ && tryCaptureWgc(hMon, devName, roi, isHdr, sdrWhiteScale, cacheOwnerHwnd, outImg)) {
            markGpu(outImg);
            return true;
        }
        if (cacheOwnerHwnd) {
            CapturedImage cachedImg = outImg.cloneMetadata();
            cachedImg.width = 0; cachedImg.height = 0;
            if (tryCopyRecentCachedFullscreenFrame(roi, sdrWhiteScale, cacheOwnerHwnd, cachedImg)) {
                markGpu(cachedImg);
                outImg = std::move(cachedImg);
                return true;
            }
        }
        return false;
    };

    if (preferGpuCapture && tryGpuCapture()) return true;
    // Never issue BitBlt(CAPTUREBLT) or PrintWindow against known 3D game engine swapchains.
    if (isGameWindow) return false;

    bool bitBltNonBlack = false;
    if (captureBitBlt(roi, outImg, /*allowCaptureBlt=*/!outImg.isFullscreenApp, bitBltNonBlack)) {
        if (bitBltNonBlack) return true;
        outImg.bgra.clear(); outImg.width = 0; outImg.height = 0;
        if (!preferGpuCapture && tryGpuCapture()) return true;
        if (allowWindowFallback && !outImg.isFullscreenApp) {
            CapturedImage fbImg = outImg.cloneMetadata();
            fbImg.width = 0; fbImg.height = 0;
            if (captureWindowFallback(focusX, focusY, roi, fbImg)) {
                outImg = std::move(fbImg);
                return true;
            }
        }
        return false;
    }

    if (!preferGpuCapture && tryGpuCapture()) return true;
    return (allowWindowFallback && !outImg.isFullscreenApp) ? captureWindowFallback(focusX, focusY, roi, outImg) : false;
}

bool ScreenCapture::captureAroundCursor(int cursorX, int cursorY, CapturedImage& outImg) {
    HMONITOR hMon = MonitorFromPoint(POINT{ cursorX, cursorY }, MONITOR_DEFAULTTONEAREST);
    return captureMonitorRoi(hMon, cursorX, cursorY, nullptr, outImg);
}

bool ScreenCapture::captureRegion(const RectI& regionRect, CapturedImage& outImg) {
    if (regionRect.empty()) return false;
    RECT winRect{ regionRect.left, regionRect.top, regionRect.right, regionRect.bottom };
    HMONITOR hMon = MonitorFromRect(&winRect, MONITOR_DEFAULTTONEAREST);
    return captureMonitorRoi(hMon, (regionRect.left + regionRect.right) / 2,
                             (regionRect.top + regionRect.bottom) / 2, &regionRect, outImg);
}

namespace {

void findTopSceneWindowOnMonitor(const RectI& monitorRect,
                                 bool maskCaptionOverlay,
                                 std::vector<RectI>* outMaskRects,
                                 HWND& outTopHwnd,
                                 DWORD& outTopPid,
                                 RectI& outTopRect) {
    outTopHwnd = nullptr;
    outTopPid = 0;
    outTopRect = {};
    const DWORD selfPid = GetCurrentProcessId();
    for (HWND h = GetTopWindow(nullptr); h; h = GetWindow(h, GW_HWNDNEXT)) {
        if (!IsWindowVisible(h) || IsIconic(h) || platform::win32::isWindowCloaked(h)) continue;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        wchar_t cls[96]{};
        GetClassNameW(h, cls, static_cast<int>(std::size(cls)));
        const bool isSelf = (pid == selfPid || platform::win32::isHoverDictOverlayClass(cls));
        RECT wr{};
        if (!platform::win32::queryExtendedWindowRect(h, wr)) continue;
        RectI r{
            std::max(monitorRect.left, static_cast<int>(wr.left)),
            std::max(monitorRect.top, static_cast<int>(wr.top)),
            std::min(monitorRect.right, static_cast<int>(wr.right)),
            std::min(monitorRect.bottom, static_cast<int>(wr.bottom))
        };
        if (r.empty()) continue;

        if (isSelf) {
            if (outMaskRects) {
                // Only mask HoverDict overlays that sit ABOVE outTopHwnd in Z-order; in transparent subtitle mode,
                // leave the caption overlay unmasked so live video pixels behind outlined text remain visible.
                if (wcscmp(cls, L"HoverDict_LiveCaptionWnd") == 0 && (!maskCaptionOverlay || outTopHwnd != nullptr)) {
                    continue;
                }
                outMaskRects->push_back(r);
            }
            continue;
        }

        if (!outTopHwnd && pid != 0 && !platform::win32::isDesktopOrTaskbarClass(cls) &&
            r.width() >= 120 && r.height() >= 80) {
            LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
            const bool clickThrough = ((ex & WS_EX_TRANSPARENT) != 0) && ((ex & WS_EX_LAYERED) != 0);
            if (!clickThrough && !IsHungAppWindow(h)) {
                outTopHwnd = h;
                outTopPid = pid;
                outTopRect = r;
                if (!outMaskRects) break;
            }
        }
    }
}

} // namespace

bool ScreenCapture::querySceneWindowContextExcludingOverlays(const RectI& monitorRect,
                                                             ScreenContext& outCtx) {
    outCtx = ScreenContext{};
    if (monitorRect.empty() || platform::win32::isSystemScreenshotForeground()) return false;

    HWND topSceneHwnd = nullptr;
    DWORD topScenePid = 0;
    RectI topSceneRect{};
    findTopSceneWindowOnMonitor(monitorRect, /*maskCaptionOverlay=*/true, nullptr,
                                topSceneHwnd, topScenePid, topSceneRect);

    RECT winRect{ monitorRect.left, monitorRect.top, monitorRect.right, monitorRect.bottom };
    HMONITOR hMon = MonitorFromRect(&winRect, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    const bool isFullscreen = (hMon && GetMonitorInfoW(hMon, &mi))
        ? detectFullscreenOnMonitor(hMon, mi.rcMonitor)
        : false;
    if (topSceneHwnd) {
        populateSceneWindowContextWin32(topSceneHwnd, topScenePid, topSceneRect, isFullscreen, outCtx);
    } else {
        outCtx.surfaceKind = isFullscreen ? "fullscreen" : "desktop";
    }
    return true;
}

bool ScreenCapture::captureSceneExcludingOverlays(const RectI& monitorRect,
                                                  CapturedImage& outImg,
                                                  bool maskCaptionOverlay) {
    if (monitorRect.empty()) return false;
    // Never capture while a screenshot/snipping overlay is active on top of the desktop.
    if (platform::win32::isSystemScreenshotForeground()) return false;

    std::vector<RectI> maskRects;
    HWND topSceneHwnd = nullptr;
    DWORD topScenePid = 0;
    RectI topSceneRect{};
    findTopSceneWindowOnMonitor(monitorRect, maskCaptionOverlay, &maskRects,
                                topSceneHwnd, topScenePid, topSceneRect);

    // Use pure non-intrusive DXGI / BitBlt capture (NEVER synchronous cross-process PrintWindow,
    // which returns stale frames on Chromium video and can stall other apps or screenshot tools!).
    // Release any transiently created IDXGIOutputDuplication immediately afterwards so DWM keeps
    // Multi-Plane Overlay (MPO) hardware presentation active instead of copying 4K frames every VBlank.
    RECT winRect{ monitorRect.left, monitorRect.top, monitorRect.right, monitorRect.bottom };
    HMONITOR hMon = MonitorFromRect(&winRect, MONITOR_DEFAULTTONEAREST);
    if (!captureMonitorRoi(hMon,
                           (monitorRect.left + monitorRect.right) / 2,
                           (monitorRect.top + monitorRect.bottom) / 2,
                           &monitorRect,
                           outImg,
                           /*allowWindowFallback=*/false,
                           /*populateCursorContext=*/false,
                           /*releaseTransientDuplicator=*/true) ||
        !outImg.valid()) {
        return false;
    }
    if (topSceneHwnd) {
        outImg.targetRootHwnd = reinterpret_cast<uintptr_t>(topSceneHwnd);
        populateSceneWindowContextWin32(topSceneHwnd, topScenePid, topSceneRect,
                                        outImg.isFullscreenApp, outImg.context);
    } else {
        outImg.context.surfaceKind = outImg.isFullscreenApp ? "fullscreen" : "desktop";
    }
    for (const RectI& sr : maskRects) {
        const int x0 = std::clamp(sr.left - outImg.screenX, 0, outImg.width);
        const int y0 = std::clamp(sr.top - outImg.screenY, 0, outImg.height);
        const int x1 = std::clamp(sr.right - outImg.screenX, 0, outImg.width);
        const int y1 = std::clamp(sr.bottom - outImg.screenY, 0, outImg.height);
        for (int y = y0; y < y1; ++y) {
            uint8_t* row = outImg.bgra.data() + static_cast<size_t>(y) * outImg.width * 4u;
            for (int x = x0; x < x1; ++x) {
                row[x * 4 + 0] = 44;
                row[x * 4 + 1] = 38;
                row[x * 4 + 2] = 40;
                row[x * 4 + 3] = 255;
            }
        }
    }
    return true;
}

bool ScreenCapture::tryCaptureFreshPatchDxgi(const RectI& patchRect, CapturedImage& outPatch, bool& outUnchanged) {
    outUnchanged = false;
    if (patchRect.empty()) return false;
    std::unique_lock<std::mutex> lock(mu_, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    if (invalidGen_.load(std::memory_order_acquire) != appliedGen_ || !duplication_ || !device_ || !context_) return false;
    if (patchRect.right <= outputDesktopRect_.left || patchRect.left >= outputDesktopRect_.right ||
        patchRect.bottom <= outputDesktopRect_.top || patchRect.top >= outputDesktopRect_.bottom) {
        return false;
    }

    const uint64_t nowTick = GetTickCount64();
    lastDuplicatorUseTick_ = nowTick;
    lastDeviceUseTick_ = nowTick;

    ComPtr<ID3D11Texture2D> srcTex;
    bool timedOut = false;
    if (!acquireFreshDxgiFrame(3, 0, 0, srcTex, timedOut)) return false;
    if (timedOut || !srcTex) { outUnchanged = true; return true; }

    const float sdrWhiteScale = isMonitorHdr(activeDeviceName_) ? queryMonitorSdrWhiteScale(activeDeviceName_) : 1.0f;
    outPatch = CapturedImage{};
    bool ok = copyTextureRoiToImage(srcTex.Get(), patchRect, sdrWhiteScale, outPatch);
    if (ok && isAllBlackBgra(outPatch.bgra)) {
        outPatch.bgra.clear(); outPatch.width = 0; outPatch.height = 0;
        ok = false;
    } else if (ok) {
        updateCachedFrame(srcTex.Get(), false, nullptr);
    }
    srcTex.Reset();
    duplication_->ReleaseFrame();
    return ok;
}

} // namespace hoverdict
