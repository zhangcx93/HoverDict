#include "ocr/macos/vision_ocr.h"
#include "common/log.h"
#include "common/utf8.h"

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <Vision/Vision.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

namespace hoverdict {

namespace {

CGImageRef createCgImageFromBgra(const CapturedImage& img) {
    if (!img.valid()) return nullptr;
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    if (!cs) return nullptr;
    CGDataProviderRef provider = CGDataProviderCreateWithData(
        nullptr, img.bgra.data(), img.bgra.size(), nullptr);
    if (!provider) {
        CGColorSpaceRelease(cs);
        return nullptr;
    }
    CGBitmapInfo info = kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst;
    CGImageRef cg = CGImageCreate(
        static_cast<size_t>(img.width), static_cast<size_t>(img.height),
        8, 32, static_cast<size_t>(img.width) * 4, cs, info, provider,
        nullptr, false, kCGRenderingIntentDefault);
    CGDataProviderRelease(provider);
    CGColorSpaceRelease(cs);
    return cg;
}

RectI visionNormBoxToScreenRect(CGRect norm, const CapturedImage& img) {
    // Vision bounding boxes are normalized [0,1] with bottom-left origin.
    int l = img.screenX + static_cast<int>(std::floor(norm.origin.x * img.width));
    int r = img.screenX + static_cast<int>(std::ceil((norm.origin.x + norm.size.width) * img.width));
    double topNorm = 1.0 - (norm.origin.y + norm.size.height);
    double botNorm = 1.0 - norm.origin.y;
    int t = img.screenY + static_cast<int>(std::floor(topNorm * img.height));
    int b = img.screenY + static_cast<int>(std::ceil(botNorm * img.height));
    return { l, t, std::max(l + 1, r), std::max(t + 1, b) };
}

NSArray<NSString*>* buildRecognitionLanguages(const OcrPickupOptions& opts) {
    NSMutableArray<NSString*>* langs = [NSMutableArray array];
    for (const auto& code : opts.sourceLanguages) {
        std::string low = toLowerAscii(trimAscii(code));
        if (low == "zh") { [langs addObject:@"zh-Hans"]; [langs addObject:@"zh-Hant"]; }
        else if (low == "en") [langs addObject:@"en-US"];
        else if (low == "ja") [langs addObject:@"ja-JP"];
        else if (low == "ko") [langs addObject:@"ko-KR"];
        else if (!low.empty()) [langs addObject:[NSString stringWithUTF8String:low.c_str()]];
    }
    if (langs.count == 0) [langs addObject:@"en-US"];
    return langs;
}

std::vector<OcrLineBox> runVisionLines(const CapturedImage& img, const OcrPickupOptions& opts) {
    std::vector<OcrLineBox> lines;
    if (!img.valid()) return lines;

    @autoreleasepool {
        CGImageRef cgImg = createCgImageFromBgra(img);
        if (!cgImg) return lines;

        VNRecognizeTextRequest* req = [[VNRecognizeTextRequest alloc] init];
        req.recognitionLevel = VNRequestTextRecognitionLevelAccurate;
        req.usesLanguageCorrection = YES;
        if (@available(macOS 13.0, *)) {
            req.automaticallyDetectsLanguage = YES;
        }
        req.recognitionLanguages = buildRecognitionLanguages(opts);

        VNImageRequestHandler* handler = [[VNImageRequestHandler alloc] initWithCGImage:cgImg options:@{}];
        NSError* err = nil;
        BOOL ok = [handler performRequests:@[req] error:&err];
        CGImageRelease(cgImg);
        if (!ok || !req.results) return lines;

        for (VNRecognizedTextObservation* obs in req.results) {
            VNRecognizedText* cand = [[obs topCandidates:1] firstObject];
            if (!cand || cand.string.length == 0) continue;

            OcrLineBox line;
            line.text = std::string([cand.string UTF8String]);
            line.screenRect = visionNormBoxToScreenRect(obs.boundingBox, img);

            // Split line into word-level bounding boxes via Vision's range-to-box API.
            NSString* ns = cand.string;
            NSUInteger len = ns.length;
            NSUInteger i = 0;
            while (i < len) {
                while (i < len && [[NSCharacterSet whitespaceAndNewlineCharacterSet] characterIsMember:[ns characterAtIndex:i]]) {
                    ++i;
                }
                if (i >= len) break;
                NSUInteger start = i;
                while (i < len && ![[NSCharacterSet whitespaceAndNewlineCharacterSet] characterIsMember:[ns characterAtIndex:i]]) {
                    ++i;
                }
                NSRange range = NSMakeRange(start, i - start);
                NSError* boxErr = nil;
                VNRectangleObservation* wordObs = [cand boundingBoxForRange:range error:&boxErr];
                OcrWordBox wb;
                wb.text = std::string([[ns substringWithRange:range] UTF8String]);
                wb.screenRect = wordObs ? visionNormBoxToScreenRect(wordObs.boundingBox, img) : line.screenRect;
                line.words.push_back(std::move(wb));
            }
            if (!line.words.empty()) lines.push_back(std::move(line));
        }
    }

    std::sort(lines.begin(), lines.end(), [](const OcrLineBox& a, const OcrLineBox& b) {
        if (std::abs(a.screenRect.top - b.screenRect.top) > 6) return a.screenRect.top < b.screenRect.top;
        return a.screenRect.left < b.screenRect.left;
    });
    return lines;
}

} // namespace

OcrHit VisionOcrEngine::recognizeAtCursor(const CapturedImage& img,
                                          const WordExistsFn& isKnownWord,
                                          const OcrPickupOptions& opts) {
    auto t0 = std::chrono::steady_clock::now();
    std::vector<OcrLineBox> lines = runVisionLines(img, opts);
    OcrHit hit = extractHoveredWordAndSentence(lines, img.cursorX, img.cursorY, img.dpi, isKnownWord, opts);
    hit.elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return hit;
}

std::string VisionOcrEngine::recognizeRegionText(const CapturedImage& img,
                                                 const OcrPickupOptions& opts) {
    std::vector<OcrLineBox> lines = runVisionLines(img, opts);
    std::string out;
    for (const auto& l : lines) {
        std::string t = trimAscii(l.text);
        if (t.empty()) continue;
        if (!out.empty()) out.push_back('\n');
        out += t;
    }
    return out;
}

} // namespace hoverdict
