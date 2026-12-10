#pragma once

#include "capture/win/screen_capture_win.h"
#include "ui/win/d2d_surface.h"
#include "ui/word_highlight_core.h"

#include <windows.h>
#include <d2d1.h>
#include <wrl/client.h>
#include <cstdint>
#include <string>

namespace hoverdict {

// Direct2D natural highlighter stroke geometry builder, layered renderer, and PNG snapshot helper.
class WordHighlightRenderer {
public:
    bool init();
    void resetDeviceResources();
    void releaseAll();

    void rebuildGeometries(const NaturalStrokeSpec& spec);
    bool ensureReady(int widthPx, int heightPx);

    void render(HWND hwnd,
                const NaturalStrokeSpec& spec,
                const WordBackdropStyle& backdrop,
                float alpha,
                bool fadingIn,
                float sweepProgress,
                bool isRetry = false);

    bool saveSnapshotPng(const std::wstring& path, uint32_t backdropRgb, float alpha) const;
    bool saveCompositeOnImagePng(const std::wstring& path, const NaturalStrokeSpec& spec,
                                 const CapturedImage& bgImg, float alpha) const;

private:
    ui::D2DSurface surf_;
    Microsoft::WRL::ComPtr<ID2D1Layer> sweepLayer_;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> strokeBodyGeo_;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> strokeOuterGeo_;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> underlineRibbonGeo_;
};

} // namespace hoverdict
