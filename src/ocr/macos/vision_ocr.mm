#include "ocr/macos/vision_ocr.h"
#include "ocr/macos/ax_word_picker.h"
#include "ocr/ocr_game_preprocess.h"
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
#include <cstring>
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

CGImageRef createCgImageFromBgraRect(const CapturedImage& img,
                                     int colStart, int rowStart,
                                     int colCount, int rowCount) {
    if (!img.valid() || colStart < 0 || rowStart < 0 || colCount <= 0 || rowCount <= 0 ||
        colStart + colCount > img.width || rowStart + rowCount > img.height) {
        return nullptr;
    }
    static CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    if (!cs) return nullptr;
    const size_t srcStride = static_cast<size_t>(img.width) * 4;
    CGBitmapInfo info = static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
                        static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipFirst);

    if (colStart == 0 && colCount == img.width) {
        const uint8_t* base = img.bgra.data() + static_cast<size_t>(rowStart) * srcStride;
        const size_t byteLen = static_cast<size_t>(rowCount) * srcStride;
        CGDataProviderRef provider = CGDataProviderCreateWithData(nullptr, base, byteLen, nullptr);
        if (!provider) return nullptr;
        CGImageRef cg = CGImageCreate(
            static_cast<size_t>(colCount), static_cast<size_t>(rowCount),
            8, 32, srcStride, cs, info, provider,
            nullptr, false, kCGRenderingIntentDefault);
        CGDataProviderRelease(provider);
        return cg;
    }

    // Pack 2D sub-rects contiguously (dstStride == colCount * 4, ~0.01ms for 540x120px) so
    // VNImageRequestHandler's CVPixelBuffer conversion never sees oversized row strides.
    const size_t dstStride = static_cast<size_t>(colCount) * 4;
    const size_t totalBytes = dstStride * static_cast<size_t>(rowCount);
    CFMutableDataRef packed = CFDataCreateMutable(kCFAllocatorDefault, static_cast<CFIndex>(totalBytes));
    if (!packed) return nullptr;
    CFDataSetLength(packed, static_cast<CFIndex>(totalBytes));
    uint8_t* dst = CFDataGetMutableBytePtr(packed);
    if (!dst) {
        CFRelease(packed);
        return nullptr;
    }
    for (int r = 0; r < rowCount; ++r) {
        const uint8_t* srcRow = img.bgra.data() + static_cast<size_t>(rowStart + r) * srcStride +
                                static_cast<size_t>(colStart) * 4;
        std::memcpy(dst + static_cast<size_t>(r) * dstStride, srcRow, dstStride);
    }
    CGDataProviderRef provider = CGDataProviderCreateWithCFData(packed);
    CFRelease(packed);
    if (!provider) return nullptr;
    CGImageRef cg = CGImageCreate(
        static_cast<size_t>(colCount), static_cast<size_t>(rowCount),
        8, 32, dstStride, cs, info, provider,
        nullptr, false, kCGRenderingIntentDefault);
    CGDataProviderRelease(provider);
    return cg;
}

