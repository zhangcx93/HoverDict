#include "ui/win/caption_glass.h"
#include "ui/win/d2d_surface.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

using Microsoft::WRL::ComPtr;

namespace hoverdict {
namespace ui {

void drawLockPadlockIcon(ID2D1RenderTarget* rt, float cx, float cy, bool locked, ID2D1Brush* br) {
    if (!rt || !br) return;
    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 4.2f, cy - 0.6f, cx + 4.2f, cy + 5.2f), 1.4f, 1.4f), br, 1.25f);
    const float l = cx - 2.6f, r = cx + 2.6f, t = cy - 4.6f;
    rt->DrawLine(D2D1::Point2F(l, t + 1.5f), D2D1::Point2F(l, cy - 0.6f), br, 1.25f);
    rt->DrawLine(D2D1::Point2F(l + 0.6f, t), D2D1::Point2F(r - 0.6f, t), br, 1.25f);
    rt->DrawLine(D2D1::Point2F(r, t + 1.5f), D2D1::Point2F(r, locked ? (cy - 0.6f) : (cy - 2.4f)), br, 1.25f);
}

void drawThreeBarAudioMeter(ID2D1RenderTarget* rt, float leftX, float midY, float level,
                            bool paused, ID2D1Brush* activeBr, ID2D1Brush* dimBr) {
    if (!rt) return;
    const float clamped = paused ? 0.0f : std::clamp(level, 0.0f, 1.0f);
    static constexpr float baseH[3] = { 3.4f, 6.2f, 4.4f }, gainMul[3] = { 7.8f, 9.6f, 6.8f };
    const bool lit = !paused && (clamped > 0.03f);
    ID2D1Brush* br = lit ? activeBr : dimBr;
    if (!br) return;
    for (int i = 0; i < 3; ++i) {
        const float bh = paused ? 2.4f : std::min(11.0f, baseH[i] + clamped * gainMul[i]);
        const float bx = leftX + static_cast<float>(i) * 4.2f;
        rt->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(bx, midY - bh * 0.5f, bx + 2.3f, midY + bh * 0.5f), 1.15f, 1.15f), br);
    }
}

void drawTransparentToggleIcon(ID2D1RenderTarget* rt, float cx, float cy, bool transparentActive, ID2D1Brush* br) {
    if (!rt || !br) return;
    const float l = cx - 5.2f, r = cx + 5.2f, t = cy - 4.3f, b = cy + 4.3f;
    if (transparentActive) {
        const float k = 2.6f;
        rt->DrawLine(D2D1::Point2F(l, t + k), D2D1::Point2F(l, t), br, 1.25f);
        rt->DrawLine(D2D1::Point2F(l, t), D2D1::Point2F(l + k, t), br, 1.25f);
        rt->DrawLine(D2D1::Point2F(r - k, t), D2D1::Point2F(r, t), br, 1.25f);
        rt->DrawLine(D2D1::Point2F(r, t), D2D1::Point2F(r, t + k), br, 1.25f);
        rt->DrawLine(D2D1::Point2F(l, b - k), D2D1::Point2F(l, b), br, 1.25f);
        rt->DrawLine(D2D1::Point2F(l, b), D2D1::Point2F(l + k, b), br, 1.25f);
        rt->DrawLine(D2D1::Point2F(r - k, b), D2D1::Point2F(r, b), br, 1.25f);
        rt->DrawLine(D2D1::Point2F(r, b), D2D1::Point2F(r, b - k), br, 1.25f);
    } else {
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(l, t, r, b), 1.8f, 1.8f), br, 1.2f);
    }
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 3.3f, cy - 0.6f, cx + 3.3f, cy + 0.9f), 0.7f, 0.7f), br);
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 2.2f, cy + 1.6f, cx + 2.2f, cy + 2.9f), 0.65f, 0.65f), br);
}

