#include "platform/glyph_rasterizer.h"
#include "common/utf8.h"

#include <windows.h>
#include <vector>

namespace hoverdict {
namespace platform {

std::vector<GlyphFontSpec> defaultCjkGlyphFonts() {
    return {
        { "Microsoft YaHei", false },
        { "Microsoft YaHei", true  },
        { "SimSun",          false }
    };
}

struct GlyphRasterizer::Impl {
    static constexpr int kStripCells = 16;
    int canvas = 0;
    int stripW = 0;
    HDC hdc = nullptr;
    HBITMAP hbmp = nullptr;
    HGDIOBJ oldBmp = nullptr;
    HGDIOBJ origFont = nullptr;
    int selectedFontIdx = -1;
    int cachedFontIdx = -1;
    uint32_t cachedBlockBase = 0xFFFFFFFFu;
    WORD cachedGids[kStripCells]{};
    INT cellDx[kStripCells]{};
    const uint8_t* pixels = nullptr;
    std::vector<HFONT> fonts;

    ~Impl() { cleanup(); }

    void cleanup() {
        if (hdc && origFont) {
            SelectObject(hdc, origFont);
            origFont = nullptr;
        }
        selectedFontIdx = -1;
        cachedFontIdx = -1;
        cachedBlockBase = 0xFFFFFFFFu;
        for (HFONT hf : fonts) {
            if (hf) DeleteObject(hf);
        }
        fonts.clear();
        if (hdc && oldBmp) SelectObject(hdc, oldBmp);
        oldBmp = nullptr;
        if (hbmp) { DeleteObject(hbmp); hbmp = nullptr; }
        if (hdc) { DeleteDC(hdc); hdc = nullptr; }
        pixels = nullptr;
        canvas = 0;
        stripW = 0;
    }
};

GlyphRasterizer::GlyphRasterizer() : impl_(std::make_unique<Impl>()) {}
GlyphRasterizer::~GlyphRasterizer() = default;

bool GlyphRasterizer::init(int canvasSize, const std::vector<GlyphFontSpec>& fonts) {
    impl_->cleanup();
    if (canvasSize <= 0 || fonts.empty()) return false;

    HDC hdc = CreateCompatibleDC(nullptr);
    if (!hdc) return false;

    const int stripW = canvasSize * Impl::kStripCells;
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = stripW;
    bmi.bmiHeader.biHeight = -canvasSize; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* dibBits = nullptr;
    HBITMAP hbmp = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &dibBits, nullptr, 0);
    if (!hbmp || !dibBits) {
        if (hbmp) DeleteObject(hbmp);
        DeleteDC(hdc);
        return false;
    }

    impl_->canvas = canvasSize;
    impl_->stripW = stripW;
    impl_->hdc = hdc;
    impl_->hbmp = hbmp;
    impl_->oldBmp = SelectObject(hdc, hbmp);
    impl_->pixels = static_cast<const uint8_t*>(dibBits);
    for (int i = 0; i < Impl::kStripCells; ++i) impl_->cellDx[i] = canvasSize;

    SetBkColor(hdc, RGB(255, 255, 255));
    SetTextColor(hdc, RGB(0, 0, 0));
    SetBkMode(hdc, OPAQUE);

    const int fontPx = std::max(24, (canvasSize * 36) / 52);
    impl_->fonts.reserve(fonts.size());
    for (const auto& f : fonts) {
        std::wstring faceW = utf8ToWide(f.familyUtf8);
        HFONT hf = CreateFontW(-fontPx, 0, 0, 0, f.bold ? FW_BOLD : FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, faceW.c_str());
        impl_->fonts.push_back(hf);
    }
    return true;
}

int GlyphRasterizer::fontCount() const {
    return impl_ ? static_cast<int>(impl_->fonts.size()) : 0;
}

bool GlyphRasterizer::hasFont(int fontIdx) const {
    return impl_ && fontIdx >= 0 && fontIdx < static_cast<int>(impl_->fonts.size()) && impl_->fonts[fontIdx] != nullptr;
}

bool GlyphRasterizer::rasterizeCodepoint(int fontIdx,
                                         uint32_t codepoint,
                                         std::vector<float>& outInkMask,
                                         int& outMinX,
                                         int& outMaxX,
                                         int& outMinY,
                                         int& outMaxY) {
    if (!hasFont(fontIdx) || !impl_->hdc || !impl_->pixels || codepoint > 0xFFFF) return false;
    const int C = impl_->canvas;
    if (impl_->selectedFontIdx != fontIdx) {
        HGDIOBJ prev = SelectObject(impl_->hdc, impl_->fonts[fontIdx]);
        if (!impl_->origFont) impl_->origFont = prev;
        impl_->selectedFontIdx = fontIdx;
    }

    const uint32_t blockBase = codepoint & ~static_cast<uint32_t>(Impl::kStripCells - 1);
    if (impl_->cachedFontIdx != fontIdx || impl_->cachedBlockBase != blockBase) {
        wchar_t batch[Impl::kStripCells];
        for (int i = 0; i < Impl::kStripCells; ++i) {
            const uint32_t cp = blockBase + static_cast<uint32_t>(i);
            batch[i] = (cp >= 0xD800u && cp <= 0xDFFFu) ? L' ' : static_cast<wchar_t>(cp);
        }
        if (GetGlyphIndicesW(impl_->hdc, batch, Impl::kStripCells,
                             impl_->cachedGids, GGI_MARK_NONEXISTING_GLYPHS) != Impl::kStripCells) {
            return false;
        }
        const int pad = std::max(4, (C - std::max(24, (C * 36) / 52)) / 2);
        const RECT stripRect{ 0, 0, impl_->stripW, C };
        GdiSetBatchLimit(1);
        ExtTextOutW(impl_->hdc, pad, pad - 1, ETO_OPAQUE | ETO_CLIPPED,
                    &stripRect, batch, Impl::kStripCells, impl_->cellDx);
        impl_->cachedFontIdx = fontIdx;
        impl_->cachedBlockBase = blockBase;
    }

    const int slot = static_cast<int>(codepoint - blockBase);
    if (impl_->cachedGids[slot] == 0xFFFF || (codepoint >= 0xD800u && codepoint <= 0xDFFFu)) {
        return false;
    }

    outInkMask.resize(static_cast<size_t>(C) * static_cast<size_t>(C));
    const int cellX0 = slot * C;
    const int stride = impl_->stripW * 4;
    const int yEnd = C - 1;
    const int xEnd = C - 1;
    int minX = C, maxX = -1, minY = C, maxY = -1;
    for (int y = 1; y < yEnd; ++y) {
        const uint8_t* row = impl_->pixels + static_cast<size_t>(y) * static_cast<size_t>(stride) +
                             static_cast<size_t>(cellX0) * 4;
        float* dstRow = outInkMask.data() + static_cast<size_t>(y) * static_cast<size_t>(C);
        for (int x = 1; x < xEnd; ++x) {
            const uint8_t g = row[x * 4 + 1];
            const float v = static_cast<float>(255 - g) * (1.0f / 255.0f);
            dstRow[x] = v;
            if (v > 0.14f) {
                if (x < minX) minX = x;
                if (x > maxX) maxX = x;
                if (y < minY) minY = y;
                if (y > maxY) maxY = y;
            }
        }
    }
    if (maxX <= minX || maxY <= minY) return false;
    outMinX = minX;
    outMaxX = maxX;
    outMinY = minY;
    outMaxY = maxY;
    return true;
}

} // namespace platform
} // namespace hoverdict