// Fast (<0.02ms) check for any plausible glyph contrast within ±34x16pt of the cursor so
// modifier taps or hovers over blank margins / solid UI chrome skip expensive Vision passes.
bool hasPlausibleGlyphContrastNearCursor(const CapturedImage& img) {
    if (!img.valid()) return false;
    const double pxScale = std::max(1.0, static_cast<double>(img.pixelScale));
    const int cx = static_cast<int>(std::lround((img.cursorX - img.screenX) * pxScale));
    const int cy = static_cast<int>(std::lround((img.cursorY - img.screenY) * pxScale));
    const int rx = std::max(16, static_cast<int>(std::lround(34.0 * pxScale)));
    const int ry = std::max(10, static_cast<int>(std::lround(16.0 * pxScale)));
    const int x0 = std::clamp(cx - rx, 0, img.width - 1);
    const int x1 = std::clamp(cx + rx, x0 + 1, img.width);
    const int y0 = std::clamp(cy - ry, 0, img.height - 1);
    const int y1 = std::clamp(cy + ry, y0 + 1, img.height);
    if (x1 - x0 < 6 || y1 - y0 < 4) return false;

    int minL = 255, maxL = 0;
    int edgeSteps = 0;
    const int stepX = std::max(1, static_cast<int>(std::lround(pxScale)));
    for (int y = y0; y < y1; y += stepX) {
        const uint8_t* row = img.bgra.data() + static_cast<size_t>(y) * img.width * 4;
        int prevB = row[x0 * 4 + 0], prevG = row[x0 * 4 + 1], prevR = row[x0 * 4 + 2];
        int prevL = bgrLum(static_cast<uint8_t>(prevB), static_cast<uint8_t>(prevG), static_cast<uint8_t>(prevR));
        minL = std::min(minL, prevL);
        maxL = std::max(maxL, prevL);
        for (int x = x0 + stepX; x < x1; x += stepX) {
            const int b = row[x * 4 + 0], g = row[x * 4 + 1], r = row[x * 4 + 2];
            const int l = bgrLum(static_cast<uint8_t>(b), static_cast<uint8_t>(g), static_cast<uint8_t>(r));
            minL = std::min(minL, l);
            maxL = std::max(maxL, l);
            const int chDiff = std::max({ std::abs(r - prevR), std::abs(g - prevG), std::abs(b - prevB) });
            if (std::abs(l - prevL) >= 12 || chDiff >= 18) {
                if (++edgeSteps >= 4 && (maxL - minL >= 12 || chDiff >= 18)) {
                    return true;
                }
            }
            prevB = b; prevG = g; prevR = r; prevL = l;
        }
    }
    return (maxL - minL) >= 14 && edgeSteps >= 3;
}

RectI visionNormBoxToScreenRect(CGRect norm, int originScreenX, int originScreenY, double roiW, double roiH) {
    // Vision bounding boxes are normalized [0,1] with bottom-left origin.
    int l = originScreenX + static_cast<int>(std::floor(norm.origin.x * roiW));
    int r = originScreenX + static_cast<int>(std::ceil((norm.origin.x + norm.size.width) * roiW));
    double topNorm = 1.0 - (norm.origin.y + norm.size.height);
    double botNorm = 1.0 - norm.origin.y;
    int t = originScreenY + static_cast<int>(std::floor(topNorm * roiH));
    int b = originScreenY + static_cast<int>(std::ceil(botNorm * roiH));
    return { l, t, std::max(l + 1, r), std::max(t + 1, b) };
}

bool isFastOcrLatinCode(const std::string& rawCode) {
    const std::string low = toLowerAscii(trimAscii(rawCode));
    return low == "en" || low == "fr" || low == "de" || low == "es" || low == "it" || low == "pt" ||
           low.rfind("en-", 0) == 0 || low.rfind("fr-", 0) == 0 || low.rfind("de-", 0) == 0 ||
           low.rfind("es-", 0) == 0 || low.rfind("it-", 0) == 0 || low.rfind("pt-", 0) == 0;
}

bool areLanguagesFastOcrSupported(const std::vector<std::string>& sourceLanguages) {
    // Apple Vision's VNRequestTextRecognitionLevelFast natively supports these 6 Latin languages
    // (~25ms on Intel Macs / ~15ms on Apple Silicon vs multi-hundred-ms for Accurate on Intel).
    if (sourceLanguages.empty()) return true;
    for (const auto& code : sourceLanguages) {
        if (trimAscii(code).empty()) continue;
        if (!isFastOcrLatinCode(code)) return false;
    }
    return true;
}

std::vector<std::string> extractFastOcrLatinSubset(const std::vector<std::string>& sourceLanguages) {
    std::vector<std::string> out;
    for (const auto& code : sourceLanguages) {
        if (isFastOcrLatinCode(code)) out.push_back(code);
    }
    return out;
}

