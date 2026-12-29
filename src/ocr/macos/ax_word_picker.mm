#include "ocr/macos/ax_word_picker.h"
#include "ocr/selectable_text_picker.h"
#include "common/utf8.h"

#import <ApplicationServices/ApplicationServices.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <string>
#include <vector>

namespace hoverdict {
namespace {

bool axCopyRangeForPosition(AXUIElementRef elem, CGPoint pt, CFRange& outRange) {
    AXValueRef ptVal = AXValueCreate(static_cast<AXValueType>(kAXValueCGPointType), &pt);
    if (!ptVal) return false;
    CFTypeRef result = nullptr;
    AXError err = AXUIElementCopyParameterizedAttributeValue(
        elem, kAXRangeForPositionParameterizedAttribute, ptVal, &result);
    CFRelease(ptVal);
    if (err != kAXErrorSuccess || !result) return false;

    bool ok = false;
    if (CFGetTypeID(result) == AXValueGetTypeID() &&
        AXValueGetType(static_cast<AXValueRef>(result)) == kAXValueCFRangeType) {
        ok = AXValueGetValue(static_cast<AXValueRef>(result),
                             static_cast<AXValueType>(kAXValueCFRangeType), &outRange);
    }
    CFRelease(result);
    return ok && outRange.location >= 0;
}

bool axCopyBoundsForRange(AXUIElementRef elem, CFRange range, CGRect& outRect) {
    if (range.location < 0 || range.length <= 0) return false;
    AXValueRef rngVal = AXValueCreate(static_cast<AXValueType>(kAXValueCFRangeType), &range);
    if (!rngVal) return false;
    CFTypeRef result = nullptr;
    AXError err = AXUIElementCopyParameterizedAttributeValue(
        elem, kAXBoundsForRangeParameterizedAttribute, rngVal, &result);
    CFRelease(rngVal);
    if (err != kAXErrorSuccess || !result) return false;

    bool ok = false;
    if (CFGetTypeID(result) == AXValueGetTypeID() &&
        AXValueGetType(static_cast<AXValueRef>(result)) == kAXValueCGRectType) {
        ok = AXValueGetValue(static_cast<AXValueRef>(result),
                             static_cast<AXValueType>(kAXValueCGRectType), &outRect);
    }
    CFRelease(result);
    return ok && std::isfinite(outRect.origin.x) && std::isfinite(outRect.origin.y) &&
           std::isfinite(outRect.size.width) && std::isfinite(outRect.size.height);
}

NSString* axCopyStringForRange(AXUIElementRef elem, CFRange range) {
    if (range.location < 0 || range.length <= 0) return nil;
    AXValueRef rngVal = AXValueCreate(static_cast<AXValueType>(kAXValueCFRangeType), &range);
    if (!rngVal) return nil;
    CFTypeRef result = nullptr;
    AXError err = AXUIElementCopyParameterizedAttributeValue(
        elem, kAXStringForRangeParameterizedAttribute, rngVal, &result);
    CFRelease(rngVal);
    if (err != kAXErrorSuccess || !result) return nil;
    if (CFGetTypeID(result) != CFStringGetTypeID()) {
        CFRelease(result);
        return nil;
    }
    return (__bridge_transfer NSString*)result;
}

CFIndex axCopyNumberOfCharacters(AXUIElementRef elem) {
    CFTypeRef val = nullptr;
    if (AXUIElementCopyAttributeValue(elem, kAXNumberOfCharactersAttribute, &val) == kAXErrorSuccess && val) {
        CFIndex n = -1;
        if (CFGetTypeID(val) == CFNumberGetTypeID()) {
            CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberCFIndexType, &n);
        }
        CFRelease(val);
        if (n >= 0) return n;
    }
    return -1;
}

NSString* axCopyValueString(AXUIElementRef elem) {
    CFTypeRef val = nullptr;
    if (AXUIElementCopyAttributeValue(elem, kAXValueAttribute, &val) == kAXErrorSuccess && val) {
        if (CFGetTypeID(val) == CFStringGetTypeID()) {
            return (__bridge_transfer NSString*)val;
        }
        CFRelease(val);
    }
    return nil;
}

RectI cgRectToRectI(CGRect r) {
    int l = static_cast<int>(std::floor(r.origin.x));
    int t = static_cast<int>(std::floor(r.origin.y));
    int ri = static_cast<int>(std::ceil(r.origin.x + r.size.width));
    int b = static_cast<int>(std::ceil(r.origin.y + r.size.height));
    return { l, t, std::max(l + 1, ri), std::max(t + 1, b) };
}

struct Utf16Char {
    uint32_t cp = 0;
    NSUInteger utf16Pos = 0;
    NSUInteger utf16Len = 1;
};

std::vector<Utf16Char> decodeNsString(NSString* s, std::vector<uint32_t>& outCps) {
    std::vector<Utf16Char> out;
    NSUInteger n = s.length;
    out.reserve(n);
    outCps.clear();
    outCps.reserve(n);
    NSUInteger i = 0;
    while (i < n) {
        unichar u0 = [s characterAtIndex:i];
        uint32_t cp = u0;
        NSUInteger len = 1;
        if (u0 >= 0xD800 && u0 <= 0xDBFF && i + 1 < n) {
            unichar u1 = [s characterAtIndex:i + 1];
            if (u1 >= 0xDC00 && u1 <= 0xDFFF) {
                cp = 0x10000u + ((static_cast<uint32_t>(u0 - 0xD800) << 10) | static_cast<uint32_t>(u1 - 0xDC00));
                len = 2;
            }
        }
        out.push_back({ cp, i, len });
        outCps.push_back(cp);
        i += len;
    }
    return out;
}

} // namespace

