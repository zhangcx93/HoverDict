#include "ocr/macos/vision_ocr.h"
#include "ocr/macos/ax_word_picker.h"
#include "ocr/ocr_internal.h"
#include "common/log.h"
#include "common/utf8.h"

#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>
#import <Vision/Vision.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <vector>

namespace hoverdict {

namespace {

inline uint8_t bgrLum(uint8_t b, uint8_t g, uint8_t r) {
    return static_cast<uint8_t>((static_cast<uint32_t>(r) * 77u +
                                 static_cast<uint32_t>(g) * 150u +
                                 static_cast<uint32_t>(b) * 29u) >> 8);
}

uint8_t medianOf(std::vector<uint8_t>& v) {
    if (v.empty()) return 128;
    size_t mid = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + static_cast<ptrdiff_t>(mid), v.end());
    return v[mid];
}

// Tightens an OCR or Accessibility word bounding box to the actual rendered glyph ink
// in the Retina BGRA capture buffer (<0.1ms). Eliminates Apple Vision / CoreText vertical
// line-height padding and trailing punctuation whitespace so the word highlight hugs the word crisply.
RectI tightenWordRectToInk(const CapturedImage& img, const RectI& wordRect, int cursorX, int cursorY) {
    if (!img.valid() || wordRect.empty()) return wordRect;
    const double pxScale = std::max(1.0, static_cast<double>(img.pixelScale));

    const int x0 = std::clamp(static_cast<int>(std::floor((wordRect.left - img.screenX) * pxScale)), 0, img.width - 1);
    const int y0 = std::clamp(static_cast<int>(std::floor((wordRect.top - img.screenY) * pxScale)), 0, img.height - 1);
    const int x1 = std::clamp(static_cast<int>(std::ceil((wordRect.right - img.screenX) * pxScale)), x0 + 1, img.width);
    const int y1 = std::clamp(static_cast<int>(std::ceil((wordRect.bottom - img.screenY) * pxScale)), y0 + 1, img.height);

    const int bw = x1 - x0;
    const int bh = y1 - y0;
    if (bw < 6 || bh < 8 || bw > 1400 || bh > 260) return wordRect;

    // Sample 1px perimeter ring just outside (or on edge of) the box to get local background color.
    const int rx0 = std::max(0, x0 - 1);
    const int ry0 = std::max(0, y0 - 1);
    const int rx1 = std::min(img.width - 1, x1);
    const int ry1 = std::min(img.height - 1, y1);

    std::vector<uint8_t> bgRs, bgGs, bgBs, bgLums;
    bgRs.reserve(96); bgGs.reserve(96); bgBs.reserve(96); bgLums.reserve(96);
    auto sampleBg = [&](int px, int py) {
        const size_t idx = (static_cast<size_t>(py) * img.width + px) * 4;
        uint8_t b = img.bgra[idx + 0], g = img.bgra[idx + 1], r = img.bgra[idx + 2];
        bgBs.push_back(b); bgGs.push_back(g); bgRs.push_back(r);
        bgLums.push_back(bgrLum(b, g, r));
    };
    const int sx = std::max(1, (rx1 - rx0) / 24);
    const int sy = std::max(1, (ry1 - ry0) / 10);
    for (int x = rx0; x <= rx1; x += sx) { sampleBg(x, ry0); sampleBg(x, ry1); }
    for (int y = ry0 + sy; y < ry1; y += sy) { sampleBg(rx0, y); sampleBg(rx1, y); }
    if (bgLums.empty()) return wordRect;

    const int bgR = medianOf(bgRs);
    const int bgG = medianOf(bgGs);
    const int bgB = medianOf(bgBs);
    const int bgL = medianOf(bgLums);

    // Reject noisy photographic/textured backgrounds where border variance is high.
    int borderVarAcc = 0;
    for (uint8_t l : bgLums) borderVarAcc += std::abs(static_cast<int>(l) - bgL);
    if (borderVarAcc / static_cast<int>(bgLums.size()) > 24) return wordRect;

    auto isInk = [&](int px, int py) -> bool {
        const size_t idx = (static_cast<size_t>(py) * img.width + px) * 4;
        int b = img.bgra[idx + 0], g = img.bgra[idx + 1], r = img.bgra[idx + 2];
        int l = bgrLum(static_cast<uint8_t>(b), static_cast<uint8_t>(g), static_cast<uint8_t>(r));
        int maxCh = std::max({ std::abs(r - bgR), std::abs(g - bgG), std::abs(b - bgB) });
        return std::abs(l - bgL) >= 24 || maxCh >= 32;
    };

    std::vector<int> rowCounts(static_cast<size_t>(bh), 0);
    std::vector<int> colCounts(static_cast<size_t>(bw), 0);
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            if (isInk(x, y)) {
                ++rowCounts[static_cast<size_t>(y - y0)];
                ++colCounts[static_cast<size_t>(x - x0)];
            }
        }
    }

    const int minRowInk = (bw >= 12) ? 2 : 1;
    const int minColInk = (bh >= 12) ? 2 : 1;
    int topPx = -1, botPx = -1, leftPx = -1, rightPx = -1;
    for (int r = 0; r < bh; ++r) {
        if (rowCounts[static_cast<size_t>(r)] >= minRowInk) {
            if (topPx < 0) topPx = y0 + r;
            botPx = y0 + r + 1;
        }
    }
    for (int c = 0; c < bw; ++c) {
        if (colCounts[static_cast<size_t>(c)] >= minColInk) {
            if (leftPx < 0) leftPx = x0 + c;
            rightPx = x0 + c + 1;
        }
    }
    if (topPx < 0 || leftPx < 0) return wordRect;

    const int inkW = rightPx - leftPx;
    const int inkH = botPx - topPx;
    // Guardrails: never over-shrink to a tiny noise speck or reject partial thin glyphs
    if (inkW < std::max(4, bw / 4) || inkH < std::max(6, bh / 4)) return wordRect;

    // Convert tight ink pixels back to screen points with 1pt breathing margin, clamped to original wordRect.
    int newL = std::max(wordRect.left,   img.screenX + static_cast<int>(std::floor(leftPx  / pxScale)) - 1);
    int newT = std::max(wordRect.top,    img.screenY + static_cast<int>(std::floor(topPx   / pxScale)) - 1);
    int newR = std::min(wordRect.right,  img.screenX + static_cast<int>(std::ceil(rightPx  / pxScale)) + 1);
    int newB = std::min(wordRect.bottom, img.screenY + static_cast<int>(std::ceil(botPx    / pxScale)) + 1);
    if (newR <= newL + 3 || newB <= newT + 5) return wordRect;

    RectI tightened{ newL, newT, newR, newB };
    if (!tightened.contains(cursorX, cursorY, 10, 8)) return wordRect;
    return tightened;
}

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
    // Convert directly into global screen points using img.pixelScale (2.0 on Retina -> width/2 points).
    const double pxScale = std::max(1.0, static_cast<double>(img.pixelScale));
    const double roiW = static_cast<double>(img.width) / pxScale;
    const double roiH = static_cast<double>(img.height) / pxScale;
    int l = img.screenX + static_cast<int>(std::floor(norm.origin.x * roiW));
    int r = img.screenX + static_cast<int>(std::ceil((norm.origin.x + norm.size.width) * roiW));
    double topNorm = 1.0 - (norm.origin.y + norm.size.height);
    double botNorm = 1.0 - norm.origin.y;
    int t = img.screenY + static_cast<int>(std::floor(topNorm * roiH));
    int b = img.screenY + static_cast<int>(std::ceil(botNorm * roiH));
    return { l, t, std::max(l + 1, r), std::max(t + 1, b) };
}