bool isCjkOrKanaUnit(unichar u) {
    return (u >= 0x3005 && u <= 0x3007) || u == 0x303B ||
           (u >= 0x3400 && u <= 0x9FFF) ||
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

bool isNonLatinVisionCode(const std::string& low) {
    return low == "zh" || low == "ja" || low == "ko" || low == "ru" || low == "ar" ||
           low == "th" || low == "uk" ||
           low.rfind("zh-", 0) == 0 || low.rfind("ja-", 0) == 0 || low.rfind("ko-", 0) == 0 ||
           low.rfind("ru-", 0) == 0 || low.rfind("ar-", 0) == 0 || low.rfind("th-", 0) == 0 ||
           low.rfind("uk-", 0) == 0;
}

NSArray<NSString*>* buildRecognitionLanguages(const OcrPickupOptions& opts, int* outNonLatinFamilies = nullptr) {
    NSMutableArray<NSString*>* nonLatin = [NSMutableArray array];
    NSMutableArray<NSString*>* latin = [NSMutableArray array];
    int nonLatinFamilies = 0;
    auto addUnique = [](NSMutableArray<NSString*>* dst, NSString* tag) {
        if (tag && ![dst containsObject:tag]) [dst addObject:tag];
    };
    for (const auto& code : opts.sourceLanguages) {
        std::string low = toLowerAscii(trimAscii(code));
        if (low.empty()) continue;
        const bool nonLat = isNonLatinVisionCode(low);
        NSMutableArray<NSString*>* bucket = nonLat ? nonLatin : latin;
        const NSUInteger before = bucket.count;
        if (low == "zh") { addUnique(bucket, @"zh-Hans"); addUnique(bucket, @"zh-Hant"); }
        else if (low == "en") addUnique(bucket, @"en-US");
        else if (low == "ja") addUnique(bucket, @"ja-JP");
        else if (low == "ko") addUnique(bucket, @"ko-KR");
        else if (low == "fr") addUnique(bucket, @"fr-FR");
        else if (low == "de") addUnique(bucket, @"de-DE");
        else if (low == "es") addUnique(bucket, @"es-ES");
        else if (low == "it") addUnique(bucket, @"it-IT");
        else if (low == "pt") addUnique(bucket, @"pt-BR");
        else if (low == "ru") addUnique(bucket, @"ru-RU");
        else if (low == "tr") addUnique(bucket, @"tr-TR");
        else if (low == "ar") addUnique(bucket, @"ar-SA");
        else {
            NSString* s = [NSString stringWithUTF8String:low.c_str()];
            if (s) addUnique(bucket, s);
        }
        if (nonLat && bucket.count > before) ++nonLatinFamilies;
    }
    if (outNonLatinFamilies) *outNonLatinFamilies = nonLatinFamilies;
    // Place non-Latin recognizers BEFORE Latin: Apple Vision's Accurate non-Latin models
    // (zh/ja/ko/ru/ar) natively recognize mixed non-Latin + English, whereas placing "en-US"
    // first with automaticallyDetectsLanguage=NO loads a Latin-only model blind to CJK!
    NSMutableArray<NSString*>* langs = [NSMutableArray arrayWithCapacity:(nonLatin.count + latin.count + 1)];
    [langs addObjectsFromArray:nonLatin];
    for (NSString* tag in latin) {
        if (![langs containsObject:tag]) [langs addObject:tag];
    }
    if (langs.count == 0) [langs addObject:@"en-US"];
    return langs;
}

std::vector<OcrLineBox> runVisionLines(const CapturedImage& img,
                                       const OcrPickupOptions& opts,
                                       bool useFastLevel,
                                       int bandHalfHeightPt,
                                       bool extractWordBoxes = true,
                                       int bandHalfWidthPt = 0) {
    std::vector<OcrLineBox> lines;
    if (!img.valid()) return lines;
    if (opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire)) return lines;

    const double pxScale = std::max(1.0, static_cast<double>(img.pixelScale));
    const int pxStep = std::max(1, static_cast<int>(std::lround(pxScale)));
    int colStart = 0;
    int colCount = img.width;
    int bandScreenX = img.screenX;
    int rowStart = 0;
    int rowCount = img.height;
    int bandScreenY = img.screenY;

    if (bandHalfWidthPt > 0) {
        const int cursorRelX = static_cast<int>(std::lround((img.cursorX - img.screenX) * pxScale));
        const int halfWpx = static_cast<int>(std::lround(bandHalfWidthPt * pxScale));
        const int desiredW = std::min(img.width, std::max(96, halfWpx * 2));
        colStart = std::clamp(cursorRelX - desiredW / 2, 0, std::max(0, img.width - desiredW));
        if (pxStep > 1) colStart -= (colStart % pxStep);
        colCount = std::min(desiredW, img.width - colStart);
        bandScreenX = img.screenX + static_cast<int>(std::lround(static_cast<double>(colStart) / pxScale));
    }

    if (bandHalfHeightPt > 0) {
        const int cursorRelY = static_cast<int>(std::lround((img.cursorY - img.screenY) * pxScale));
        const int halfPx = static_cast<int>(std::lround(bandHalfHeightPt * pxScale));
        const int desiredH = std::min(img.height, std::max(48, halfPx * 2));
        rowStart = std::clamp(cursorRelY - desiredH / 2, 0, std::max(0, img.height - desiredH));
        if (pxStep > 1) rowStart -= (rowStart % pxStep);
        rowCount = std::min(desiredH, img.height - rowStart);
        bandScreenY = img.screenY + static_cast<int>(std::lround(static_cast<double>(rowStart) / pxScale));
    }
    const double roiW = static_cast<double>(colCount) / pxScale;
    const double roiH = static_cast<double>(rowCount) / pxScale;

    @autoreleasepool {
        CGImageRef cgImg = createCgImageFromBgraRect(img, colStart, rowStart, colCount, rowCount);
        if (!cgImg) return lines;

        VNRecognizeTextRequest* req = [[VNRecognizeTextRequest alloc] init];
        req.recognitionLevel = useFastLevel
            ? VNRequestTextRecognitionLevelFast
            : VNRequestTextRecognitionLevelAccurate;
        req.usesLanguageCorrection = YES;
        // Scale minimumTextHeight relative to the cropped band height so small 9-10pt UI text stays detectable.
        req.minimumTextHeight = std::clamp(static_cast<float>(7.0 / std::max(60.0, roiH)), 0.012f, 0.05f);
        int nonLatinFamilies = 0;
        NSArray<NSString*>* langs = buildRecognitionLanguages(opts, &nonLatinFamilies);
        req.recognitionLanguages = langs;
        if (@available(macOS 13.0, *)) {
            req.automaticallyDetectsLanguage = !useFastLevel &&
                                               (opts.sourceLanguages.empty() ||
                                                nonLatinFamilies >= 2 ||
                                                opts.sourceLanguages.size() >= 3);
        }

        // Cancel in-flight Vision requests immediately if the user moves/re-triggers so a slow OCR
        // never blocks subsequent hovers on the lookup worker thread.
        dispatch_source_t cancelWatcher = nullptr;
        if (opts.cancelFlag) {
            const std::atomic<bool>* cFlag = opts.cancelFlag;
            __weak VNRecognizeTextRequest* weakReq = req;
            cancelWatcher = dispatch_source_create(
                DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
            dispatch_source_set_timer(cancelWatcher,
                                      dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_MSEC),
                                      20 * NSEC_PER_MSEC,
                                      5 * NSEC_PER_MSEC);
            dispatch_source_set_event_handler(cancelWatcher, ^{
                if (cFlag->load(std::memory_order_acquire)) {
                    VNRecognizeTextRequest* strongReq = weakReq;
                    if (strongReq) [strongReq cancel];
                }
            });
            dispatch_resume(cancelWatcher);
        }

        VNImageRequestHandler* handler = [[VNImageRequestHandler alloc] initWithCGImage:cgImg options:@{}];
        NSError* err = nil;
        BOOL ok = [handler performRequests:@[req] error:&err];
        if (cancelWatcher) {
            dispatch_source_cancel(cancelWatcher);
            cancelWatcher = nullptr;
        }
        CGImageRelease(cgImg);
        if (!ok || !req.results || (opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire))) {
            return lines;
        }

        NSCharacterSet* ws = [NSCharacterSet whitespaceAndNewlineCharacterSet];
        for (VNRecognizedTextObservation* obs in req.results) {
            VNRecognizedText* cand = [[obs topCandidates:1] firstObject];
            if (!cand || cand.string.length == 0) continue;

            OcrLineBox line;
            const char* lineUtf8 = [cand.string UTF8String];
            if (!lineUtf8) continue;
            line.text = std::string(lineUtf8);
            line.screenRect = visionNormBoxToScreenRect(obs.boundingBox, bandScreenX, bandScreenY, roiW, roiH);

            if (!extractWordBoxes) {
                if (!trimAscii(line.text).empty()) lines.push_back(std::move(line));
                continue;
            }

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
                        wb.screenRect = charObs
                            ? visionNormBoxToScreenRect(charObs.boundingBox, bandScreenX, bandScreenY, roiW, roiH)
                            : line.screenRect;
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
                        wb.screenRect = wordObs
                            ? visionNormBoxToScreenRect(wordObs.boundingBox, bandScreenX, bandScreenY, roiW, roiH)
                            : line.screenRect;
                        line.words.push_back(std::move(wb));
                    }
                }
            }
            if (!line.words.empty()) lines.push_back(std::move(line));
        }
    }

    ocr_detail::sortOcrLinesByReadingOrder(lines);
    return lines;
}