void drawClearTrashIcon(ID2D1RenderTarget* rt, float cx, float cy, ID2D1Brush* br) {
    if (!rt || !br) return;
    // Minimal geometric trash-can matching Lock / Transparent / Mic stroke weight
    rt->DrawLine(D2D1::Point2F(cx - 1.5f, cy - 4.7f), D2D1::Point2F(cx + 1.5f, cy - 4.7f), br, 1.2f);
    rt->DrawLine(D2D1::Point2F(cx - 1.5f, cy - 4.7f), D2D1::Point2F(cx - 1.5f, cy - 3.3f), br, 1.15f);
    rt->DrawLine(D2D1::Point2F(cx + 1.5f, cy - 4.7f), D2D1::Point2F(cx + 1.5f, cy - 3.3f), br, 1.15f);
    rt->DrawLine(D2D1::Point2F(cx - 4.5f, cy - 3.2f), D2D1::Point2F(cx + 4.5f, cy - 3.2f), br, 1.2f);
    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 3.3f, cy - 3.1f, cx + 3.3f, cy + 4.7f), 1.1f, 1.1f), br, 1.2f);
    rt->DrawLine(D2D1::Point2F(cx - 1.2f, cy - 1.0f), D2D1::Point2F(cx - 1.2f, cy + 2.8f), br, 1.0f);
    rt->DrawLine(D2D1::Point2F(cx + 1.2f, cy - 1.0f), D2D1::Point2F(cx + 1.2f, cy + 2.8f), br, 1.0f);
}

void CaptionGlassSurface::releaseBakedBitmaps() {
    bakedPaneBmp_.Reset();
    bakedPaneWPx_ = bakedPaneHPx_ = 0;
    bakedPaneRadius_ = 0.0f;
    bakedRimBmp_.Reset();
    bakedRimWPx_ = bakedRimHPx_ = 0;
    bakedRimRadius_ = 0.0f;
}

void CaptionGlassSurface::reset() {
    playTriGeom_.Reset();
    speakerConeGeom_.Reset();
    speakerWavesGeom_.Reset();
    micArcGeom_.Reset();
    pinBodyGeom_.Reset();
    roundStroke_.Reset();
    cachedFactory_ = nullptr;

    releaseBakedBitmaps();
    grainBrush_.Reset();
    solidBr_.Reset();
    paneVeilBr_.Reset();
    paneCrystalBr_.Reset();
    paneGlareBr_.Reset();
    paneCrownBr_.Reset();
    capFillBr_.Reset();
    capSheenBr_.Reset();
    capRimBr_.Reset();
    rimBevelBr_.Reset();
    rimInnerBr_.Reset();
    cachedRt_ = nullptr;
}