OcrHit tryAxWordPickupAtPoint(int cursorX,
                              int cursorY,
                              const WordExistsFn& isKnownWord,
                              const OcrPickupOptions& opts) {
    OcrHit hit;
    auto isCancelled = [&]() -> bool {
        return opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire);
    };
    if (!AXIsProcessTrusted() || isCancelled()) return hit;

    auto t0 = std::chrono::steady_clock::now();
    @autoreleasepool {
        AXUIElementRef sysWide = AXUIElementCreateSystemWide();
        if (!sysWide) return hit;
        AXUIElementSetMessagingTimeout(sysWide, 0.08f);

        AXUIElementRef elem = nullptr;
        AXError err = AXUIElementCopyElementAtPosition(
            sysWide, static_cast<float>(cursorX), static_cast<float>(cursorY), &elem);
        CFRelease(sysWide);
        if (err != kAXErrorSuccess || !elem) return hit;
        if (isCancelled()) {
            CFRelease(elem);
            return hit;
        }

        AXUIElementSetMessagingTimeout(elem, 0.08f);

        // Skip non-text container and explicit image roles immediately so Vision OCR + VLM handle
        // embedded images and non-AX Electron/Canvas/Game containers avoid extra XPC round-trips.
        CFTypeRef roleRef = nullptr;
        if (AXUIElementCopyAttributeValue(elem, kAXRoleAttribute, &roleRef) == kAXErrorSuccess && roleRef) {
            bool skipRole = false;
            if (CFGetTypeID(roleRef) == CFStringGetTypeID()) {
                CFStringRef r = static_cast<CFStringRef>(roleRef);
                skipRole = CFEqual(r, kAXImageRole) ||
                           CFEqual(r, kAXScrollAreaRole) ||
                           CFEqual(r, kAXWindowRole) ||
                           CFEqual(r, kAXSplitGroupRole) ||
                           CFEqual(r, kAXToolbarRole) ||
                           CFEqual(r, kAXMenuBarRole);
            }
            CFRelease(roleRef);
            if (skipRole) {
                CFRelease(elem);
                return hit;
            }
        }

        CFRange hitRange{ 0, 0 };
        CGPoint qPt = CGPointMake(static_cast<CGFloat>(cursorX), static_cast<CGFloat>(cursorY));
        if (!axCopyRangeForPosition(elem, qPt, hitRange)) {
            CFRelease(elem);
            return hit;
        }

        const CFIndex totalLen = axCopyNumberOfCharacters(elem);
        constexpr CFIndex kHalfWin = 260;
        CFIndex winStart = std::max<CFIndex>(0, hitRange.location - kHalfWin);
        CFIndex winLen = (totalLen >= 0)
            ? std::min<CFIndex>(totalLen - winStart, kHalfWin * 2)
            : (kHalfWin * 2);

        NSString* windowStr = (winLen > 0) ? axCopyStringForRange(elem, CFRangeMake(winStart, winLen)) : nil;
        if (!windowStr || windowStr.length == 0) {
            NSString* fullVal = axCopyValueString(elem);
            if (fullVal && fullVal.length > 0 && static_cast<NSUInteger>(hitRange.location) <= fullVal.length) {
                winStart = std::max<CFIndex>(0, hitRange.location - kHalfWin);
                NSUInteger actualLen = std::min<NSUInteger>(
                    fullVal.length - static_cast<NSUInteger>(winStart),
                    static_cast<NSUInteger>(kHalfWin * 2));
                if (actualLen > 0) {
                    windowStr = [fullVal substringWithRange:NSMakeRange(static_cast<NSUInteger>(winStart), actualLen)];
                }
            }
        }
        if (!windowStr || windowStr.length == 0) {
            CFRelease(elem);
            return hit;
        }

        std::vector<uint32_t> cps;
        auto chars = decodeNsString(windowStr, cps);
        if (chars.empty()) {
            CFRelease(elem);
            return hit;
        }

        const NSUInteger targetLocalUtf16 = static_cast<NSUInteger>(
            std::max<CFIndex>(0, hitRange.location - winStart));
        size_t idx = chars.size() - 1;
        for (size_t i = 0; i < chars.size(); ++i) {
            if (targetLocalUtf16 >= chars[i].utf16Pos &&
                targetLocalUtf16 < chars[i].utf16Pos + chars[i].utf16Len) {
                idx = i;
                break;
            }
        }

        size_t boundQueryCount = 0;
        auto queryBounds = [&](size_t cpStart, size_t cpEnd, RectI& outRect) -> bool {
            outRect = {};
            if (isCancelled() || cpStart >= cpEnd || cpEnd > chars.size()) return false;
            // Always allow the initial disambiguation + primary wordRect queries; cap optional
            // neighbor-box AX IPCs to 35ms total so sluggish Chromium/Electron hosts never stall hovers.
            if (boundQueryCount >= 3) {
                const double elapsedMs = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t0).count();
                if (elapsedMs > 35.0) return false;
            }
            ++boundQueryCount;
            const NSUInteger u0 = chars[cpStart].utf16Pos;
            const NSUInteger u1 = chars[cpEnd - 1].utf16Pos + chars[cpEnd - 1].utf16Len;
            CFRange absRng = CFRangeMake(winStart + static_cast<CFIndex>(u0), static_cast<CFIndex>(u1 - u0));
            CGRect cg = CGRectZero;
            if (!axCopyBoundsForRange(elem, absRng, cg) || cg.size.width <= 0.5 || cg.size.height <= 0.5) {
                return false;
            }
            outRect = cgRectToRectI(cg);
            return !outRect.empty();
        };

        hit = resolveSelectableTextHit(cps, idx, cursorX, cursorY, 96, isKnownWord, opts, queryBounds);
        CFRelease(elem);
        if (isCancelled()) return OcrHit{};
        if (hit.found) {
            hit.elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        }
        return hit;
    }
}

} // namespace hoverdict