std::atomic<bool> gFastVisionWarmed{ false };
std::atomic<bool> gAccurateVisionWarmed{ false };

} // namespace

struct VisionOcrEngine::PendingAxPickup {
    int cursorX = 0;
    int cursorY = 0;
    std::shared_ptr<std::atomic<bool>> localCancel = std::make_shared<std::atomic<bool>>(false);
    dispatch_semaphore_t doneSem = nullptr;
    OcrHit result;
};

VisionOcrEngine::~VisionOcrEngine() {
    std::shared_ptr<PendingAxPickup> job;
    {
        std::lock_guard<std::mutex> lk(pendingMu_);
        job = std::move(pendingAx_);
    }
    if (job) {
        job->localCancel->store(true, std::memory_order_release);
        if (job->doneSem) {
            dispatch_semaphore_wait(job->doneSem, dispatch_time(DISPATCH_TIME_NOW, 200LL * NSEC_PER_MSEC));
        }
    }
}

void VisionOcrEngine::beginDirectPickupAtCursor(int cursorX,
                                                int cursorY,
                                                const WordExistsFn& isKnownWord,
                                                const OcrPickupOptions& opts) {
    if (!AXIsProcessTrusted() || (opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire))) {
        std::lock_guard<std::mutex> lk(pendingMu_);
        if (pendingAx_) pendingAx_->localCancel->store(true, std::memory_order_release);
        pendingAx_.reset();
        return;
    }

    auto job = std::make_shared<PendingAxPickup>();
    job->cursorX = cursorX;
    job->cursorY = cursorY;
    job->doneSem = dispatch_semaphore_create(0);
    {
        std::lock_guard<std::mutex> lk(pendingMu_);
        if (pendingAx_) pendingAx_->localCancel->store(true, std::memory_order_release);
        pendingAx_ = job;
    }

    WordExistsFn wordFn = isKnownWord;
    std::vector<std::string> langs = opts.sourceLanguages;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
        @autoreleasepool {
            OcrPickupOptions localOpts;
            localOpts.sourceLanguages = langs;
            localOpts.cancelFlag = job->localCancel.get();
            job->result = tryAxWordPickupAtPoint(cursorX, cursorY, wordFn, localOpts);
            dispatch_semaphore_signal(job->doneSem);
        }
    });
}

