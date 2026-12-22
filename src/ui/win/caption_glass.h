#pragma once

#include "common/types.h"
#include "ui/win/design_system.h"

#include <d2d1.h>
#include <wrl/client.h>

namespace hoverdict {
namespace ui {

// Zero-allocation primitive vector icons for CaptionWindow toolbar.
void drawLockPadlockIcon(ID2D1RenderTarget* rt, float cx, float cy, bool locked, ID2D1Brush* br);
void drawThreeBarAudioMeter(ID2D1RenderTarget* rt, float leftX, float midY, float level,
                            bool paused, ID2D1Brush* activeBr, ID2D1Brush* dimBr);
void drawTransparentToggleIcon(ID2D1RenderTarget* rt, float cx, float cy, bool transparentActive, ID2D1Brush* br);
void drawClearTrashIcon(ID2D1RenderTarget* rt, float cx, float cy, ID2D1Brush* br);

// Optical Liquid Frosted Glass material & cached vector-icon renderer for CaptionWindow.
// Caches all gradient stop collections, linear gradient brushes, seamless frost micro-grain bitmap
// brush, and origin-centered icon path geometries so steady 60-240Hz rendering performs zero COM
// allocations per frame and releases 100% of resources on `reset()`.
class CaptionGlassSurface {
public:
    void reset();
    void releaseBakedBitmaps();

    void drawPausePlayIcon(ID2D1RenderTarget* rt, ID2D1Factory* factory,
                           float cx, float cy, bool paused, ID2D1Brush* br);
    void drawSpeakerIcon(ID2D1RenderTarget* rt, ID2D1Factory* factory,
                         float cx, float cy, ID2D1Brush* br);
    void drawMicIcon(ID2D1RenderTarget* rt, ID2D1Factory* factory,
                     float cx, float cy, ID2D1Brush* br);
    void drawPinIcon(ID2D1RenderTarget* rt, ID2D1Factory* factory,
                     float cx, float cy, bool pinned, ID2D1Brush* br);

    void drawFrostedGlassPane(ID2D1RenderTarget* rt,
                              const D2D1_ROUNDED_RECT& cardRR,
                              float wDip, float hDip,
                              float intensity,
                              bool allowBitmapCache = true);

    void drawFrostedGlassCapsule(ID2D1RenderTarget* rt,
                                 float x0, float x1,
                                 float intensity);

    void drawFrostedGlassRim(ID2D1RenderTarget* rt,
                             const D2D1_ROUNDED_RECT& cardRR,
                             float wDip, float hDip,
                             float intensity,
                             bool allowBitmapCache = true);

private:
    bool ensureIconGeometries(ID2D1Factory* factory);
    bool ensureGlassBrushes(ID2D1RenderTarget* rt);
    void renderPanePasses(ID2D1RenderTarget* target,
                          const D2D1_ROUNDED_RECT& cardRR,
                          float wDip, float hDip, float g);
    void renderRimPasses(ID2D1RenderTarget* target,
                         const D2D1_ROUNDED_RECT& cardRR,
                         float wDip, float hDip, float g);

    ID2D1Factory* cachedFactory_ = nullptr;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> playTriGeom_;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> speakerConeGeom_;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> speakerWavesGeom_;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> micArcGeom_;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> pinBodyGeom_;
    Microsoft::WRL::ComPtr<ID2D1StrokeStyle> roundStroke_;

    ID2D1RenderTarget* cachedRt_ = nullptr;
    Microsoft::WRL::ComPtr<ID2D1BitmapBrush> grainBrush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> solidBr_;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> paneVeilBr_;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> paneCrystalBr_;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> paneGlareBr_;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> paneCrownBr_;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> capFillBr_;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> capSheenBr_;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> capRimBr_;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> rimBevelBr_;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> rimInnerBr_;

    Microsoft::WRL::ComPtr<ID2D1Bitmap> bakedPaneBmp_;
    UINT bakedPaneWPx_ = 0;
    UINT bakedPaneHPx_ = 0;
    float bakedPaneRadius_ = 0.0f;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> bakedRimBmp_;
    UINT bakedRimWPx_ = 0;
    UINT bakedRimHPx_ = 0;
    float bakedRimRadius_ = 0.0f;
};

} // namespace ui
} // namespace hoverdict
