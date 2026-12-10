#include "ocr/macos/ax_word_picker.h"
#include "ocr/ocr_internal.h"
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

using namespace ocr_detail;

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

std::vector<Utf16Char> decodeNsString(NSString* s) {
    std::vector<Utf16Char> out;
    NSUInteger n = s.length;
    out.reserve(n);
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
        i += len;
    }
    return out;
}

bool isWordJoiner(uint32_t cp) {
    return cp == '\'' || cp == 0x2019 || cp == '-';
}

bool isSentenceStopCp(uint32_t cp) {
    return cp == '.' || cp == '!' || cp == '?' ||
           cp == '\n' || cp == '\r' ||
           cp == 0x3002 || cp == 0xFF01 || cp == 0xFF1F || // 。！？
           cp == ';' || cp == 0xFF1B;
}

bool isWhitespaceCp(uint32_t cp) {
    return cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == 0x00A0 || cp == 0x3000;
}

std::string sliceUtf8(NSString* s, const std::vector<Utf16Char>& chars, size_t a, size_t b) {
    if (a >= b || b > chars.size()) return {};
    NSUInteger start = chars[a].utf16Pos;
    NSUInteger end = chars[b - 1].utf16Pos + chars[b - 1].utf16Len;
    NSString* sub = [s substringWithRange:NSMakeRange(start, end - start)];
    const char* u8 = sub ? [sub UTF8String] : nullptr;
    return u8 ? std::string(u8) : std::string{};
}

} // namespace