bool CaptionGlassSurface::ensureIconGeometries(ID2D1Factory* factory) {
    if (!factory) return false;
    if (cachedFactory_ == factory && playTriGeom_ && speakerConeGeom_ &&
        speakerWavesGeom_ && micArcGeom_ && pinBodyGeom_ && roundStroke_) {
        return true;
    }

    playTriGeom_.Reset();
    speakerConeGeom_.Reset();
    speakerWavesGeom_.Reset();
    micArcGeom_.Reset();
    pinBodyGeom_.Reset();
    roundStroke_.Reset();

    {
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(factory->CreatePathGeometry(&playTriGeom_)) || !playTriGeom_ ||
            FAILED(playTriGeom_->Open(&sink)) || !sink) {
            return false;
        }
        sink->BeginFigure(D2D1::Point2F(-3.2f, -4.6f), D2D1_FIGURE_BEGIN_FILLED);
        sink->AddLine(D2D1::Point2F(4.4f, 0.0f));
        sink->AddLine(D2D1::Point2F(-3.2f, 4.6f));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        sink->Close();
    }
    {
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(factory->CreatePathGeometry(&speakerConeGeom_)) || !speakerConeGeom_ ||
            FAILED(speakerConeGeom_->Open(&sink)) || !sink) {
            return false;
        }
        sink->BeginFigure(D2D1::Point2F(-4.8f, -1.9f), D2D1_FIGURE_BEGIN_FILLED);
        sink->AddLine(D2D1::Point2F(-2.4f, -1.9f));
        sink->AddLine(D2D1::Point2F(0.3f, -4.4f));
        sink->AddLine(D2D1::Point2F(0.3f, 4.4f));
        sink->AddLine(D2D1::Point2F(-2.4f, 1.9f));
        sink->AddLine(D2D1::Point2F(-4.8f, 1.9f));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        sink->Close();
    }
    {
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(factory->CreatePathGeometry(&speakerWavesGeom_)) || !speakerWavesGeom_ ||
            FAILED(speakerWavesGeom_->Open(&sink)) || !sink) {
            return false;
        }
        sink->BeginFigure(D2D1::Point2F(2.0f, -2.1f), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(2.0f, 2.1f), D2D1::SizeF(2.5f, 2.5f),
                                      0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);

        sink->BeginFigure(D2D1::Point2F(3.7f, -3.6f), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(3.7f, 3.6f), D2D1::SizeF(4.3f, 4.3f),
                                      0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->Close();
    }
    {
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(factory->CreatePathGeometry(&micArcGeom_)) || !micArcGeom_ ||
            FAILED(micArcGeom_->Open(&sink)) || !sink) {
            return false;
        }
        sink->BeginFigure(D2D1::Point2F(-3.6f, -0.6f), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(3.6f, -0.6f), D2D1::SizeF(3.6f, 3.4f),
                                      0.0f, D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->Close();
    }
    {
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(factory->CreatePathGeometry(&pinBodyGeom_)) || !pinBodyGeom_ ||
            FAILED(pinBodyGeom_->Open(&sink)) || !sink) {
            return false;
        }
        sink->BeginFigure(D2D1::Point2F(-1.9f, -4.4f), D2D1_FIGURE_BEGIN_FILLED);
        sink->AddLine(D2D1::Point2F(1.9f, -4.4f));
        sink->AddLine(D2D1::Point2F(2.1f, -0.5f));
        sink->AddLine(D2D1::Point2F(4.0f, 1.1f));
        sink->AddLine(D2D1::Point2F(-4.0f, 1.1f));
        sink->AddLine(D2D1::Point2F(-2.1f, -0.5f));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        sink->Close();
    }
    {
        D2D1_STROKE_STYLE_PROPERTIES ssp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        if (FAILED(factory->CreateStrokeStyle(ssp, nullptr, 0, &roundStroke_)) || !roundStroke_) {
            return false;
        }
    }

    cachedFactory_ = factory;
    return true;
}

void CaptionGlassSurface::drawPausePlayIcon(ID2D1RenderTarget* rt, ID2D1Factory* factory,
                                            float cx, float cy, bool paused, ID2D1Brush* br) {
    if (!rt || !br) return;
    if (!paused) {
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 3.9f, cy - 4.5f, cx - 1.3f, cy + 4.5f), 0.9f, 0.9f), br);
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + 1.3f, cy - 4.5f, cx + 3.9f, cy + 4.5f), 0.9f, 0.9f), br);
        return;
    }
    if (!ensureIconGeometries(factory)) return;
    D2D1_MATRIX_3X2_F prev{};
    rt->GetTransform(&prev);
    rt->SetTransform(D2D1::Matrix3x2F::Translation(cx, cy) * prev);
    rt->FillGeometry(playTriGeom_.Get(), br);
    rt->SetTransform(prev);
}

void CaptionGlassSurface::drawSpeakerIcon(ID2D1RenderTarget* rt, ID2D1Factory* factory,
                                          float cx, float cy, ID2D1Brush* br) {
    if (!rt || !br || !ensureIconGeometries(factory)) return;
    D2D1_MATRIX_3X2_F prev{};
    rt->GetTransform(&prev);
    rt->SetTransform(D2D1::Matrix3x2F::Translation(cx, cy) * prev);
    rt->FillGeometry(speakerConeGeom_.Get(), br);
    rt->DrawGeometry(speakerWavesGeom_.Get(), br, 1.15f);
    rt->SetTransform(prev);
}

