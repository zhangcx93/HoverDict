#pragma once

#include "common/types.h"

#include <d3d11.h>
#include <dxgi1_5.h>
#include <wrl/client.h>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

namespace hoverdict {

enum class VlmCropMode {
    ProseParagraph = 0, // Word sits in a sentence/paragraph: keep full paragraph crisp + generous visual margins
    VisualScene = 1,    // Confirmed UI button/menu/icon/game HUD/desktop: preserve broad visual scene around cursor
    VisionFallback = 2  // WinRT OCR missed (tiny PDF/unselected script/stylized text): balanced sharper 960x520 DIP crop
};

class ScreenCapture {
public:
    ScreenCapture();
    ~ScreenCapture();

    // Captures a generous visual-context ROI around physical screen point (cursorX, cursorY)
    // along with target window/desktop/app metadata without freezing or interrupting the desktop or fullscreen game.
    bool captureAroundCursor(int cursorX, int cursorY, CapturedImage& outImg);

    // Captures an explicit physical screen rectangle (e.g., user-drawn paragraph box) with minimal
    // edge padding so descenders/antialiased borders stay intact without pulling unrelated paragraphs.
    bool captureRegion(const RectI& regionRect, CapturedImage& outImg);

    // Must be called on WM_DISPLAYCHANGE / HDR / resolution / DPI topology changes
    // to cleanly tear down stale DXGI duplication and D3D11 device state.
    void invalidate();

    // Non-blocking DXGI Desktop Duplication check for a tiny screen patch (used by
    // WordHighlightOverlay content-loss watch on HDR monitors & fullscreen exclusive games).
    // Uses try_to_lock so it NEVER blocks a new captureAroundCursor() lookup.
    // Returns true if the check completed:
    //   - outUnchanged == true  -> no new desktop frame was presented (zero-copy proof of intact content)
    //   - outUnchanged == false -> fresh frame arrived and `outPatch` holds the cropped BGRA patch
    bool tryCaptureFreshPatchDxgi(const RectI& patchRect, CapturedImage& outPatch, bool& outUnchanged);

    // Encodes `img` to JPEG in memory with a crisp hollow cursor indicator ring
    // drawn at the cursor position so a Vision LLM knows the exact hovered word.
    // In ProseParagraph mode with `focusScreenRect`, keeps the full paragraph crisp with generous context margins.
    // In VisualScene mode (non-sentence UI/game/desktop/fallback), preserves a wide window-aware visual scene.
    static bool encodeRoiWithCursorMarkerJpeg(const CapturedImage& img,
                                              std::vector<uint8_t>& outJpeg,
                                              int maxWidth = 1152,
                                              int jpegQuality = 85,
                                              const RectI* focusScreenRect = nullptr,
                                              VlmCropMode cropMode = VlmCropMode::ProseParagraph,
                                              int maxHeight = 720,
                                              int cursorWordHeightPx = 0);

    // Encodes an explicit captured region image cleanly to JPEG (NO cursor ring marker)
    // for full-paragraph VLM reading and translation.
    static bool encodeRegionJpeg(const CapturedImage& img,
                                 std::vector<uint8_t>& outJpeg,
                                 int maxWidth = 1400,
                                 int maxHeight = 1400,
                                 int jpegQuality = 86);

private:
    bool ensureDuplicatorForMonitor(HMONITOR hMon, const std::wstring& deviceName);
    void releaseDuplicator(bool resetDevice = false);
    bool copyTextureRoiToImage(ID3D11Texture2D* srcTex, const RectI& roi, CapturedImage& outImg);
    bool acquireFreshDxgiFrame(int maxAttempts, uint64_t maxBudgetMs, UINT firstTimeoutMs,
                               Microsoft::WRL::ComPtr<ID3D11Texture2D>& outTex, bool& outTimedOut);
    void updateCachedFrame(ID3D11Texture2D* srcTex, bool allowCreate, bool isFullscreen);
    bool tryCaptureDxgi(const RectI& roi, CapturedImage& outImg);
    bool tryCopyRecentCachedFullscreenFrame(const RectI& roi, CapturedImage& outImg);
    bool captureBitBlt(const RectI& roi, CapturedImage& outImg);
    bool captureWindowFallback(int cursorX, int cursorY, const RectI& roi, CapturedImage& outImg);

    std::mutex mu_;
    std::atomic<uint64_t> invalidGen_{ 0 };
    uint64_t appliedGen_ = 0;
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> duplication_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> cachedFrame_;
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
