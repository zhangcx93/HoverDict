#include "ui/win/caption_glass.h"
#include "ui/win/caption_window.h"
#include "ui/win/d2d_surface.h"

#include <algorithm>
#include <array>
#include <cstdint>

using Microsoft::WRL::ComPtr;

namespace hoverdict {
namespace ui {

void drawLiveCaptionTitleGlyph(ID2D1RenderTarget* rt,
                               ID2D1Factory* /*factory*/,
                               const RectF& btnRect,
                               bool liveActive,
                               bool hovered,
                               const UiPalette& pal) {
    if (!rt || btnRect.empty()) return;

    const D2D1_COLOR_F liveRed = D2D1::ColorF(0.95f, 0.28f, 0.30f, 1.0f);
    const D2D1_ROUNDED_RECT btnRR = D2D1::RoundedRect(
        D2D1::RectF(btnRect.left, btnRect.top, btnRect.right, btnRect.bottom),
        kRadiusControl, kRadiusControl);

    if (liveActive) {
        ComPtr<ID2D1SolidColorBrush> bgBr, bdBr;
        rt->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.28f, 0.30f, hovered ? 0.24f : 0.15f), &bgBr);
        rt->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.28f, 0.30f, hovered ? 0.58f : 0.40f), &bdBr);
        rt->FillRoundedRectangle(btnRR, bgBr.Get());
        rt->DrawRoundedRectangle(btnRR, bdBr.Get(), 1.0f);
    } else if (hovered) {
        ComPtr<ID2D1SolidColorBrush> hBr;
        rt->CreateSolidColorBrush(pal.controlHover, &hBr);
        rt->FillRoundedRectangle(btnRR, hBr.Get());
    }

    const float cx = (btnRect.left + btnRect.right) * 0.5f;
    const float cy = (btnRect.top + btnRect.bottom) * 0.5f;

    ComPtr<ID2D1SolidColorBrush> fgBr;
    const D2D1_COLOR_F fgCol = liveActive ? liveRed : (hovered ? pal.accentText : pal.textSecondary);
    rt->CreateSolidColorBrush(fgCol, &fgBr);

    const D2D1_ROUNDED_RECT box = D2D1::RoundedRect(
        D2D1::RectF(cx - 8.2f, cy - 5.8f, cx + 8.2f, cy + 5.8f), 2.5f, 2.5f);
    rt->DrawRoundedRectangle(box, fgBr.Get(), 1.25f);

    auto drawMiniC = [&](float xMid) {
        const float l = xMid - 2.0f, r = xMid + 1.9f;
        const float t = cy - 2.5f,   b = cy + 2.5f;
        rt->DrawLine(D2D1::Point2F(r, t), D2D1::Point2F(l + 0.5f, t), fgBr.Get(), 1.3f);
        rt->DrawLine(D2D1::Point2F(l, t + 0.4f), D2D1::Point2F(l, b - 0.4f), fgBr.Get(), 1.3f);
        rt->DrawLine(D2D1::Point2F(l + 0.5f, b), D2D1::Point2F(r, b), fgBr.Get(), 1.3f);
    };
    drawMiniC(cx - 3.2f);
    drawMiniC(cx + 3.0f);

    if (liveActive) {
        ComPtr<ID2D1SolidColorBrush> dotBr, haloBr;
        rt->CreateSolidColorBrush(liveRed, &dotBr);
        rt->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.28f, 0.30f, 0.32f), &haloBr);
        const D2D1_POINT_2F dotPt = D2D1::Point2F(cx + 8.2f, cy - 5.8f);
        rt->FillEllipse(D2D1::Ellipse(dotPt, 4.0f, 4.0f), haloBr.Get());
        rt->FillEllipse(D2D1::Ellipse(dotPt, 2.3f, 2.3f), dotBr.Get());
    }
}