OcrHit tryAxWordPickupAtPoint(int cursorX,
                              int cursorY,
                              const WordExistsFn& isKnownWord,
                              const OcrPickupOptions& opts) {
    OcrHit hit;
    if (!AXIsProcessTrusted()) return hit;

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

        AXUIElementSetMessagingTimeout(elem, 0.08f);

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

        auto chars = decodeNsString(windowStr);
        if (chars.empty()) {
            CFRelease(elem);
            return hit;
        }

        const NSUInteger targetLocalUtf16 = static_cast<NSUInteger>(
            std::max<CFIndex>(0, hitRange.location - winStart));
        size_t idx = chars.size();
        for (size_t i = 0; i < chars.size(); ++i) {
            if (targetLocalUtf16 >= chars[i].utf16Pos &&
                targetLocalUtf16 < chars[i].utf16Pos + chars[i].utf16Len) {
                idx = i;
                break;
            }
        }
        if (idx >= chars.size()) {
            idx = chars.size() - 1;
        }

        const ScriptPrefs prefs = ScriptPrefs::fromOptions(opts);
        auto charScript = [&](size_t i) -> TokenScript {
            return (i < chars.size()) ? scriptOfCodepoint(chars[i].cp) : TokenScript::None;
        };

        // If cursor hit right after the last character of a word (whitespace/punctuation), try idx - 1.
        if (charScript(idx) == TokenScript::None && idx > 0 && charScript(idx - 1) != TokenScript::None) {
            --idx;
        }
        TokenScript sc = charScript(idx);
        if (sc == TokenScript::None || !prefs.accepts(sc)) {
            CFRelease(elem);
            return hit;
        }

        size_t wStart = idx;
        size_t wEnd = idx + 1;
        bool provisionalCjk = false;

        if (sc == TokenScript::Cjk) {
            size_t runL = idx;
            size_t runR = idx + 1;
            while (runL > 0 && (idx - runL) < 5 && charScript(runL - 1) == TokenScript::Cjk) --runL;
            while (runR < chars.size() && (runR - idx) < 5 && charScript(runR) == TokenScript::Cjk) ++runR;

            bool matchedCompound = false;
            if (isKnownWord) {
                for (size_t len = 4; len >= 2 && !matchedCompound; --len) {
                    size_t sMin = (idx + 1 > len) ? std::max(runL, idx + 1 - len) : runL;
                    size_t sMax = (runR >= len) ? std::min(idx, runR - len) : runL;
                    for (size_t s = sMin; s <= sMax && s + len <= runR; ++s) {
                        std::string cand = sliceUtf8(windowStr, chars, s, s + len);
                        if (isKnownWord(cand)) {
                            wStart = s;
                            wEnd = s + len;
                            matchedCompound = true;
                            break;
                        }
                    }
                }
            }
            if (!matchedCompound) {
                size_t runLen = runR - runL;
                if (runLen >= 2 && runLen <= 3) {
                    wStart = runL;
                    wEnd = runR;
                } else {
                    wStart = idx;
                    wEnd = idx + 1;
                    provisionalCjk = true;
                }
            }
        } else {
            auto sameWordScript = [&](TokenScript s2) -> bool {
                if (s2 == sc) return true;
                if ((sc == TokenScript::Kana || sc == TokenScript::Cjk) &&
                    (s2 == TokenScript::Kana || s2 == TokenScript::Cjk)) return true;
                return false;
            };
            while (wStart > 0) {
                if (sameWordScript(charScript(wStart - 1))) {
                    --wStart;
                } else if (sc == TokenScript::Latin && isWordJoiner(chars[wStart - 1].cp) &&
                           wStart >= 2 && charScript(wStart - 2) == TokenScript::Latin) {
                    wStart -= 2;
                } else {
                    break;
                }
            }
            while (wEnd < chars.size()) {
                if (sameWordScript(charScript(wEnd))) {
                    ++wEnd;
                } else if (sc == TokenScript::Latin && isWordJoiner(chars[wEnd].cp) &&
                           wEnd + 1 < chars.size() && charScript(wEnd + 1) == TokenScript::Latin) {
                    wEnd += 2;
                } else {
                    break;
                }
            }
        }

        // Trim any stray joiners at word ends
        while (wStart < wEnd && isWordJoiner(chars[wStart].cp)) ++wStart;
        while (wEnd > wStart && isWordJoiner(chars[wEnd - 1].cp)) --wEnd;
        if (wStart >= wEnd) {
            CFRelease(elem);
            return hit;
        }

        std::string word = sliceUtf8(windowStr, chars, wStart, wEnd);
        if (word.empty() || word.size() > 80) {
            CFRelease(elem);
            return hit;
        }

        // Query exact screen bounds for the picked word and strictly verify cursor containment!
        NSUInteger wordUtf16Start = chars[wStart].utf16Pos;
        NSUInteger wordUtf16End = chars[wEnd - 1].utf16Pos + chars[wEnd - 1].utf16Len;
        CFRange absWordRange = CFRangeMake(winStart + static_cast<CFIndex>(wordUtf16Start),
                                           static_cast<CFIndex>(wordUtf16End - wordUtf16Start));
        CGRect cgBounds = CGRectZero;
        if (!axCopyBoundsForRange(elem, absWordRange, cgBounds)) {
            CFRelease(elem);
            return hit;
        }
        if (cgBounds.size.width < 4.0 || cgBounds.size.width > 420.0 ||
            cgBounds.size.height < 8.0 || cgBounds.size.height > 92.0) {
            CFRelease(elem);
            return hit;
        }

        RectI wordRect = cgRectToRectI(cgBounds);
        // Reject stale/misaligned AX bounds (e.g. virtualized/custom canvas views) so Vision handles them accurately.
        if (!wordRect.contains(cursorX, cursorY, 6, 5)) {
            CFRelease(elem);
            return hit;
        }

        // Extract clean containing sentence around [wStart, wEnd)
        size_t sStart = wStart;
        while (sStart > 0 && (wStart - sStart) < 180) {
            uint32_t cp = chars[sStart - 1].cp;
            if (isSentenceStopCp(cp)) {
                // Skip decimal points like 3.14
                if (cp == '.' && sStart >= 2 &&
                    chars[sStart - 2].cp >= '0' && chars[sStart - 2].cp <= '9' &&
                    chars[sStart].cp >= '0' && chars[sStart].cp <= '9') {
                    --sStart;
                    continue;
                }
                break;
            }
            --sStart;
        }
        while (sStart < wStart && isWhitespaceCp(chars[sStart].cp)) ++sStart;

        size_t sEnd = wEnd;
        while (sEnd < chars.size() && (sEnd - wEnd) < 200) {
            uint32_t cp = chars[sEnd].cp;
            if (cp == '\n' || cp == '\r') break;
            ++sEnd;
            if (isSentenceStopCp(cp)) {
                if (cp == '.' && sEnd < chars.size() &&
                    chars[sEnd].cp >= '0' && chars[sEnd].cp <= '9') {
                    continue;
                }
                break;
            }
        }
        while (sEnd > wEnd && isWhitespaceCp(chars[sEnd - 1].cp)) --sEnd;

        std::string prefix = sliceUtf8(windowStr, chars, sStart, wStart);
        std::string suffix = sliceUtf8(windowStr, chars, wEnd, sEnd);
        std::string sentence = prefix + word + suffix;

        // Compute line/paragraph rect if supported, else expand cleanly around wordRect.
        RectI paraRect = wordRect;
        {
            CFTypeRef lineNumRef = nullptr;
            CFIndex charIdx = absWordRange.location;
            CFNumberRef idxNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberCFIndexType, &charIdx);
            if (idxNum) {
                if (AXUIElementCopyParameterizedAttributeValue(elem, kAXLineForIndexParameterizedAttribute,
                                                               idxNum, &lineNumRef) == kAXErrorSuccess && lineNumRef) {
                    CFTypeRef lineRngRef = nullptr;
                    if (AXUIElementCopyParameterizedAttributeValue(elem, kAXRangeForLineParameterizedAttribute,
                                                                   lineNumRef, &lineRngRef) == kAXErrorSuccess && lineRngRef) {
                        CFRange lineRange{ 0, 0 };
                        if (CFGetTypeID(lineRngRef) == AXValueGetTypeID() &&
                            AXValueGetType(static_cast<AXValueRef>(lineRngRef)) == kAXValueCFRangeType &&
                            AXValueGetValue(static_cast<AXValueRef>(lineRngRef),
                                            static_cast<AXValueType>(kAXValueCFRangeType), &lineRange) &&
                            lineRange.length > 0) {
                            CGRect lineCg = CGRectZero;
                            if (axCopyBoundsForRange(elem, lineRange, lineCg) &&
                                lineCg.size.width > 0 && lineCg.size.height > 0 &&
                                lineCg.size.width < 2000 && lineCg.size.height < 400) {
                                paraRect = cgRectToRectI(lineCg);
                            }
                        }
                        CFRelease(lineRngRef);
                    }
                    CFRelease(lineNumRef);
                }
                CFRelease(idxNum);
            }
        }
        CFRelease(elem);

        // Determine if this is a real multi-word sentence/clause
        int spaceWords = 0;
        bool inSp = true;
        for (char c : sentence) {
            bool sp = (c == ' ' || c == '\t');
            if (!sp && inSp) ++spaceWords;
            inSp = sp;
        }
        const bool hasContext = (sentence.size() > word.size() + 4) &&
                                (spaceWords >= 3 || (sc == TokenScript::Cjk && (sEnd - sStart) >= 6));

        hit.found = true;
        hit.word = word;
        hit.rawToken = word;
        hit.wordRect = wordRect;
        hit.paragraphRect = paraRect;
        hit.sentence = sentence;
        hit.wordOffsetInSentence = prefix.size();
        hit.wordLenInSentence = word.size();
        hit.isProvisionalCjkChar = provisionalCjk;
        hit.hasSentenceContext = hasContext;
        hit.elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        return hit;
    }
}

} // namespace hoverdict
