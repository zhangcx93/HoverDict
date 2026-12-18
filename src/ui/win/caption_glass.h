#pragma once

#include "common/types.h"
#include "ui/win/design_system.h"

#include <d2d1.h>
#include <wrl/client.h>

namespace hoverdict {
namespace ui {

// Crisp vector icons shared by CaptionWindow toolbar & MainWindow titlebar.
void drawPausePlayIcon(ID2D1RenderTarget* rt, ID2D1Factory* factory, float cx, float cy, bool paused, ID2D1Brush* br);
void drawSpeakerIcon(ID2D1RenderTarget* rt, ID2D1Factory* factory, float cx, float cy, ID2D1Brush* br);
void drawMicIcon(ID2D1RenderTarget* rt, ID2D1Factory* factory, float cx, float cy, ID2D1Brush* br);
void drawLockPadlockIcon(ID2D1RenderTarget* rt, float cx, float cy, bool locked, ID2D1Brush* br);
void drawThreeBarAudioMeter(ID2D1RenderTarget* rt, float leftX, float midY, float level,
                            bool paused, ID2D1Brush* activeBr, ID2D1Brush* dimBr);
void drawTransparentToggleIcon(ID2D1RenderTarget* rt, float cx, float cy, bool transparentActive, ID2D1Brush* br);

// Optical Liquid Frosted Glass material renderer for Transparent-mode hover overlay.
// Works reliably across all Windows 10/11 setups (even with OS Transparency Effects disabled)
// with cached seamless crystalline frost micro-grain and zero offscreen PushLayer cost.
class CaptionGlassSurface {
public:
    void reset();

    void drawFrostedGlassPane(ID2D1RenderTarget* rt,
                              const D2D1_ROUNDED_RECT& cardRR,
                              float wDip, float hDip,
                              float intensity);

    void drawFrostedGlassCapsule(ID2D1RenderTarget* rt,
                                 float x0, float x1,
                                 float intensity);

    void drawFrostedGlassRim(ID2D1RenderTarget* rt,
                             const D2D1_ROUNDED_RECT& cardRR,
                             float wDip, float hDip,
                             float intensity);

private:
    bool ensureFrostGrainBrush(ID2D1RenderTarget* rt);

    ID2D1RenderTarget* cachedRt_ = nullptr;
    Microsoft::WRL::ComPtr<ID2D1BitmapBrush> grainBrush_;
};

} // namespace ui
} // namespace hoverdict
