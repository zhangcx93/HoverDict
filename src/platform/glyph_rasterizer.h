#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace hoverdict {
namespace platform {

struct GlyphFontSpec {
    std::string familyUtf8;
    bool bold = false;
};

// Default 3-font set for font-independent CJK DEF/HOG glyph matching
// (Win: Microsoft YaHei Regular/Bold + SimSun; macOS: PingFang SC Regular/Semibold + Songti SC).
std::vector<GlyphFontSpec> defaultCjkGlyphFonts();

// Platform font glyph rasterizer producing normalized [0..1] ink masks on a square canvas
// (GDI DIBSection on Windows; CoreGraphics + CoreText on macOS).
class GlyphRasterizer {
public:
    GlyphRasterizer();
    ~GlyphRasterizer();

    GlyphRasterizer(const GlyphRasterizer&) = delete;
    GlyphRasterizer& operator=(const GlyphRasterizer&) = delete;

    bool init(int canvasSize, const std::vector<GlyphFontSpec>& fonts);
    int fontCount() const;
    bool hasFont(int fontIdx) const;

    // Rasterizes `codepoint` with font `fontIdx` into `outInkMask` (size = canvasSize * canvasSize).
    // Returns false if the font does not contain a glyph for `codepoint` (skips tofu boxes)
    // or if the rendered bitmap is empty.
    bool rasterizeCodepoint(int fontIdx,
                            uint32_t codepoint,
                            std::vector<float>& outInkMask,
                            int& outMinX,
                            int& outMaxX,
                            int& outMinY,
                            int& outMaxY);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace platform
} // namespace hoverdict