void drawPausePlayIcon(ID2D1RenderTarget* rt, ID2D1Factory* factory, float cx, float cy, bool paused, ID2D1Brush* br) {
    if (!paused) {
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 3.9f, cy - 4.5f, cx - 1.3f, cy + 4.5f), 0.9f, 0.9f), br);
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + 1.3f, cy - 4.5f, cx + 3.9f, cy + 4.5f), 0.9f, 0.9f), br);
        return;
    }
    if (!factory) return;
    ComPtr<ID2D1PathGeometry> tri;
    if (FAILED(factory->CreatePathGeometry(&tri)) || !tri) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(tri->Open(&sink)) || !sink) return;
    sink->BeginFigure(D2D1::Point2F(cx - 3.2f, cy - 4.6f), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(D2D1::Point2F(cx + 4.4f, cy));
    sink->AddLine(D2D1::Point2F(cx - 3.2f, cy + 4.6f));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    rt->FillGeometry(tri.Get(), br);
}

void drawSpeakerIcon(ID2D1RenderTarget* rt, ID2D1Factory* factory, float cx, float cy, ID2D1Brush* br) {
    if (!factory) return;
    ComPtr<ID2D1PathGeometry> cone;
    if (SUCCEEDED(factory->CreatePathGeometry(&cone)) && cone) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(cone->Open(&sink)) && sink) {
            sink->BeginFigure(D2D1::Point2F(cx - 4.8f, cy - 1.9f), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(D2D1::Point2F(cx - 2.4f, cy - 1.9f));
            sink->AddLine(D2D1::Point2F(cx + 0.3f, cy - 4.4f));
            sink->AddLine(D2D1::Point2F(cx + 0.3f, cy + 4.4f));
            sink->AddLine(D2D1::Point2F(cx - 2.4f, cy + 1.9f));
            sink->AddLine(D2D1::Point2F(cx - 4.8f, cy + 1.9f));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            rt->FillGeometry(cone.Get(), br);
        }
    }
    ComPtr<ID2D1PathGeometry> waves;
    if (SUCCEEDED(factory->CreatePathGeometry(&waves)) && waves) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(waves->Open(&sink)) && sink) {
            sink->BeginFigure(D2D1::Point2F(cx + 2.0f, cy - 2.1f), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx + 2.0f, cy + 2.1f), D2D1::SizeF(2.5f, 2.5f),
                                          0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);

            sink->BeginFigure(D2D1::Point2F(cx + 3.7f, cy - 3.6f), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx + 3.7f, cy + 3.6f), D2D1::SizeF(4.3f, 4.3f),
                                          0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();
            rt->DrawGeometry(waves.Get(), br, 1.15f);
        }
    }
}

void drawMicIcon(ID2D1RenderTarget* rt, ID2D1Factory* factory, float cx, float cy, ID2D1Brush* br) {
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 2.0f, cy - 5.0f, cx + 2.0f, cy + 0.6f), 2.0f, 2.0f), br);
    if (factory) {
        ComPtr<ID2D1PathGeometry> arc;
        if (SUCCEEDED(factory->CreatePathGeometry(&arc)) && arc) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(arc->Open(&sink)) && sink) {
                sink->BeginFigure(D2D1::Point2F(cx - 3.6f, cy - 0.6f), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx + 3.6f, cy - 0.6f), D2D1::SizeF(3.6f, 3.4f),
                                              0.0f, D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                rt->DrawGeometry(arc.Get(), br, 1.15f);
            }
        }
    }
    rt->DrawLine(D2D1::Point2F(cx, cy + 2.8f), D2D1::Point2F(cx, cy + 4.9f), br, 1.15f);
    rt->DrawLine(D2D1::Point2F(cx - 2.3f, cy + 4.9f), D2D1::Point2F(cx + 2.3f, cy + 4.9f), br, 1.15f);
}

void drawLockPadlockIcon(ID2D1RenderTarget* rt, float cx, float cy, bool locked, ID2D1Brush* br) {
    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 4.2f, cy - 0.6f, cx + 4.2f, cy + 5.2f), 1.4f, 1.4f), br, 1.25f);
    const float l = cx - 2.6f, r = cx + 2.6f, t = cy - 4.6f;
    rt->DrawLine(D2D1::Point2F(l, t + 1.5f), D2D1::Point2F(l, cy - 0.6f), br, 1.25f);
    rt->DrawLine(D2D1::Point2F(l + 0.6f, t), D2D1::Point2F(r - 0.6f, t), br, 1.25f);
    rt->DrawLine(D2D1::Point2F(r, t + 1.5f), D2D1::Point2F(r, locked ? (cy - 0.6f) : (cy - 2.4f)), br, 1.25f);
}

