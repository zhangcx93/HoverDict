#include "platform/image_codec.h"

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>

#include <algorithm>
#include <cstring>

namespace hoverdict {
namespace platform {

bool encodeBgraToJpeg(const uint8_t* bgra,
                      int width,
                      int height,
                      int jpegQuality,
                      std::vector<uint8_t>& outJpeg) {
    outJpeg.clear();
    if (!bgra || width <= 0 || height <= 0) return false;

    @autoreleasepool {
        const size_t stride = static_cast<size_t>(width) * 4;
        const size_t totalBytes = stride * static_cast<size_t>(height);

        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        if (!cs) return false;

        CGDataProviderRef provider = CGDataProviderCreateWithData(nullptr, bgra, totalBytes, nullptr);
        if (!provider) {
            CGColorSpaceRelease(cs);
            return false;
        }

        // BGRA little-endian in memory = kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst
        CGBitmapInfo bitmapInfo = kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst;
        CGImageRef image = CGImageCreate(
            static_cast<size_t>(width), static_cast<size_t>(height),
            8, 32, stride, cs, bitmapInfo, provider, nullptr, false, kCGRenderingIntentDefault);

        CGDataProviderRelease(provider);
        CGColorSpaceRelease(cs);
        if (!image) return false;

        NSMutableData* jpegData = [NSMutableData data];
        CGImageDestinationRef dest = CGImageDestinationCreateWithData(
            (__bridge CFMutableDataRef)jpegData, CFSTR("public.jpeg"), 1, nullptr);
        if (!dest) {
            CGImageRelease(image);
            return false;
        }

        const double q = std::clamp(static_cast<double>(jpegQuality) / 100.0, 0.1, 1.0);
        NSDictionary* options = @{
            (__bridge NSString*)kCGImageDestinationLossyCompressionQuality : @(q)
        };
        CGImageDestinationAddImage(dest, image, (__bridge CFDictionaryRef)options);
        bool ok = CGImageDestinationFinalize(dest);

        CFRelease(dest);
        CGImageRelease(image);

        if (!ok || jpegData.length == 0) return false;
        outJpeg.resize(jpegData.length);
        std::memcpy(outJpeg.data(), jpegData.bytes, jpegData.length);
        return true;
    }
}

} // namespace platform
} // namespace hoverdict