void CaptionGlassSurface::drawMicIcon(ID2D1RenderTarget* rt, ID2D1Factory* factory,
                                      float cx, float cy, ID2D1Brush* br) {
    if (!rt || !br) return;
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 2.0f, cy - 5.0f, cx + 2.0f, cy + 0.6f), 2.0f, 2.0f), br);
    if (ensureIconGeometries(factory)) {
        D2D1_MATRIX_3X2_F prev{};
        rt->GetTransform(&prev);
        rt->SetTransform(D2D1::Matrix3x2F::Translation(cx, cy) * prev);
        rt->DrawGeometry(micArcGeom_.Get(), br, 1.15f);
        rt->SetTransform(prev);
    }
    rt->DrawLine(D2D1::Point2F(cx, cy + 2.8f), D2D1::Point2F(cx, cy + 4.9f), br, 1.15f);
    rt->DrawLine(D2D1::Point2F(cx - 2.3f, cy + 4.9f), D2D1::Point2F(cx + 2.3f, cy + 4.9f), br, 1.15f);
}

void CaptionGlassSurface::drawPinIcon(ID2D1RenderTarget* rt, ID2D1Factory* factory,
                                      float cx, float cy, bool pinned, ID2D1Brush* br) {
    if (!rt || !br || !ensureIconGeometries(factory)) return;
    D2D1_MATRIX_3X2_F prev{};
    rt->GetTransform(&prev);
    const D2D1_MATRIX_3X2_F rot = pinned ? D2D1::Matrix3x2F::Identity() : D2D1::Matrix3x2F::Rotation(38.0f);
    rt->SetTransform(rot * D2D1::Matrix3x2F::Translation(cx, cy) * prev);
    if (pinned) {
        rt->FillGeometry(pinBodyGeom_.Get(), br);
        rt->DrawGeometry(pinBodyGeom_.Get(), br, 0.75f, roundStroke_.Get());
    } else {
        rt->DrawGeometry(pinBodyGeom_.Get(), br, 1.2f, roundStroke_.Get());
    }
    rt->DrawLine(D2D1::Point2F(-2.9f, -4.4f), D2D1::Point2F(2.9f, -4.4f), br, pinned ? 1.55f : 1.3f, roundStroke_.Get());
    rt->DrawLine(D2D1::Point2F(0.0f, 1.1f), D2D1::Point2F(0.0f, 5.1f), br, pinned ? 1.45f : 1.25f, roundStroke_.Get());
    rt->SetTransform(prev);
}

