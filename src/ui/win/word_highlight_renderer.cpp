#include "ui/win/word_highlight_renderer.h"
#include "ui/theme_tokens.h"
#include "ui/win/design_system.h"

#include <algorithm>
#include <cmath>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

namespace {

ComPtr<ID2D1PathGeometry> buildOrganicBodyPath(ID2D1Factory* factory, const NaturalStrokeSpec& spec, float expandDip) {
    ComPtr<ID2D1PathGeometry> geo;
    ComPtr<ID2D1GeometrySink> sink;
    if (!factory || FAILED(factory->CreatePathGeometry(&geo)) || FAILED(geo->Open(&sink))) return nullptr;

    auto pt = [](float x, float y) { return D2D1::Point2F(x, y); };
    const float ex = expandDip, ey = expandDip * 0.78f;
    const float hDip = std::max(8.0f, spec.botStart.y - spec.topStart.y);
    const float wDip = std::max(8.0f, spec.topEnd.x - spec.topStart.x);
    const float cX = std::min(wDip * 0.20f, std::max(2.2f, hDip * 0.18f));
    const float cY = std::min(hDip * 0.32f, std::max(2.0f, hDip * 0.24f));

    const float tlX = spec.topStart.x - ex * 0.45f, tlY = spec.topStart.y - ey;
    const float trX = spec.topEnd.x   + ex * 0.45f, trY = spec.topEnd.y   - ey;
    const float brX = spec.botEnd.x   + ex * 0.45f, brY = spec.botEnd.y   + ey;
    const float blX = spec.botStart.x - ex * 0.45f, blY = spec.botStart.y + ey;
    const float endPull = std::max(0.5f, std::min(1.2f, hDip * 0.06f)) + ex * 0.35f;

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
    const auto c = ui::highlightInkColors(bg.isDarkBackdrop, bg.isBlueTintedBackdrop);
    auto toD2d = [](ui::RgbaColor col) { return D2D1::ColorF(col.r, col.g, col.b, col.a); };
    return { toD2d(c.fill), toD2d(c.bleed), toD2d(c.underline) };
}

} // namespace

bool WordHighlightRenderer::init() {
    return surf_.initMinimal(false);
}

void WordHighlightRenderer::resetDeviceResources() {
    segGeos_.clear();
    sweepLayer_.Reset();
    surf_.releaseBackBuffer();
}

void WordHighlightRenderer::releaseAll() {
    resetDeviceResources();
    surf_.release();
}

void WordHighlightRenderer::rebuildGeometries(const MultiStrokeLayout& layout) {
    segGeos_.clear();
    if (!surf_.factory() || !layout.valid) return;
    segGeos_.reserve(layout.segments.size());
    for (const auto& seg : layout.segments) {
        SegmentGeos g;
        g.body = buildOrganicBodyPath(surf_.factory(), seg, 0.0f);
        g.outer = buildOrganicBodyPath(surf_.factory(), seg, 0.75f);
        g.underline = buildTaperedUnderlinePath(surf_.factory(), seg);
        segGeos_.push_back(std::move(g));
    }
}

bool WordHighlightRenderer::ensureReady(int widthPx, int heightPx) {
    return surf_.ensureRenderTarget() && surf_.ensureBackBuffer(widthPx, heightPx);
}