void drawThreeBarAudioMeter(ID2D1RenderTarget* rt, float leftX, float midY, float level,
                            bool paused, ID2D1Brush* activeBr, ID2D1Brush* dimBr) {
    const float clamped = paused ? 0.0f : std::clamp(level, 0.0f, 1.0f);
    static constexpr float baseH[3] = { 3.4f, 6.2f, 4.4f }, gainMul[3] = { 7.8f, 9.6f, 6.8f };
    const bool lit = !paused && (clamped > 0.03f);
    for (int i = 0; i < 3; ++i) {
        const float bh = paused ? 2.4f : std::min(11.0f, baseH[i] + clamped * gainMul[i]);
        const float bx = leftX + static_cast<float>(i) * 4.2f;
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx, midY - bh * 0.5f, bx + 2.3f, midY + bh * 0.5f), 1.15f, 1.15f), lit ? activeBr : dimBr);
    }
}

void drawTransparentToggleIcon(ID2D1RenderTarget* rt, float cx, float cy, bool transparentActive, ID2D1Brush* br) {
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

void CaptionGlassSurface::reset() {
    grainBrush_.Reset();
    cachedRt_ = nullptr;
}

bool CaptionGlassSurface::ensureFrostGrainBrush(ID2D1RenderTarget* rt) {
    if (!rt) return false;
    if (grainBrush_ && cachedRt_ == rt) return true;
    reset();

    // Deterministic seamless 64x64 fine frosted-glass crystalline grain (premultiplied BGRA).
    constexpr UINT kDim = 64;
    std::array<uint8_t, kDim * kDim * 4> pbgra{};
    uint32_t state = 0x5A17C3E9u;
    for (UINT i = 0; i < kDim * kDim; ++i) {
        state = state * 1664525u + 1013904223u;
        const uint32_t v = (state >> 24) & 0xFFu;
        const size_t o = static_cast<size_t>(i) * 4;
        if (v > 192u) {
            // Refined silky cool-white frost crystal sparkle (alpha 6..12 / 255)
            const uint8_t a = static_cast<uint8_t>(6u + ((v - 192u) * 6u) / 64u);
            pbgra[o + 0] = a;                                           // B (premul)
            pbgra[o + 1] = static_cast<uint8_t>((a * 248u) / 255u);     // G
            pbgra[o + 2] = static_cast<uint8_t>((a * 240u) / 255u);     // R
            pbgra[o + 3] = a;
        } else if (v < 62u) {
            // Subtle cool-slate etched micro-frost (alpha 4..8 / 255)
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
    cachedRt_ = rt;
    return true;
}

void CaptionGlassSurface::drawFrostedGlassPane(ID2D1RenderTarget* rt,
                                               const D2D1_ROUNDED_RECT& cardRR,
                                               float wDip, float hDip,
                                               float intensity) {
    const float g = std::clamp(intensity, 0.0f, 1.0f);
    if (!rt || g <= 0.01f) return;

    // 1) Frosted crystalline body gradient (translucent cool-slate anchor + skylight tint:
    //    reads unmistakably as luminous frosted glass over BOTH #FFFFFF white and #000000 black!)
    const D2D1_GRADIENT_STOP veilStops[3] = {
        { 0.00f, D2D1::ColorF(0.11f, 0.16f, 0.25f, 0.17f * g) },
        { 0.50f, D2D1::ColorF(0.08f, 0.13f, 0.21f, 0.12f * g) },
        { 1.00f, D2D1::ColorF(0.12f, 0.18f, 0.28f, 0.17f * g) },
    };
    if (auto veil = makeLinearGradientBrush(rt, D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(0.0f, hDip), veilStops, 3)) {
        rt->FillRoundedRectangle(cardRR, veil.Get());
    }

    const D2D1_GRADIENT_STOP crystalStops[4] = {
        { 0.00f, D2D1::ColorF(0.92f, 0.96f, 1.00f, 0.26f * g) },
        { 0.30f, D2D1::ColorF(0.76f, 0.87f, 0.98f, 0.13f * g) },
        { 0.72f, D2D1::ColorF(0.60f, 0.74f, 0.90f, 0.10f * g) },
        { 1.00f, D2D1::ColorF(0.84f, 0.92f, 1.00f, 0.20f * g) },
    };
    if (auto body = makeLinearGradientBrush(rt, D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(wDip * 0.26f, hDip), crystalStops, 4)) {
        rt->FillRoundedRectangle(cardRR, body.Get());
    }

    // 2) Sweeping diagonal Liquid Glass specular reflection band (primary + secondary sheen streak)
    const D2D1_GRADIENT_STOP glareStops[6] = {
        { 0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f * g) },
        { 0.22f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f * g) },
        { 0.40f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.00f) },
        { 0.56f, D2D1::ColorF(0.92f, 0.97f, 1.0f, 0.07f * g) },
        { 0.72f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.00f) },
        { 1.00f, D2D1::ColorF(0.90f, 0.96f, 1.0f, 0.07f * g) },
    };
    if (auto glare = makeLinearGradientBrush(
            rt, D2D1::Point2F(wDip * 0.05f, 0.0f), D2D1::Point2F(wDip * 0.62f, hDip), glareStops, 6)) {
        rt->FillRoundedRectangle(cardRR, glare.Get());
    }

    // 3) Curved top-meniscus glass highlight across the upper 34 DIP header lane
    const D2D1_GRADIENT_STOP topSheenStops[3] = {
        { 0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f * g) },
        { 0.55f, D2D1::ColorF(0.95f, 0.98f, 1.0f, 0.07f * g) },
        { 1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.00f) },
    };
    const float crownH = std::min(hDip - 2.0f, 34.0f);
    if (auto crown = makeLinearGradientBrush(rt, D2D1::Point2F(0.0f, 1.0f), D2D1::Point2F(0.0f, crownH), topSheenStops, 3)) {
        rt->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(1.2f, 1.2f, wDip - 1.2f, crownH),
                              std::max(4.0f, cardRR.radiusX - 1.0f), std::max(4.0f, cardRR.radiusY - 1.0f)),
            crown.Get());
    }

    // 4) Tactile frosted crystalline micro-grain texture (cached 64x64 seamless tile)
    if (ensureFrostGrainBrush(rt)) {
        grainBrush_->SetOpacity(g);
        rt->FillRoundedRectangle(cardRR, grainBrush_.Get());
    }
}