bool CaptionGlassSurface::ensureGlassBrushes(ID2D1RenderTarget* rt) {
    if (!rt) return false;
    if (cachedRt_ == rt && grainBrush_ && solidBr_ && paneVeilBr_ && rimInnerBr_) {
        return true;
    }

    releaseBakedBitmaps();
    grainBrush_.Reset();
    solidBr_.Reset();
    paneVeilBr_.Reset();
    paneCrystalBr_.Reset();
    paneGlareBr_.Reset();
    paneCrownBr_.Reset();
    capFillBr_.Reset();
    capSheenBr_.Reset();
    capRimBr_.Reset();
    rimBevelBr_.Reset();
    rimInnerBr_.Reset();
    cachedRt_ = nullptr;

    // Deterministic seamless 64x64 fine frosted-glass crystalline grain (premultiplied BGRA).
    constexpr UINT kDim = 64;
    std::array<uint8_t, kDim * kDim * 4> pbgra{};
    uint32_t state = 0x5A17C3E9u;
    for (UINT i = 0; i < kDim * kDim; ++i) {
        state = state * 1664525u + 1013904223u;
        const uint32_t v = (state >> 24) & 0xFFu;
        const size_t o = static_cast<size_t>(i) * 4;
        if (v > 192u) {
            const uint8_t a = static_cast<uint8_t>(6u + ((v - 192u) * 6u) / 64u);
            pbgra[o + 0] = a;
            pbgra[o + 1] = static_cast<uint8_t>((a * 248u) / 255u);
            pbgra[o + 2] = static_cast<uint8_t>((a * 240u) / 255u);
            pbgra[o + 3] = a;
        } else if (v < 62u) {
            const uint8_t a = static_cast<uint8_t>(4u + ((62u - v) * 4u) / 62u);
            pbgra[o + 0] = static_cast<uint8_t>((a * 72u) / 255u);
            pbgra[o + 1] = static_cast<uint8_t>((a * 48u) / 255u);
            pbgra[o + 2] = static_cast<uint8_t>((a * 28u) / 255u);
            pbgra[o + 3] = a;
        }
    }

    D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    ComPtr<ID2D1Bitmap> bmp;
    if (FAILED(rt->CreateBitmap(D2D1::SizeU(kDim, kDim), pbgra.data(), kDim * 4, bp, &bmp)) || !bmp) {
        return false;
    }
    D2D1_BITMAP_BRUSH_PROPERTIES bbp = D2D1::BitmapBrushProperties(
        D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
    if (FAILED(rt->CreateBitmapBrush(bmp.Get(), bbp, &grainBrush_)) || !grainBrush_) {
        return false;
    }
    if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &solidBr_)) || !solidBr_) {
        return false;
    }

    const D2D1_POINT_2F zero = D2D1::Point2F(0.0f, 0.0f);
    const D2D1_POINT_2F unit = D2D1::Point2F(0.0f, 1.0f);

    static constexpr D2D1_GRADIENT_STOP kVeilStops[3] = {
        { 0.00f, { 0.11f, 0.16f, 0.25f, 0.17f } },
        { 0.50f, { 0.08f, 0.13f, 0.21f, 0.12f } },
        { 1.00f, { 0.12f, 0.18f, 0.28f, 0.17f } },
    };
    static constexpr D2D1_GRADIENT_STOP kCrystalStops[4] = {
        { 0.00f, { 0.92f, 0.96f, 1.00f, 0.26f } },
        { 0.30f, { 0.76f, 0.87f, 0.98f, 0.13f } },
        { 0.72f, { 0.60f, 0.74f, 0.90f, 0.10f } },
        { 1.00f, { 0.84f, 0.92f, 1.00f, 0.20f } },
    };
    static constexpr D2D1_GRADIENT_STOP kGlareStops[6] = {
        { 0.00f, { 1.00f, 1.00f, 1.00f, 0.24f } },
        { 0.22f, { 1.00f, 1.00f, 1.00f, 0.11f } },
        { 0.40f, { 1.00f, 1.00f, 1.00f, 0.00f } },
        { 0.56f, { 0.92f, 0.97f, 1.00f, 0.07f } },
        { 0.72f, { 1.00f, 1.00f, 1.00f, 0.00f } },
        { 1.00f, { 0.90f, 0.96f, 1.00f, 0.07f } },
    };
    static constexpr D2D1_GRADIENT_STOP kTopSheenStops[3] = {
        { 0.00f, { 1.00f, 1.00f, 1.00f, 0.24f } },
        { 0.55f, { 0.95f, 0.98f, 1.00f, 0.07f } },
        { 1.00f, { 1.00f, 1.00f, 1.00f, 0.00f } },
    };
    static constexpr D2D1_GRADIENT_STOP kCapStops[2] = {
        { 0.00f, { 0.09f, 0.14f, 0.22f, 0.48f } },
        { 1.00f, { 0.06f, 0.10f, 0.17f, 0.36f } },
    };
    static constexpr D2D1_GRADIENT_STOP kCapSheenStops[2] = {
        { 0.00f, { 1.00f, 1.00f, 1.00f, 0.22f } },
        { 1.00f, { 1.00f, 1.00f, 1.00f, 0.00f } },
    };
    static constexpr D2D1_GRADIENT_STOP kCapRimStops[3] = {
        { 0.00f, { 1.00f, 1.00f, 1.00f, 0.56f } },
        { 0.50f, { 0.80f, 0.91f, 1.00f, 0.26f } },
        { 1.00f, { 1.00f, 1.00f, 1.00f, 0.40f } },
    };
    static constexpr D2D1_GRADIENT_STOP kRimBevelStops[4] = {
        { 0.00f, { 1.00f, 1.00f, 1.00f, 0.92f } },
        { 0.35f, { 0.76f, 0.89f, 1.00f, 0.44f } },
        { 0.72f, { 0.68f, 0.84f, 0.99f, 0.38f } },
        { 1.00f, { 1.00f, 1.00f, 1.00f, 0.74f } },
    };
    static constexpr D2D1_GRADIENT_STOP kRimInnerStops[3] = {
        { 0.00f, { 1.00f, 1.00f, 1.00f, 0.56f } },
        { 0.30f, { 0.90f, 0.96f, 1.00f, 0.14f } },
        { 1.00f, { 1.00f, 1.00f, 1.00f, 0.06f } },
    };

    paneVeilBr_    = makeLinearGradientBrush(rt, zero, unit, kVeilStops, 3);
    paneCrystalBr_ = makeLinearGradientBrush(rt, zero, unit, kCrystalStops, 4);
    paneGlareBr_   = makeLinearGradientBrush(rt, zero, unit, kGlareStops, 6);
    paneCrownBr_   = makeLinearGradientBrush(rt, zero, unit, kTopSheenStops, 3);
    capFillBr_     = makeLinearGradientBrush(rt, zero, unit, kCapStops, 2);
    capSheenBr_    = makeLinearGradientBrush(rt, zero, unit, kCapSheenStops, 2);
    capRimBr_      = makeLinearGradientBrush(rt, zero, unit, kCapRimStops, 3);
    rimBevelBr_    = makeLinearGradientBrush(rt, zero, unit, kRimBevelStops, 4);
    rimInnerBr_    = makeLinearGradientBrush(rt, zero, unit, kRimInnerStops, 3);

    if (!paneVeilBr_ || !paneCrystalBr_ || !paneGlareBr_ || !paneCrownBr_ ||
        !capFillBr_ || !capSheenBr_ || !capRimBr_ || !rimBevelBr_ || !rimInnerBr_) {
        return false;
    }

    cachedRt_ = rt;
    return true;
}

