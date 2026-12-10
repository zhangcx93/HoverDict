#include "ui/win/word_highlight_renderer.h"
#include "ui/win/design_system.h"

#include <algorithm>
#include <cmath>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

namespace {

PointF evalCubicBezier(PointF p0, PointF p1, PointF p2, PointF p3, float t) {
    float u = 1.0f - t, tt = t * t, uu = u * u;
    return {
        uu * u * p0.x + 3.0f * uu * t * p1.x + 3.0f * u * tt * p2.x + tt * t * p3.x,
        uu * u * p0.y + 3.0f * uu * t * p1.y + 3.0f * u * tt * p2.y + tt * t * p3.y
    };
}

PointF evalCubicBezierTangent(PointF p0, PointF p1, PointF p2, PointF p3, float t) {
    float u = 1.0f - t;
    return {
        3.0f * u * u * (p1.x - p0.x) + 6.0f * u * t * (p2.x - p1.x) + 3.0f * t * t * (p3.x - p2.x),
        3.0f * u * u * (p1.y - p0.y) + 6.0f * u * t * (p2.y - p1.y) + 3.0f * t * t * (p3.y - p2.y)
    };
}

ComPtr<ID2D1PathGeometry> buildOrganicBodyPath(ID2D1Factory* factory, const NaturalStrokeSpec& spec, float expandDip) {
    ComPtr<ID2D1PathGeometry> geo;
    ComPtr<ID2D1GeometrySink> sink;
    if (!factory || FAILED(factory->CreatePathGeometry(&geo)) || FAILED(geo->Open(&sink))) return nullptr;

    auto pt = [](float x, float y) { return D2D1::Point2F(x, y); };
    const float ex = expandDip, ey = expandDip * 0.82f;
    const float hDip = std::max(8.0f, spec.botStart.y - spec.topStart.y);
    const float wDip = std::max(8.0f, spec.topEnd.x - spec.topStart.x);
    const float cX = std::min(wDip * 0.22f, std::max(3.2f, hDip * 0.22f));
    const float cY = std::min(hDip * 0.34f, std::max(2.6f, hDip * 0.26f));

    const float tlX = spec.topStart.x - ex * 0.50f, tlY = spec.topStart.y - ey;
    const float trX = spec.topEnd.x   + ex * 0.50f, trY = spec.topEnd.y   - ey;
    const float brX = spec.botEnd.x   + ex * 0.50f, brY = spec.botEnd.y   + ey;
    const float blX = spec.botStart.x - ex * 0.50f, blY = spec.botStart.y + ey;
    const float endPull = std::max(1.2f, std::min(3.2f, hDip * 0.12f)) + ex * 0.55f;

    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
    sink->BeginFigure(pt(tlX + cX, tlY), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddBezier(D2D1::BezierSegment(pt(spec.topCtrl1.x, spec.topCtrl1.y - ey),
                                        pt(spec.topCtrl2.x, spec.topCtrl2.y - ey), pt(trX - cX, trY)));
    sink->AddBezier(D2D1::BezierSegment(pt(trX + endPull * 0.45f, trY), pt(trX + endPull, trY + cY),
                                        pt((trX + brX) * 0.5f + endPull * 0.85f, (trY + brY) * 0.5f)));
    sink->AddBezier(D2D1::BezierSegment(pt(brX + endPull, brY - cY), pt(brX + endPull * 0.45f, brY), pt(brX - cX, brY)));
    sink->AddBezier(D2D1::BezierSegment(pt(spec.botCtrl1.x, spec.botCtrl1.y + ey),
                                        pt(spec.botCtrl2.x, spec.botCtrl2.y + ey), pt(blX + cX, blY)));
    sink->AddBezier(D2D1::BezierSegment(pt(blX - endPull * 0.45f, blY), pt(blX - endPull, blY - cY),
                                        pt((tlX + blX) * 0.5f - endPull * 0.85f, (tlY + blY) * 0.5f)));
    sink->AddBezier(D2D1::BezierSegment(pt(tlX - endPull, tlY + cY), pt(tlX - endPull * 0.45f, tlY), pt(tlX + cX, tlY)));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    return SUCCEEDED(sink->Close()) ? geo : nullptr;
}

ComPtr<ID2D1PathGeometry> buildTaperedUnderlinePath(ID2D1Factory* factory, const NaturalStrokeSpec& spec) {
    ComPtr<ID2D1PathGeometry> geo;
    ComPtr<ID2D1GeometrySink> sink;
    if (!factory || FAILED(factory->CreatePathGeometry(&geo)) || FAILED(geo->Open(&sink))) return nullptr;

    constexpr int kSteps = 16;
    std::vector<D2D1_POINT_2F> upper, lower;
    upper.reserve(kSteps + 1);
    lower.reserve(kSteps + 1);
    const float maxHalfW = spec.underlineThicknessDip * 0.5f;
    for (int i = 0; i <= kSteps; ++i) {
        float t = static_cast<float>(i) / static_cast<float>(kSteps);
        PointF c = evalCubicBezier(spec.underlineStart, spec.underlineCtrl1, spec.underlineCtrl2, spec.underlineEnd, t);
        PointF tan = evalCubicBezierTangent(spec.underlineStart, spec.underlineCtrl1, spec.underlineCtrl2, spec.underlineEnd, t);
        float len = std::sqrt(tan.x * tan.x + tan.y * tan.y);
        float nx = (len > 1e-4f) ? (-tan.y / len) : 0.0f;
        float ny = (len > 1e-4f) ? (tan.x / len) : 1.0f;
        float hw = maxHalfW * (0.24f + 0.76f * std::pow(std::max(0.0f, std::sin(3.14159265f * t)), 0.55f));
        upper.push_back(D2D1::Point2F(c.x - nx * hw, c.y - ny * hw));
        lower.push_back(D2D1::Point2F(c.x + nx * hw, c.y + ny * hw));
    }

    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
    sink->BeginFigure(upper.front(), D2D1_FIGURE_BEGIN_FILLED);
    for (size_t i = 1; i < upper.size(); ++i) sink->AddLine(upper[i]);
    for (size_t i = lower.size(); i > 0; --i) sink->AddLine(lower[i - 1]);
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    return SUCCEEDED(sink->Close()) ? geo : nullptr;
}

struct HighlightInkPalette {
    D2D1_COLOR_F fill, bleed, underline;
};

HighlightInkPalette resolveInkPalette(const WordBackdropStyle& bg) {
    if (bg.isBlueTintedBackdrop) {
        return { ui::rgba(255, 236, 168, 0.28f), ui::rgba(255, 226, 136, 0.11f), ui::rgba(255, 212, 78, 0.92f) };
    }
    if (!bg.isDarkBackdrop) {
        return { ui::rgba(56, 178, 255, 0.23f), ui::rgba(56, 178, 255, 0.085f), ui::rgba(26, 128, 226, 0.78f) };
    }
    return { ui::rgba(71, 224, 255, 0.21f), ui::rgba(71, 224, 255, 0.080f), ui::rgba(71, 230, 255, 0.85f) };
}

} // namespace

bool WordHighlightRenderer::init() {
    return surf_.initMinimal(false);
}

void WordHighlightRenderer::resetDeviceResources() {
    strokeBodyGeo_.Reset();
    strokeOuterGeo_.Reset();
    underlineRibbonGeo_.Reset();
    sweepLayer_.Reset();
    surf_.releaseTargetOnly();
}

void WordHighlightRenderer::releaseAll() {
    resetDeviceResources();
    surf_.release();
}

void WordHighlightRenderer::rebuildGeometries(const NaturalStrokeSpec& spec) {
    strokeBodyGeo_.Reset();
    strokeOuterGeo_.Reset();
    underlineRibbonGeo_.Reset();
    if (!surf_.factory() || !spec.valid) return;
    strokeBodyGeo_ = buildOrganicBodyPath(surf_.factory(), spec, 0.0f);
    strokeOuterGeo_ = buildOrganicBodyPath(surf_.factory(), spec, 1.75f);
    underlineRibbonGeo_ = buildTaperedUnderlinePath(surf_.factory(), spec);
}

bool WordHighlightRenderer::ensureReady(int widthPx, int heightPx) {
    return surf_.ensureRenderTarget() && surf_.ensureBackBuffer(widthPx, heightPx);
}

void WordHighlightRenderer::render(HWND hwnd, const NaturalStrokeSpec& spec, const WordBackdropStyle& backdrop,
                                   float alpha, bool fadingIn, float sweepProgress, bool isRetry) {
    if (!hwnd || !spec.valid || !surf_.beginDraw(spec.surfaceWidthPx, spec.surfaceHeightPx, spec.dpiScale, true)) return;

    ID2D1RenderTarget* rt = surf_.rt();
    const HighlightInkPalette ink = resolveInkPalette(backdrop);
    const float inkL = spec.inkLeftDip, inkR = std::max(inkL + 8.0f, spec.inkRightDip);
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    bool pushedSweep = false;
    if (fadingIn && sweepProgress < 0.995f) {
        const float span = inkR - inkL;
        const float feather = std::max(12.0f, std::min(36.0f, span * 0.28f));
        const float leadX = inkL + (span + feather) * sweepProgress;
        D2D1_GRADIENT_STOP mStops[2] = { { 0.0f, D2D1::ColorF(1, 1, 1, 1) }, { 1.0f, D2D1::ColorF(1, 1, 1, 0) } };
        if (auto maskBr = ui::makeLinearGradientBrush(rt, D2D1::Point2F(leadX - feather, 0.0f), D2D1::Point2F(leadX, 0.0f), mStops, 2)) {
            if (!sweepLayer_) rt->CreateLayer(&sweepLayer_);
            if (sweepLayer_) {
                rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                    D2D1::Matrix3x2F::Identity(), 1.0f, maskBr.Get()), sweepLayer_.Get());
                pushedSweep = true;
            }
        }
    }

    if (strokeOuterGeo_) {
        ComPtr<ID2D1SolidColorBrush> bleedBr;
        if (SUCCEEDED(rt->CreateSolidColorBrush(ink.bleed, &bleedBr))) rt->FillGeometry(strokeOuterGeo_.Get(), bleedBr.Get());
    }
    if (strokeBodyGeo_) {
        D2D1_GRADIENT_STOP stops[4] = {
            { 0.00f, ui::withAlpha(ink.fill, 1.24f) }, { 0.18f, ui::withAlpha(ink.fill, 0.92f) },
            { 0.82f, ui::withAlpha(ink.fill, 0.96f) }, { 1.00f, ui::withAlpha(ink.fill, 1.18f) }
        };
        if (auto fillBr = ui::makeLinearGradientBrush(rt, D2D1::Point2F(inkL, 0.0f), D2D1::Point2F(inkR, 0.0f), stops, 4)) {
            rt->FillGeometry(strokeBodyGeo_.Get(), fillBr.Get());
        }
        D2D1_GRADIENT_STOP vStops[3] = {
            { 0.00f, ui::withAlpha(ink.fill, 0.00f) }, { 0.62f, ui::withAlpha(ink.fill, 0.24f) },
            { 1.00f, ui::withAlpha(ink.fill, 0.36f) }
        };
        if (auto vBr = ui::makeLinearGradientBrush(rt, D2D1::Point2F(0.0f, spec.topStart.y), D2D1::Point2F(0.0f, spec.botStart.y), vStops, 3)) {
            rt->FillGeometry(strokeBodyGeo_.Get(), vBr.Get());
        }
    }
    if (underlineRibbonGeo_) {
        D2D1_GRADIENT_STOP uStops[3] = {
            { 0.00f, ui::withAlpha(ink.underline, 0.82f) }, { 0.45f, ui::withAlpha(ink.underline, 1.00f) },
            { 1.00f, ui::withAlpha(ink.underline, 0.72f) }
        };
        if (auto ulBr = ui::makeLinearGradientBrush(rt, D2D1::Point2F(spec.underlineStart.x, 0.0f),
                                                    D2D1::Point2F(spec.underlineEnd.x, 0.0f), uStops, 3)) {
            rt->FillGeometry(underlineRibbonGeo_.Get(), ulBr.Get());
        }
    }
    if (pushedSweep) rt->PopLayer();

    BYTE alphaByte = static_cast<BYTE>(std::round(255.0f * std::max(0.0f, std::min(1.0f, alpha))));
    if (!surf_.endDrawToLayeredWindow(hwnd, { spec.surfaceLeftPx, spec.surfaceTopPx }, alphaByte)) {
        sweepLayer_.Reset();
        if (!isRetry) render(hwnd, spec, backdrop, alpha, fadingIn, sweepProgress, true);
    }
}

