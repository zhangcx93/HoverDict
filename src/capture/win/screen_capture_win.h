#pragma once

#include "capture/screen_capture.h"

#include <d3d11.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace hoverdict {

// Windows DXGI Desktop Duplication (with HDR tone-mapping + Per-Monitor DPI v2 + BitBlt fallback).
class ScreenCapture final : public IScreenCapture {
public:
    ScreenCapture();
    ~ScreenCapture() override;

    bool captureAroundCursor(int cursorX, int cursorY, CapturedImage& outImg) override;
    bool captureRegion(const RectI& regionRect, CapturedImage& outImg) override;
    bool captureSceneExcludingOverlays(const RectI& monitorRect,
                                       CapturedImage& outImg,
                                       bool maskCaptionOverlay = true) override;
    bool querySceneWindowContextExcludingOverlays(const RectI& monitorRect,
                                                  ScreenContext& outCtx) override;
    void invalidate() override;

    // Releases an idle IDXGIOutputDuplication session when unused for `idleMs` so DWM can re-enable
    // Multi-Plane Overlay (MPO) hardware video presentation and avoid continuous desktop duplication.
    void releaseIdleDuplicator(uint64_t idleMs);
    bool hasActiveDuplicator() const;

    // Non-blocking DXGI Desktop Duplication check for a tiny screen patch (used by
    // WordHighlightOverlay content-loss watch on HDR monitors & fullscreen exclusive games).
    bool tryCaptureFreshPatchDxgi(const RectI& patchRect, CapturedImage& outPatch, bool& outUnchanged);

private:
    bool isMonitorHdr(const std::wstring& deviceName);
    float queryMonitorSdrWhiteScale(const std::wstring& deviceName);
    bool ensureDeviceForMonitor(const std::wstring& deviceName, RectI& outDesktopRect);
    bool ensureDuplicatorForMonitor(HMONITOR hMon, const std::wstring& deviceName);
    void releaseDuplicator(bool resetDevice = false);
    bool copyTextureRoiToImage(ID3D11Texture2D* srcTex, const RectI& roi, float sdrWhiteScale, CapturedImage& outImg);
    bool acquireFreshDxgiFrame(int maxAttempts, uint64_t maxBudgetMs, UINT firstTimeoutMs,
                               Microsoft::WRL::ComPtr<ID3D11Texture2D>& outTex, bool& outTimedOut);
    void updateCachedFrame(ID3D11Texture2D* srcTex, bool allowCreate, HWND cacheOwnerHwnd);
    bool tryCaptureWgc(HMONITOR hMon, const std::wstring& deviceName, const RectI& roi,
                       bool isHdr, float sdrWhiteScale, HWND cacheOwnerHwnd, CapturedImage& outImg);
    bool tryCaptureDxgi(const RectI& roi, float sdrWhiteScale, HWND cacheOwnerHwnd, CapturedImage& outImg);
    bool tryCopyRecentCachedFullscreenFrame(const RectI& roi, float sdrWhiteScale, HWND expectedHwnd, CapturedImage& outImg);
    bool captureBitBlt(const RectI& roi, CapturedImage& outImg, bool allowCaptureBlt = true);
    bool captureWindowFallback(int cursorX, int cursorY, const RectI& roi, CapturedImage& outImg);
    bool captureMonitorRoi(HMONITOR hMon, int focusX, int focusY,
                           const RectI* explicitRegion, CapturedImage& outImg,
                           bool allowWindowFallback = true,
                           bool populateCursorContext = true,
                           bool releaseTransientDuplicator = false);

    mutable std::mutex mu_;
    std::atomic<uint64_t> invalidGen_{ 0 };
    uint64_t appliedGen_ = 0;
    std::map<std::wstring, bool> monitorHdrCache_;
    std::map<std::wstring, float> monitorSdrWhiteCache_;
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> duplication_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> cachedFrame_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> stagingTex_;
    UINT stagingW_ = 0;
    UINT stagingH_ = 0;
    DXGI_FORMAT stagingFmt_ = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT lastDxgiFormat_ = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT cachedFormat_ = DXGI_FORMAT_UNKNOWN;
    std::wstring activeDeviceName_;
    RectI outputDesktopRect_{};
    int outputWidth_ = 0;
    int outputHeight_ = 0;
    bool hasCachedFrame_ = false;
    uint64_t cachedFrameTick_ = 0;
    HWND cachedFullscreenHwnd_ = nullptr;
};

} // namespace hoverdict