void CaptionGlassSurface::renderPanePasses(ID2D1RenderTarget* target,
                                           const D2D1_ROUNDED_RECT& cardRR,
                                           float wDip, float hDip, float g) {
    paneVeilBr_->SetStartPoint(D2D1::Point2F(0.0f, 0.0f));
    paneVeilBr_->SetEndPoint(D2D1::Point2F(0.0f, hDip));
    paneVeilBr_->SetOpacity(g);
    target->FillRoundedRectangle(cardRR, paneVeilBr_.Get());

    paneCrystalBr_->SetStartPoint(D2D1::Point2F(0.0f, 0.0f));
    paneCrystalBr_->SetEndPoint(D2D1::Point2F(wDip * 0.26f, hDip));
    paneCrystalBr_->SetOpacity(g);
    target->FillRoundedRectangle(cardRR, paneCrystalBr_.Get());

    paneGlareBr_->SetStartPoint(D2D1::Point2F(wDip * 0.05f, 0.0f));
    paneGlareBr_->SetEndPoint(D2D1::Point2F(wDip * 0.62f, hDip));
    paneGlareBr_->SetOpacity(g);
    target->FillRoundedRectangle(cardRR, paneGlareBr_.Get());

    const float crownH = std::min(hDip - 2.0f, 34.0f);
    paneCrownBr_->SetStartPoint(D2D1::Point2F(0.0f, 1.0f));
    paneCrownBr_->SetEndPoint(D2D1::Point2F(0.0f, crownH));
    paneCrownBr_->SetOpacity(g);
    target->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(1.2f, 1.2f, wDip - 1.2f, crownH),
                          std::max(4.0f, cardRR.radiusX - 1.0f), std::max(4.0f, cardRR.radiusY - 1.0f)),
        paneCrownBr_.Get());

    grainBrush_->SetOpacity(g);
    target->FillRoundedRectangle(cardRR, grainBrush_.Get());
}