void VisionOcrEngine::warmupAsync(const std::vector<std::string>& sourceLanguages) {
    const bool useFast = areLanguagesFastOcrSupported(sourceLanguages);
    auto& flag = useFast ? gFastVisionWarmed : gAccurateVisionWarmed;
    if (flag.exchange(true, std::memory_order_acq_rel)) return;
    OcrPickupOptions opts;
    opts.sourceLanguages = sourceLanguages;

    // Never run Vision warmup on QOS_CLASS_BACKGROUND (PRIO_DARWIN_BG), because Vision holds an
    // internal non-QoS-propagating mutex during graph compilation that would priority-invert real hovers.
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        @autoreleasepool {
            auto t0 = std::chrono::steady_clock::now();
            const size_t w = 200, h = 56;
            CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
            if (!cs) return;
            CGContextRef ctx = CGBitmapContextCreate(
                nullptr, w, h, 8, w * 4, cs,
                static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
                static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst));
            CGColorSpaceRelease(cs);
            if (!ctx) return;
            CGContextSetRGBFillColor(ctx, 1.0, 1.0, 1.0, 1.0);
            CGContextFillRect(ctx, CGRectMake(0, 0, w, h));
            CTFontRef font = CTFontCreateWithName(CFSTR("Helvetica"), 18.0, nullptr);
            CFStringRef keys[] = { kCTFontAttributeName };
            CFTypeRef vals[] = { font };
            CFDictionaryRef attrs = CFDictionaryCreate(
                kCFAllocatorDefault, reinterpret_cast<const void**>(keys),
                reinterpret_cast<const void**>(vals), 1,
                &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            CFAttributedStringRef attrStr = CFAttributedStringCreate(kCFAllocatorDefault, CFSTR("HoverDict"), attrs);
            CTLineRef line = CTLineCreateWithAttributedString(attrStr);
            CGContextSetRGBFillColor(ctx, 0.0, 0.0, 0.0, 1.0);
            CGContextSetTextPosition(ctx, 12.0, 18.0);
            CTLineDraw(line, ctx);
            CFRelease(line);
            CFRelease(attrStr);
            CFRelease(attrs);
            CFRelease(font);
            CGImageRef img = CGBitmapContextCreateImage(ctx);
            CGContextRelease(ctx);
            if (!img) return;

            VNRecognizeTextRequest* req = [[VNRecognizeTextRequest alloc] init];
            req.recognitionLevel = useFast
                ? VNRequestTextRecognitionLevelFast
                : VNRequestTextRecognitionLevelAccurate;
            req.usesLanguageCorrection = YES;
            req.recognitionLanguages = buildRecognitionLanguages(opts);
            VNImageRequestHandler* handler = [[VNImageRequestHandler alloc] initWithCGImage:img options:@{}];
            NSError* err = nil;
            [handler performRequests:@[req] error:&err];
            CGImageRelease(img);

            double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            logInfo(std::string("Apple Vision OCR (") + (useFast ? "fast" : "accurate") +
                    ") warmed up in " + std::to_string(static_cast<int>(std::lround(ms))) + "ms");
        }
    });
}