bool isCjkOrKanaUnit(unichar u) {
    return (u >= 0x3400 && u <= 0x9FFF) ||
           (u >= 0xF900 && u <= 0xFAFF) ||
           (u >= 0x3040 && u <= 0x30FF);
}

// Trims leading/trailing outer punctuation wrappers from an NSRange before asking Vision
// for its tight boundingBoxForRange:, so punctuation like "working." or "(system)" never
// inflates the picked word's screen box.
NSRange trimOuterPunctRange(NSString* ns, NSRange range) {
    NSUInteger s = range.location;
    NSUInteger e = NSMaxRange(range);
    while (s < e && ocr_detail::isOuterWrapperCodepoint([ns characterAtIndex:s])) ++s;
    while (e > s && ocr_detail::isOuterWrapperCodepoint([ns characterAtIndex:e - 1])) --e;
    if (s < e) return NSMakeRange(s, e - s);
    return range;
}

NSArray<NSString*>* buildRecognitionLanguages(const OcrPickupOptions& opts) {
    NSMutableArray<NSString*>* langs = [NSMutableArray array];
    auto addUnique = [&](NSString* tag) {
        if (tag && ![langs containsObject:tag]) [langs addObject:tag];
    };
    for (const auto& code : opts.sourceLanguages) {
        std::string low = toLowerAscii(trimAscii(code));
        if (low == "zh") { addUnique(@"zh-Hans"); addUnique(@"zh-Hant"); }
        else if (low == "en") addUnique(@"en-US");
        else if (low == "ja") addUnique(@"ja-JP");
        else if (low == "ko") addUnique(@"ko-KR");
        else if (low == "fr") addUnique(@"fr-FR");
        else if (low == "de") addUnique(@"de-DE");
        else if (low == "es") addUnique(@"es-ES");
        else if (low == "it") addUnique(@"it-IT");
        else if (low == "pt") addUnique(@"pt-BR");
        else if (low == "ru") addUnique(@"ru-RU");
        else if (low == "tr") addUnique(@"tr-TR");
        else if (low == "ar") addUnique(@"ar-SA");
        else if (!low.empty()) {
            NSString* s = [NSString stringWithUTF8String:low.c_str()];
            if (s) addUnique(s);
        }
    }
    if (langs.count == 0) addUnique(@"en-US");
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
        req.minimumTextHeight = 0.014f;
        NSArray<NSString*>* langs = buildRecognitionLanguages(opts);
        req.recognitionLanguages = langs;
        if (@available(macOS 13.0, *)) {
            // Only enable full automatic language detection when user prioritized 3+ languages
            // or left sourceLanguages empty; keeps 1-2 language setups faster and avoids foreign hallucinations.
            req.automaticallyDetectsLanguage = (opts.sourceLanguages.empty() || opts.sourceLanguages.size() >= 3);
        }

        VNImageRequestHandler* handler = [[VNImageRequestHandler alloc] initWithCGImage:cgImg options:@{}];
        NSError* err = nil;
        BOOL ok = [handler performRequests:@[req] error:&err];
        CGImageRelease(cgImg);
        if (!ok || !req.results) return lines;

        NSCharacterSet* ws = [NSCharacterSet whitespaceAndNewlineCharacterSet];
        for (VNRecognizedTextObservation* obs in req.results) {
            VNRecognizedText* cand = [[obs topCandidates:1] firstObject];
            if (!cand || cand.string.length == 0) continue;

            OcrLineBox line;
            const char* lineUtf8 = [cand.string UTF8String];
            if (!lineUtf8) continue;
            line.text = std::string(lineUtf8);
            line.screenRect = visionNormBoxToScreenRect(obs.boundingBox, img);

            // Split line into word-level boxes (and per-character boxes for CJK/Kana runs so
            // sentence_extractor can perform exact compound grouping & tight word highlight boxes).
            NSString* ns = cand.string;
            NSUInteger len = ns.length;
            NSUInteger i = 0;
            while (i < len) {
                while (i < len && [ws characterIsMember:[ns characterAtIndex:i]]) ++i;
                if (i >= len) break;

                NSUInteger start = i;
                unichar firstCh = [ns characterAtIndex:i];
                if (isCjkOrKanaUnit(firstCh)) {
                    NSRange range = [ns rangeOfComposedCharacterSequenceAtIndex:i];
                    i = NSMaxRange(range);
                    NSError* boxErr = nil;
                    VNRectangleObservation* charObs = [cand boundingBoxForRange:range error:&boxErr];
                    NSString* sub = [ns substringWithRange:range];
                    const char* u8 = sub ? [sub UTF8String] : nullptr;
                    if (u8 && u8[0] != '\0') {
                        OcrWordBox wb;
                        wb.text = std::string(u8);
                        wb.screenRect = charObs ? visionNormBoxToScreenRect(charObs.boundingBox, img) : line.screenRect;
                        line.words.push_back(std::move(wb));
                    }
                } else {
                    while (i < len) {
                        unichar ch = [ns characterAtIndex:i];
                        if ([ws characterIsMember:ch] || isCjkOrKanaUnit(ch)) break;
                        ++i;
                    }
                    NSRange rawRange = NSMakeRange(start, i - start);
                    NSRange tightRange = trimOuterPunctRange(ns, rawRange);
                    NSError* boxErr = nil;
                    VNRectangleObservation* wordObs = [cand boundingBoxForRange:tightRange error:&boxErr];
                    if (!wordObs && !NSEqualRanges(tightRange, rawRange)) {
                        wordObs = [cand boundingBoxForRange:rawRange error:&boxErr];
                    }
                    NSString* sub = [ns substringWithRange:rawRange];
                    const char* u8 = sub ? [sub UTF8String] : nullptr;
                    if (u8 && u8[0] != '\0') {
                        OcrWordBox wb;
                        wb.text = std::string(u8);
                        wb.screenRect = wordObs ? visionNormBoxToScreenRect(wordObs.boundingBox, img) : line.screenRect;
                        line.words.push_back(std::move(wb));
                    }
                }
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

std::atomic<bool> gVisionWarmupStarted{ false };

} // namespace

void VisionOcrEngine::warmupAsync(const std::vector<std::string>& sourceLanguages) {
    if (gVisionWarmupStarted.exchange(true, std::memory_order_acq_rel)) return;
    OcrPickupOptions opts;
    opts.sourceLanguages = sourceLanguages;

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        @autoreleasepool {
            auto t0 = std::chrono::steady_clock::now();
            const size_t w = 240, h = 64;
            CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
            if (!cs) return;
            CGContextRef ctx = CGBitmapContextCreate(
                nullptr, w, h, 8, w * 4, cs,
                kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
            CGColorSpaceRelease(cs);
            if (!ctx) return;

            CGContextSetRGBFillColor(ctx, 1.0, 1.0, 1.0, 1.0);
            CGContextFillRect(ctx, CGRectMake(0, 0, w, h));

            CTFontRef font = CTFontCreateWithName(CFSTR("Helvetica"), 20.0, nullptr);
            CFStringRef keys[] = { kCTFontAttributeName };
            CFTypeRef vals[] = { font };
            CFDictionaryRef attrs = CFDictionaryCreate(
                kCFAllocatorDefault, reinterpret_cast<const void**>(keys),
                reinterpret_cast<const void**>(vals), 1,
                &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            CFAttributedStringRef attrStr = CFAttributedStringCreate(kCFAllocatorDefault, CFSTR("HoverDict"), attrs);
            CTLineRef line = CTLineCreateWithAttributedString(attrStr);
            CGContextSetRGBFillColor(ctx, 0.0, 0.0, 0.0, 1.0);
            CGContextSetTextPosition(ctx, 16.0, 22.0);
            CTLineDraw(line, ctx);
            CFRelease(line);
            CFRelease(attrStr);
            CFRelease(attrs);
            CFRelease(font);

            CGImageRef img = CGBitmapContextCreateImage(ctx);
            CGContextRelease(ctx);
            if (!img) return;

            VNRecognizeTextRequest* req = [[VNRecognizeTextRequest alloc] init];
            req.recognitionLevel = VNRequestTextRecognitionLevelAccurate;
            req.usesLanguageCorrection = YES;
            req.recognitionLanguages = buildRecognitionLanguages(opts);
            VNImageRequestHandler* handler = [[VNImageRequestHandler alloc] initWithCGImage:img options:@{}];
            NSError* err = nil;
            [handler performRequests:@[req] error:&err];
            CGImageRelease(img);

            double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            logInfo("Apple Vision OCR warmed up in " + std::to_string(static_cast<int>(std::lround(ms))) + "ms");
        }
    });
}

OcrHit VisionOcrEngine::recognizeAtCursor(const CapturedImage& img,
                                          const WordExistsFn& isKnownWord,
                                          const OcrPickupOptions& opts) {
    auto t0 = std::chrono::steady_clock::now();

    // Tier-0: Native macOS Accessibility fast-path (<5ms, exact text & bounds in Safari/Chrome/Notes/HoverDict).
    OcrHit axHit = tryAxWordPickupAtPoint(img.cursorX, img.cursorY, isKnownWord, opts);
    if (axHit.found) {
        if (img.valid()) {
            axHit.wordRect = tightenWordRectToInk(img, axHit.wordRect, img.cursorX, img.cursorY);
        }
        axHit.elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        return axHit;
    }

    if (opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire)) return OcrHit{};

    // Tier-1: Pre-warmed Apple Vision OCR + Retina pixel ink-tightening.
    std::vector<OcrLineBox> lines = runVisionLines(img, opts);
    OcrHit hit = extractHoveredWordAndSentence(lines, img.cursorX, img.cursorY, img.dpi, isKnownWord, opts);
    if (hit.found && img.valid()) {
        hit.wordRect = tightenWordRectToInk(img, hit.wordRect, img.cursorX, img.cursorY);
    }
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