void CaptionGlassSurface::drawFrostedGlassPane(ID2D1RenderTarget* rt,
                                               const D2D1_ROUNDED_RECT& cardRR,
                                               float wDip, float hDip,
                                               float intensity,
                                               bool allowBitmapCache) {
    const float g = std::clamp(intensity, 0.0f, 1.0f);
    if (!rt || g <= 0.01f || !ensureGlassBrushes(rt)) return;

    if (allowBitmapCache && wDip > 1.0f && hDip > 1.0f) {
        FLOAT dpiX = 96.0f, dpiY = 96.0f;
        rt->GetDpi(&dpiX, &dpiY);
        const float scX = std::max(1.0f, dpiX / 96.0f);
        const float scY = std::max(1.0f, dpiY / 96.0f);
        const UINT pxW = static_cast<UINT>(std::clamp<int>(static_cast<int>(std::lround(wDip * scX)), 1, 4096));
        const UINT pxH = static_cast<UINT>(std::clamp<int>(static_cast<int>(std::lround(hDip * scY)), 1, 4096));
        if (!bakedPaneBmp_ || bakedPaneWPx_ != pxW || bakedPaneHPx_ != pxH ||
            std::fabs(bakedPaneRadius_ - cardRR.radiusX) > 0.05f) {
            bakedPaneBmp_.Reset();
            ComPtr<ID2D1BitmapRenderTarget> offRt;
            const D2D1_SIZE_F dipSz = D2D1::SizeF(wDip, hDip);
            const D2D1_SIZE_U pxSz = D2D1::SizeU(pxW, pxH);
            const D2D1_PIXEL_FORMAT pf = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
            if (SUCCEEDED(rt->CreateCompatibleRenderTarget(&dipSz, &pxSz, &pf,
                                                           D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &offRt)) &&
                offRt) {
                offRt->BeginDraw();
                offRt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                offRt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
                renderPanePasses(offRt.Get(), cardRR, wDip, hDip, 1.0f);
                if (SUCCEEDED(offRt->EndDraw()) && SUCCEEDED(offRt->GetBitmap(&bakedPaneBmp_)) && bakedPaneBmp_) {
                    bakedPaneWPx_ = pxW;
                    bakedPaneHPx_ = pxH;
                    bakedPaneRadius_ = cardRR.radiusX;
                }
            }
        }
        if (bakedPaneBmp_) {
            rt->DrawBitmap(bakedPaneBmp_.Get(), D2D1::RectF(0.0f, 0.0f, wDip, hDip),
                           g, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
            return;
        }
    }
    renderPanePasses(rt, cardRR, wDip, hDip, g);
}

void CaptionGlassSurface::drawFrostedGlassCapsule(ID2D1RenderTarget* rt,
                                                  float x0, float x1,
                                                  float intensity) {
    const float g = std::clamp(intensity, 0.0f, 1.0f);
    if (!rt || g <= 0.01f || x1 <= x0 + 4.0f || !ensureGlassBrushes(rt)) return;

    const D2D1_ROUNDED_RECT gr = D2D1::RoundedRect(D2D1::RectF(x0, 3.0f, x1, 31.0f), 9.5f, 9.5f);
    const D2D1_ROUNDED_RECT grOut = D2D1::RoundedRect(D2D1::RectF(x0 - 0.6f, 2.4f, x1 + 0.6f, 31.6f), 10.0f, 10.0f);

    capFillBr_->SetStartPoint(D2D1::Point2F(0.0f, 3.0f));
    capFillBr_->SetEndPoint(D2D1::Point2F(0.0f, 31.0f));
    capFillBr_->SetOpacity(g);
    rt->FillRoundedRectangle(gr, capFillBr_.Get());

    capSheenBr_->SetStartPoint(D2D1::Point2F(0.0f, 3.5f));
    capSheenBr_->SetEndPoint(D2D1::Point2F(0.0f, 16.0f));
    capSheenBr_->SetOpacity(g);
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x0 + 1.0f, 3.6f, x1 - 1.0f, 16.0f), 8.5f, 8.5f), capSheenBr_.Get());

    solidBr_->SetColor(D2D1::ColorF(0.03f, 0.06f, 0.12f, 0.24f * g));
    solidBr_->SetOpacity(1.0f);
    rt->DrawRoundedRectangle(grOut, solidBr_.Get(), 0.9f);

    capRimBr_->SetStartPoint(D2D1::Point2F(x0, 3.0f));
    capRimBr_->SetEndPoint(D2D1::Point2F(x1, 31.0f));
    capRimBr_->SetOpacity(g);
    rt->DrawRoundedRectangle(gr, capRimBr_.Get(), 0.95f);
}