void CaptionGlassSurface::drawFrostedGlassCapsule(ID2D1RenderTarget* rt,
                                                  float x0, float x1,
                                                  float intensity) {
    const float g = std::clamp(intensity, 0.0f, 1.0f);
    if (!rt || g <= 0.01f || x1 <= x0 + 4.0f) return;

    const D2D1_ROUNDED_RECT gr = D2D1::RoundedRect(D2D1::RectF(x0, 3.0f, x1, 31.0f), 9.5f, 9.5f);
    const D2D1_ROUNDED_RECT grOut = D2D1::RoundedRect(D2D1::RectF(x0 - 0.6f, 2.4f, x1 + 0.6f, 31.6f), 10.0f, 10.0f);

    // Smoked-crystal glass lens fill: translucent & glassy yet guarantees crisp white icons over #FFFFFF
    const D2D1_GRADIENT_STOP capStops[2] = {
        { 0.00f, D2D1::ColorF(0.09f, 0.14f, 0.22f, 0.48f * g) },
        { 1.00f, D2D1::ColorF(0.06f, 0.10f, 0.17f, 0.36f * g) },
    };
    if (auto capFill = makeLinearGradientBrush(rt, D2D1::Point2F(0.0f, 3.0f), D2D1::Point2F(0.0f, 31.0f), capStops, 2)) {
        rt->FillRoundedRectangle(gr, capFill.Get());
    }

    // Curved top specular lens highlight inside capsule
    const D2D1_GRADIENT_STOP lensSheenStops[2] = {
        { 0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f * g) },
        { 1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.00f) },
    };
    if (auto sheen = makeLinearGradientBrush(rt, D2D1::Point2F(0.0f, 3.5f), D2D1::Point2F(0.0f, 16.0f), lensSheenStops, 2)) {
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x0 + 1.0f, 3.6f, x1 - 1.0f, 16.0f), 8.5f, 8.5f), sheen.Get());
    }

    ComPtr<ID2D1SolidColorBrush> outerBr;
    rt->CreateSolidColorBrush(D2D1::ColorF(0.03f, 0.06f, 0.12f, 0.24f * g), &outerBr);
    rt->DrawRoundedRectangle(grOut, outerBr.Get(), 0.9f);

    const D2D1_GRADIENT_STOP rimStops[3] = {
        { 0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.56f * g) },
        { 0.50f, D2D1::ColorF(0.80f, 0.91f, 1.0f, 0.26f * g) },
        { 1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.40f * g) },
    };
    if (auto rim = makeLinearGradientBrush(rt, D2D1::Point2F(x0, 3.0f), D2D1::Point2F(x1, 31.0f), rimStops, 3)) {
        rt->DrawRoundedRectangle(gr, rim.Get(), 0.95f);
    }
}

