#pragma once

#include "capture/win/screen_capture_win.h"
#include "ui/win/d2d_surface.h"
#include "ui/word_highlight_core.h"

#include <windows.h>
#include <d2d1.h>
#include <wrl/client.h>
#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict {

// Direct2D natural highlighter stroke geometry builder, layered renderer, and PNG snapshot helper.
class WordHighlightRenderer {
public:
    bool init();
    void resetDeviceResources();
    void releaseAll();

    void rebuildGeometries(const MultiStrokeLayout& layout);
    bool ensureReady(int widthPx, int heightPx);

    void render(HWND hwnd,
                const MultiStrokeLayout& layout,
                const WordBackdropStyle& backdrop,
                float alpha,
                bool fadingIn,
                float sweepProgress,
                bool isRetry = false);

    bool saveSnapshotPng(const std::wstring& path, uint32_t backdropRgb, float alpha) const;
    bool saveCompositeOnImagePng(const std::wstring& path, const MultiStrokeLayout& layout,
                                 const CapturedImage& bgImg, float alpha) const;

private:
    struct SegmentGeos {
        Microsoft::WRL::ComPtr<ID2D1PathGeometry> body;
        Microsoft::WRL::ComPtr<ID2D1PathGeometry> outer;
        Microsoft::WRL::ComPtr<ID2D1PathGeometry> underline;
    };

    ui::D2DSurface surf_;
    Microsoft::WRL::ComPtr<ID2D1Layer> sweepLayer_;
    std::vector<SegmentGeos> segGeos_;
};

} // namespace hoverdict