void CaptionGlassSurface::renderRimPasses(ID2D1RenderTarget* target,
                                          const D2D1_ROUNDED_RECT& cardRR,
                                          float wDip, float hDip, float g) {
    solidBr_->SetColor(D2D1::ColorF(0.05f, 0.09f, 0.16f, 0.28f * g));
    solidBr_->SetOpacity(1.0f);
    target->DrawRoundedRectangle(cardRR, solidBr_.Get(), 1.35f);

    const D2D1_ROUNDED_RECT midRR = D2D1::RoundedRect(
        D2D1::RectF(1.15f, 1.15f, wDip - 1.15f, hDip - 1.15f),
        std::max(4.0f, cardRR.radiusX - 0.65f), std::max(4.0f, cardRR.radiusY - 0.65f));
    rimBevelBr_->SetStartPoint(D2D1::Point2F(0.0f, 0.0f));
    rimBevelBr_->SetEndPoint(D2D1::Point2F(wDip, hDip));
    rimBevelBr_->SetOpacity(g);
    target->DrawRoundedRectangle(midRR, rimBevelBr_.Get(), 1.35f);

    const D2D1_ROUNDED_RECT inRR = D2D1::RoundedRect(
        D2D1::RectF(2.2f, 2.2f, wDip - 2.2f, hDip - 2.2f),
        std::max(3.5f, cardRR.radiusX - 1.7f), std::max(3.5f, cardRR.radiusY - 1.7f));
    rimInnerBr_->SetStartPoint(D2D1::Point2F(0.0f, 2.0f));
    rimInnerBr_->SetEndPoint(D2D1::Point2F(0.0f, hDip - 2.0f));
    rimInnerBr_->SetOpacity(g);
    target->DrawRoundedRectangle(inRR, rimInnerBr_.Get(), 0.9f);
}

void CaptionGlassSurface::drawFrostedGlassRim(ID2D1RenderTarget* rt,
                                              const D2D1_ROUNDED_RECT& cardRR,
                                              float wDip, float hDip,
                                              float intensity,
                                              bool allowBitmapCache) {
    const float g = std::clamp(intensity, 0.0f, 1.0f);
    if (!rt || g <= 0.01f || !ensureGlassBrushes(rt)) return;

    if (allowBitmapCache && wDip > 1.0f && hDip > 1.0f) {
        FLOAT dpiX = 96.0f, dpiY = 96.0f;
        rt->GetDpi(&dpiX, &dpiY);
        const float scX = std::max(1.0f, dpiX / 96.0f);
        const float scY = std::max(1.0f, dpiY / 96.0f);
        const UINT pxW = static_cast<UINT>(std::clamp<int>(static_cast<int>(std::lround(wDip * scX)), 1, 4096));
        const UINT pxH = static_cast<UINT>(std::clamp<int>(static_cast<int>(std::lround(hDip * scY)), 1, 4096));
        if (!bakedRimBmp_ || bakedRimWPx_ != pxW || bakedRimHPx_ != pxH ||
            std::fabs(bakedRimRadius_ - cardRR.radiusX) > 0.05f) {
            bakedRimBmp_.Reset();
            ComPtr<ID2D1BitmapRenderTarget> offRt;
            const D2D1_SIZE_F dipSz = D2D1::SizeF(wDip, hDip);
            const D2D1_SIZE_U pxSz = D2D1::SizeU(pxW, pxH);
            const D2D1_PIXEL_FORMAT pf = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
            if (SUCCEEDED(rt->CreateCompatibleRenderTarget(&dipSz, &pxSz, &pf,
                                                           D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &offRt)) &&
                offRt) {
                offRt->BeginDraw();
                offRt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                offRt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
                renderRimPasses(offRt.Get(), cardRR, wDip, hDip, 1.0f);
                if (SUCCEEDED(offRt->EndDraw()) && SUCCEEDED(offRt->GetBitmap(&bakedRimBmp_)) && bakedRimBmp_) {
                    bakedRimWPx_ = pxW;
                    bakedRimHPx_ = pxH;
                    bakedRimRadius_ = cardRR.radiusX;
                }
            }
        }
        if (bakedRimBmp_) {
            rt->DrawBitmap(bakedRimBmp_.Get(), D2D1::RectF(0.0f, 0.0f, wDip, hDip),
                           g, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
            return;
        }
    }
    renderRimPasses(rt, cardRR, wDip, hDip, g);
}

} // namespace ui
} // namespace hoverdict