OcrHit VisionOcrEngine::recognizeAtCursor(const CapturedImage& img,
                                          const WordExistsFn& isKnownWord,
                                          const OcrPickupOptions& opts) {
    auto t0 = std::chrono::steady_clock::now();

    // Tier-0: Native macOS Accessibility fast-path (<5-30ms, exact text & bounds in Safari/Notes/HoverDict).
    // Consume any in-flight pickup already overlapped concurrently with ScreenCaptureKit.
    std::shared_ptr<PendingAxPickup> prefetchedAx;
    {
        std::lock_guard<std::mutex> lk(pendingMu_);
        prefetchedAx = std::move(pendingAx_);
    }

    OcrHit axHit;
    if (prefetchedAx && prefetchedAx->cursorX == img.cursorX && prefetchedAx->cursorY == img.cursorY) {
        while (dispatch_semaphore_wait(prefetchedAx->doneSem,
                                       dispatch_time(DISPATCH_TIME_NOW, 15LL * NSEC_PER_MSEC)) != 0) {
            if (opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire)) {
                prefetchedAx->localCancel->store(true, std::memory_order_release);
                return OcrHit{};
            }
        }
        if (opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire)) return OcrHit{};
        axHit = std::move(prefetchedAx->result);
    } else {
        if (prefetchedAx) prefetchedAx->localCancel->store(true, std::memory_order_release);
        axHit = tryAxWordPickupAtPoint(img.cursorX, img.cursorY, isKnownWord, opts);
    }

    if (axHit.found) {
        if (img.valid()) {
            axHit.wordRect = tightenWordRectToInk(img, axHit.wordRect, img.cursorX, img.cursorY);
        }
        axHit.elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        return axHit;
    }

    if (opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire)) return OcrHit{};
    if (!img.valid() || !hasPlausibleGlyphContrastNearCursor(img)) {
        return OcrHit{};
    }

#if defined(__arm64__) || defined(__aarch64__)
    constexpr int kAccFallbackHalfW = 260, kAccFallbackHalfH = 56;
    constexpr int kAccPrimaryHalfW  = 320, kAccPrimaryHalfH  = 75;
#else
    // Intel Macs lack the Apple Neural Engine; cropping Accurate to a focused 2D cursor window
    // cuts CPU latency ~25-30x (~8.2s -> ~260ms on CJK, ~640ms -> ~240ms on stylized Latin).
    constexpr int kAccFallbackHalfW = 115, kAccFallbackHalfH = 26;
    constexpr int kAccPrimaryHalfW  = 135, kAccPrimaryHalfH  = 30;
