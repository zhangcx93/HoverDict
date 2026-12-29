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
    int canvas = 0;
    HDC hdc = nullptr;
    HBITMAP hbmp = nullptr;
    HGDIOBJ oldBmp = nullptr;
    HGDIOBJ origFont = nullptr;
    int selectedFontIdx = -1;
    const uint8_t* pixels = nullptr;
    std::vector<HFONT> fonts;

    ~Impl() { cleanup(); }

    void cleanup() {
        if (hdc && origFont) {
            SelectObject(hdc, origFont);
            origFont = nullptr;
        }
        selectedFontIdx = -1;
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
    }
};

GlyphRasterizer::GlyphRasterizer() : impl_(std::make_unique<Impl>()) {}
GlyphRasterizer::~GlyphRasterizer() = default;

bool GlyphRasterizer::init(int canvasSize, const std::vector<GlyphFontSpec>& fonts) {
    impl_->cleanup();
    if (canvasSize <= 0 || fonts.empty()) return false;

    HDC hdc = CreateCompatibleDC(nullptr);
    if (!hdc) return false;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = canvasSize;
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
    impl_->hdc = hdc;
    impl_->hbmp = hbmp;
    impl_->oldBmp = SelectObject(hdc, hbmp);
    impl_->pixels = static_cast<const uint8_t*>(dibBits);

    SetBkColor(hdc, RGB(255, 255, 255));
    SetTextColor(hdc, RGB(0, 0, 0));
    SetBkMode(hdc, OPAQUE);

    impl_->fonts.reserve(fonts.size());
    for (const auto& f : fonts) {
        std::wstring faceW = utf8ToWide(f.familyUtf8);
        HFONT hf = CreateFontW(-32, 0, 0, 0, f.bold ? FW_BOLD : FW_NORMAL, FALSE, FALSE, FALSE,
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
    const wchar_t wch = static_cast<wchar_t>(codepoint);
    if (impl_->selectedFontIdx != fontIdx) {
        HGDIOBJ prev = SelectObject(impl_->hdc, impl_->fonts[fontIdx]);
        if (!impl_->origFont) impl_->origFont = prev;
        impl_->selectedFontIdx = fontIdx;
    }

    WORD gid = 0;
    if (GetGlyphIndicesW(impl_->hdc, &wch, 1, &gid, GGI_MARK_NONEXISTING_GLYPHS) != 1 || gid == 0xFFFF) {
        return false;
    }

    SIZE ext{};
    GetTextExtentPoint32W(impl_->hdc, &wch, 1, &ext);
    const int drawX = (C - static_cast<int>(ext.cx)) / 2;
    const int drawY = (C - static_cast<int>(ext.cy)) / 2;
    const RECT fullRect{ 0, 0, C, C };
    ExtTextOutW(impl_->hdc, drawX, drawY, ETO_OPAQUE, &fullRect, &wch, 1, nullptr);

    outInkMask.resize(static_cast<size_t>(C) * static_cast<size_t>(C));
    int minX = C, maxX = -1, minY = C, maxY = -1;
    for (int y = 0; y < C; ++y) {
        const uint8_t* row = impl_->pixels + static_cast<size_t>(y) * static_cast<size_t>(C) * 4;
        for (int x = 0; x < C; ++x) {
            const uint8_t g = row[x * 4 + 1];
            const float v = static_cast<float>(255 - g) / 255.0f;
            outInkMask[static_cast<size_t>(y) * static_cast<size_t>(C) + static_cast<size_t>(x)] = v;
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