void CaptionGlassSurface::drawFrostedGlassRim(ID2D1RenderTarget* rt,
                                              const D2D1_ROUNDED_RECT& cardRR,
                                              float wDip, float hDip,
                                              float intensity) {
    const float g = std::clamp(intensity, 0.0f, 1.0f);
    if (!rt || g <= 0.01f) return;

    // 1) Crisp dark contact hairline outside the rim (gives glass tangible edges over pure #FFFFFF white)
    ComPtr<ID2D1SolidColorBrush> outerHair;
    rt->CreateSolidColorBrush(D2D1::ColorF(0.05f, 0.09f, 0.16f, 0.28f * g), &outerHair);
    rt->DrawRoundedRectangle(cardRR, outerHair.Get(), 1.35f);

    // 2) Main prismatic refractive glass bevel rim (bright specular catches at top-left & bottom-right)
    const D2D1_GRADIENT_STOP rimStops[4] = {
        { 0.00f, D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.92f * g) },
        { 0.35f, D2D1::ColorF(0.76f, 0.89f, 1.00f, 0.44f * g) },
        { 0.72f, D2D1::ColorF(0.68f, 0.84f, 0.99f, 0.38f * g) },
        { 1.00f, D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.74f * g) },
    };
    const D2D1_ROUNDED_RECT midRR = D2D1::RoundedRect(
        D2D1::RectF(1.15f, 1.15f, wDip - 1.15f, hDip - 1.15f),
        std::max(4.0f, cardRR.radiusX - 0.65f), std::max(4.0f, cardRR.radiusY - 0.65f));
    if (auto rim = makeLinearGradientBrush(rt, D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(wDip, hDip), rimStops, 4)) {
        rt->DrawRoundedRectangle(midRR, rim.Get(), 1.35f);
    }

    // 3) Inner top thickness bevel refraction highlight
    const D2D1_GRADIENT_STOP innerStops[3] = {
        { 0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.56f * g) },
        { 0.30f, D2D1::ColorF(0.90f, 0.96f, 1.0f, 0.14f * g) },
        { 1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f * g) },
    };
    const D2D1_ROUNDED_RECT inRR = D2D1::RoundedRect(
        D2D1::RectF(2.2f, 2.2f, wDip - 2.2f, hDip - 2.2f),
        std::max(3.5f, cardRR.radiusX - 1.7f), std::max(3.5f, cardRR.radiusY - 1.7f));
    if (auto inner = makeLinearGradientBrush(rt, D2D1::Point2F(0.0f, 2.0f), D2D1::Point2F(0.0f, hDip - 2.0f), innerStops, 3)) {
        rt->DrawRoundedRectangle(inRR, inner.Get(), 0.9f);
    }
}

} // namespace ui
} // namespace hoverdict