bool WordHighlightRenderer::saveSnapshotPng(const std::wstring& path, uint32_t backdropRgb, float alpha) const {
    return ui::savePremulDibSnapshotPng(surf_.backBuffer(), path, backdropRgb, alpha);
}

bool WordHighlightRenderer::saveCompositeOnImagePng(const std::wstring& path, const NaturalStrokeSpec& spec,
                                                    const CapturedImage& bgImg, float alpha) const {
    const auto& dib = surf_.backBuffer();
    if (!dib.valid() || !bgImg.valid()) return false;

    const int w = dib.width(), h = dib.height();
    const auto* hlSrc = static_cast<const uint8_t*>(dib.bits());
    const float sc = std::max(0.0f, std::min(1.0f, alpha));
    std::vector<uint8_t> out(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        int cy = std::max(0, std::min(bgImg.height - 1, (spec.surfaceTopPx + y) - bgImg.screenY));
        for (int x = 0; x < w; ++x) {
            int cx = std::max(0, std::min(bgImg.width - 1, (spec.surfaceLeftPx + x) - bgImg.screenX));
            const size_t bgIdx = (static_cast<size_t>(cy) * bgImg.width + cx) * 4;
            const size_t hlIdx = (static_cast<size_t>(y) * w + x) * 4;
            float invA = 1.0f - (hlSrc[hlIdx + 3] / 255.0f) * sc;
            out[hlIdx + 0] = static_cast<uint8_t>(std::min(255.0f, hlSrc[hlIdx + 0] * sc + bgImg.bgra[bgIdx + 0] * invA));
            out[hlIdx + 1] = static_cast<uint8_t>(std::min(255.0f, hlSrc[hlIdx + 1] * sc + bgImg.bgra[bgIdx + 1] * invA));
            out[hlIdx + 2] = static_cast<uint8_t>(std::min(255.0f, hlSrc[hlIdx + 2] * sc + bgImg.bgra[bgIdx + 2] * invA));
            out[hlIdx + 3] = 255;
        }
    }
    return ui::saveBgraPng(path, out.data(), w, h);
}

} // namespace hoverdict