#endif

    // Tier-1: Focused cursor-band Apple Vision OCR + Retina pixel ink-tightening.
    const bool preferFast = areLanguagesFastOcrSupported(opts.sourceLanguages);
    OcrHit hit;
    if (preferFast) {
        std::vector<OcrLineBox> lines = runVisionLines(img, opts, /*useFastLevel=*/true, /*bandHalfHeightPt=*/105);
        hit = extractHoveredWordAndSentence(lines, img.cursorX, img.cursorY, img.dpi, isKnownWord, opts);
    } else {
        // Mixed Latin + CJK setup (e.g. {"en", "zh"}): try the ~25ms Fast Latin pass first so English
        // words resolve in ~25ms; fall through to Accurate for CJK or unknown non-dictionary tokens.
        const auto fastLatin = extractFastOcrLatinSubset(opts.sourceLanguages);
        if (!fastLatin.empty() && isKnownWord) {
            OcrPickupOptions fastOpts = opts;
            fastOpts.sourceLanguages = fastLatin;
            std::vector<OcrLineBox> fastLines = runVisionLines(img, fastOpts, /*useFastLevel=*/true, /*bandHalfHeightPt=*/90);
            OcrHit fastHit = extractHoveredWordAndSentence(fastLines, img.cursorX, img.cursorY, img.dpi, isKnownWord, fastOpts);
            if (fastHit.found && fastHit.word.size() >= 2 &&
                !looksLikeMojibakeToken(fastHit.word) && isKnownWord(fastHit.word)) {
                hit = std::move(fastHit);
            }
        }
        if (!hit.found && !(opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire))) {
            std::vector<OcrLineBox> accLines = runVisionLines(
                img, opts, /*useFastLevel=*/false, kAccPrimaryHalfH, /*extractWordBoxes=*/true, kAccPrimaryHalfW);
            hit = extractHoveredWordAndSentence(accLines, img.cursorX, img.cursorY, img.dpi, isKnownWord, opts);
        }
    }

    // Tier-1b: Outlined game subtitle / HUD glyph rescue before resorting to Accurate fallback.
    CapturedImage outlinedStrip;
    bool hasOutlinedStrip = false;
    if (!hit.found && !(opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire))) {
        hasOutlinedStrip = tryBuildOutlinedSubtitleStrip(img, outlinedStrip);
        if (hasOutlinedStrip && preferFast) {
            std::vector<OcrLineBox> gameLines = runVisionLines(outlinedStrip, opts, /*useFastLevel=*/true, /*bandHalfHeightPt=*/0);
            hit = extractHoveredWordAndSentence(gameLines, img.cursorX, img.cursorY, img.dpi, isKnownWord, opts);
        }
    }

    // Tier-1c: Focused 2D Accurate retry when Fast missed on stylized/non-Latin/outlined glyphs.
    if (!hit.found && !(opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire))) {
        if (hasOutlinedStrip) {
            std::vector<OcrLineBox> accGameLines = runVisionLines(
                outlinedStrip, opts, /*useFastLevel=*/false, kAccFallbackHalfH, /*extractWordBoxes=*/true, kAccFallbackHalfW);
            hit = extractHoveredWordAndSentence(accGameLines, img.cursorX, img.cursorY, img.dpi, isKnownWord, opts);
        } else if (preferFast) {
            std::vector<OcrLineBox> accLines = runVisionLines(
                img, opts, /*useFastLevel=*/false, kAccFallbackHalfH, /*extractWordBoxes=*/true, kAccFallbackHalfW);
            hit = extractHoveredWordAndSentence(accLines, img.cursorX, img.cursorY, img.dpi, isKnownWord, opts);
        }
    }

    if (hit.found && img.valid()) {
        hit.wordRect = tightenWordRectToInk(img, hit.wordRect, img.cursorX, img.cursorY);
    }
    hit.elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return hit;
}

std::string VisionOcrEngine::recognizeRegionText(const CapturedImage& img,
                                                 const OcrPickupOptions& opts) {
    const bool preferFast = areLanguagesFastOcrSupported(opts.sourceLanguages);
    std::vector<OcrLineBox> lines = runVisionLines(img, opts, preferFast, /*bandHalfHeightPt=*/0,
                                                   /*extractWordBoxes=*/false);
    if (lines.empty() && preferFast && !(opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire))) {
        lines = runVisionLines(img, opts, /*useFastLevel=*/false, /*bandHalfHeightPt=*/0,
                               /*extractWordBoxes=*/false);
    }
    return ocr_detail::joinOcrLinesToParagraphs(std::move(lines));
}

} // namespace hoverdict