void WordHighlightRenderer::render(HWND hwnd, const MultiStrokeLayout& layout, const WordBackdropStyle& backdrop,
                                   float alpha, bool fadingIn, float sweepProgress, bool isRetry) {
    if (!hwnd || !layout.valid || layout.segments.size() != segGeos_.size() ||
        !surf_.beginDraw(layout.surfaceWidthPx, layout.surfaceHeightPx, layout.dpiScale, true)) {
        return;
    }

    ID2D1RenderTarget* rt = surf_.rt();
    const HighlightInkPalette ink = resolveInkPalette(backdrop);
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    float totalSpan = 0.0f;
    for (const auto& seg : layout.segments) {
        totalSpan += std::max(8.0f, seg.inkRightDip - seg.inkLeftDip);
    }
    totalSpan = std::max(8.0f, totalSpan);

    ComPtr<ID2D1SolidColorBrush> bleedBr;
    rt->CreateSolidColorBrush(ink.bleed, &bleedBr);

    float accumSpan = 0.0f;
    for (size_t i = 0; i < layout.segments.size(); ++i) {
        const auto& seg = layout.segments[i];
        const auto& geo = segGeos_[i];
        const float inkL = seg.inkLeftDip;
        const float inkR = std::max(inkL + 8.0f, seg.inkRightDip);
        const float segSpan = inkR - inkL;

        float segSweep = 1.0f;
        if (fadingIn && sweepProgress < 0.995f) {
            const float startFrac = accumSpan / totalSpan;
            const float endFrac = (accumSpan + segSpan) / totalSpan;
            segSweep = std::clamp((sweepProgress - startFrac) / std::max(1e-4f, endFrac - startFrac), 0.0f, 1.0f);
        }
        accumSpan += segSpan;
        if (fadingIn && segSweep <= 0.001f) continue;

        bool pushedSweep = false;
        if (fadingIn && segSweep < 0.995f) {
            const float feather = std::max(12.0f, std::min(36.0f, segSpan * 0.28f));
            const float leadX = inkL + (segSpan + feather) * segSweep;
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

        if (geo.outer && bleedBr) {
            rt->FillGeometry(geo.outer.Get(), bleedBr.Get());
        }
        if (geo.body) {
            D2D1_GRADIENT_STOP stops[4] = {
                { 0.00f, ui::withAlpha(ink.fill, 1.24f) }, { 0.18f, ui::withAlpha(ink.fill, 0.92f) },
                { 0.82f, ui::withAlpha(ink.fill, 0.96f) }, { 1.00f, ui::withAlpha(ink.fill, 1.18f) }
            };
            if (auto fillBr = ui::makeLinearGradientBrush(rt, D2D1::Point2F(inkL, 0.0f), D2D1::Point2F(inkR, 0.0f), stops, 4)) {
                rt->FillGeometry(geo.body.Get(), fillBr.Get());
            }
            D2D1_GRADIENT_STOP vStops[3] = {
                { 0.00f, ui::withAlpha(ink.fill, 0.00f) }, { 0.62f, ui::withAlpha(ink.fill, 0.24f) },
                { 1.00f, ui::withAlpha(ink.fill, 0.36f) }
            };
            if (auto vBr = ui::makeLinearGradientBrush(rt, D2D1::Point2F(0.0f, seg.topStart.y), D2D1::Point2F(0.0f, seg.botStart.y), vStops, 3)) {
                rt->FillGeometry(geo.body.Get(), vBr.Get());
            }
        }
        if (geo.underline) {
            D2D1_GRADIENT_STOP uStops[3] = {
                { 0.00f, ui::withAlpha(ink.underline, 0.82f) }, { 0.45f, ui::withAlpha(ink.underline, 1.00f) },
                { 1.00f, ui::withAlpha(ink.underline, 0.72f) }
            };
            if (auto ulBr = ui::makeLinearGradientBrush(rt, D2D1::Point2F(seg.underlineStart.x, 0.0f),
                                                        D2D1::Point2F(seg.underlineEnd.x, 0.0f), uStops, 3)) {
                rt->FillGeometry(geo.underline.Get(), ulBr.Get());
            }
        }
        if (pushedSweep) rt->PopLayer();
    }

    BYTE alphaByte = static_cast<BYTE>(std::round(255.0f * std::max(0.0f, std::min(1.0f, alpha))));
    if (!surf_.endDrawToLayeredWindow(hwnd, { layout.surfaceLeftPx, layout.surfaceTopPx }, alphaByte)) {
        sweepLayer_.Reset();
        if (!isRetry) render(hwnd, layout, backdrop, alpha, fadingIn, sweepProgress, true);
    }
}

bool WordHighlightRenderer::saveSnapshotPng(const std::wstring& path, uint32_t backdropRgb, float alpha) const {
    return ui::savePremulDibSnapshotPng(surf_.backBuffer(), path, backdropRgb, alpha);
}

bool WordHighlightRenderer::saveCompositeOnImagePng(const std::wstring& path, const MultiStrokeLayout& layout,
                                                    const CapturedImage& bgImg, float alpha) const {
    const auto& dib = surf_.backBuffer();
    if (!dib.valid() || !bgImg.valid()) return false;

    const int w = dib.width(), h = dib.height();
    const size_t hlStride = dib.strideBytes();
    const auto* hlSrc = static_cast<const uint8_t*>(dib.bits());
    const float sc = std::max(0.0f, std::min(1.0f, alpha));
    std::vector<uint8_t> out(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        int cy = std::max(0, std::min(bgImg.height - 1, (layout.surfaceTopPx + y) - bgImg.screenY));
        for (int x = 0; x < w; ++x) {
            int cx = std::max(0, std::min(bgImg.width - 1, (layout.surfaceLeftPx + x) - bgImg.screenX));
            const size_t bgIdx = (static_cast<size_t>(cy) * bgImg.width + cx) * 4;
            const size_t srcIdx = static_cast<size_t>(y) * hlStride + static_cast<size_t>(x) * 4;
            const size_t dstIdx = (static_cast<size_t>(y) * w + x) * 4;
            float invA = 1.0f - (hlSrc[srcIdx + 3] / 255.0f) * sc;
            out[dstIdx + 0] = static_cast<uint8_t>(std::min(255.0f, hlSrc[srcIdx + 0] * sc + bgImg.bgra[bgIdx + 0] * invA));
            out[dstIdx + 1] = static_cast<uint8_t>(std::min(255.0f, hlSrc[srcIdx + 1] * sc + bgImg.bgra[bgIdx + 1] * invA));
            out[dstIdx + 2] = static_cast<uint8_t>(std::min(255.0f, hlSrc[srcIdx + 2] * sc + bgImg.bgra[bgIdx + 2] * invA));
            out[dstIdx + 3] = 255;
        }
    }
    return ui::saveBgraPng(path, out.data(), w, h);
}

} // namespace hoverdict
