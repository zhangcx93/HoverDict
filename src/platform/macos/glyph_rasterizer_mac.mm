#include "platform/glyph_rasterizer.h"

#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>

#include <cmath>
#include <cstring>
#include <vector>

namespace hoverdict {
namespace platform {

std::vector<GlyphFontSpec> defaultCjkGlyphFonts() {
    return {
        { "PingFang SC", false },
        { "PingFang SC", true  },
        { "Songti SC",   false }
    };
}

struct GlyphRasterizer::Impl {
    int canvas = 0;
    std::vector<uint8_t> grayPixels;
    CGContextRef ctx = nullptr;
    std::vector<CTFontRef> fonts;

    ~Impl() { cleanup(); }

    void cleanup() {
        for (CTFontRef f : fonts) {
            if (f) CFRelease(f);
        }
        fonts.clear();
        if (ctx) {
            CGContextRelease(ctx);
            ctx = nullptr;
        }
        grayPixels.clear();
        canvas = 0;
    }
};

GlyphRasterizer::GlyphRasterizer() : impl_(std::make_unique<Impl>()) {}
GlyphRasterizer::~GlyphRasterizer() = default;

bool GlyphRasterizer::init(int canvasSize, const std::vector<GlyphFontSpec>& fonts) {
    impl_->cleanup();
    if (canvasSize <= 0 || fonts.empty()) return false;

    @autoreleasepool {
        impl_->canvas = canvasSize;
        impl_->grayPixels.assign(static_cast<size_t>(canvasSize) * static_cast<size_t>(canvasSize), 255);

        CGColorSpaceRef cs = CGColorSpaceCreateDeviceGray();
        if (!cs) return false;
        impl_->ctx = CGBitmapContextCreate(
            impl_->grayPixels.data(),
            static_cast<size_t>(canvasSize),
            static_cast<size_t>(canvasSize),
            8,
            static_cast<size_t>(canvasSize),
            cs,
            kCGImageAlphaNone);
        CGColorSpaceRelease(cs);
        if (!impl_->ctx) return false;

        CGContextSetAllowsAntialiasing(impl_->ctx, true);
        CGContextSetShouldAntialias(impl_->ctx, true);
        CGContextSetAllowsFontSmoothing(impl_->ctx, false);

        const CGFloat fontPt = std::max<CGFloat>(24.0, (static_cast<CGFloat>(canvasSize) * 36.0) / 52.0);
        impl_->fonts.reserve(fonts.size());
        for (const auto& spec : fonts) {
            NSString* fam = [NSString stringWithUTF8String:spec.familyUtf8.c_str()];
            CTFontRef base = fam ? CTFontCreateWithName((__bridge CFStringRef)fam, fontPt, nullptr) : nullptr;
            CTFontRef finalFont = base;
            if (base && spec.bold) {
                CTFontRef bold = CTFontCreateCopyWithSymbolicTraits(
                    base, fontPt, nullptr, kCTFontBoldTrait, kCTFontBoldTrait);
                if (bold) {
                    CFRelease(base);
                    finalFont = bold;
                }
            }
            impl_->fonts.push_back(finalFont);
        }
        return true;
    }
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
    if (!hasFont(fontIdx) || !impl_->ctx || codepoint > 0xFFFF) return false;

    const int C = impl_->canvas;
    CTFontRef font = impl_->fonts[fontIdx];
    UniChar ch = static_cast<UniChar>(codepoint);
    CGGlyph glyph = 0;
    if (!CTFontGetGlyphsForCharacters(font, &ch, &glyph, 1) || glyph == 0) {
        return false;
    }

    CGRect bbox = CTFontGetBoundingRectsForGlyphs(font, kCTFontOrientationHorizontal, &glyph, nullptr, 1);
    if (bbox.size.width <= 0.0 || bbox.size.height <= 0.0) return false;

    std::memset(impl_->grayPixels.data(), 255, impl_->grayPixels.size());
    CGContextSetGrayFillColor(impl_->ctx, 0.0, 1.0);

    CGPoint pos;
    pos.x = (static_cast<CGFloat>(C) - bbox.size.width) * 0.5 - bbox.origin.x;
    pos.y = (static_cast<CGFloat>(C) - bbox.size.height) * 0.5 - bbox.origin.y;
    CTFontDrawGlyphs(font, &glyph, &pos, 1, impl_->ctx);

    outInkMask.resize(static_cast<size_t>(C) * static_cast<size_t>(C));
    int minX = C, maxX = -1, minY = C, maxY = -1;
    for (int y = 0; y < C; ++y) {
        const uint8_t* row = impl_->grayPixels.data() + static_cast<size_t>(y) * static_cast<size_t>(C);
        for (int x = 0; x < C; ++x) {
            const float v = static_cast<float>(255 - row[x]) / 255.0f;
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
