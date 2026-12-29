#include "ui/macos/macos_main_window.h"
#include "ui/macos/macos_ui_common.h"
#include "ai/ai_client.h"
#include "audio/tts_lang.h"
#include "capture/macos/screen_capture_mac.h"
#include "common/i18n.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "input/touchpad_gesture.h"
#include "platform/platform.h"
#include "ui/dict_sense_match.h"
#include "ui/dict_view_model.h"
#include "ui/layout.h"
#include "ui/speaker_controller.h"
#include "ui/theme_tokens.h"

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

static NSToolbarItemIdentifier const kTbHoverToggle = @"hoverdict.tb.hover";
static NSToolbarItemIdentifier const kTbLiveCaption = @"hoverdict.tb.livecaption";
static NSToolbarItemIdentifier const kTbSnip        = @"hoverdict.tb.snip";
static NSToolbarItemIdentifier const kTbSettings    = @"hoverdict.tb.settings";

namespace hoverdict {
namespace {

struct MainTextBoxLayout {
    NSTextStorage* storage = nil;
    NSLayoutManager* layoutManager = nil;
    NSTextContainer* container = nil;
    NSString* nsText = nil;
    std::string utf8Text;
    CGSize size = CGSizeZero;

    void clear() {
        storage = nil;
        layoutManager = nil;
        container = nil;
        nsText = nil;
        utf8Text.clear();
        size = CGSizeZero;
    }

    bool valid() const { return storage != nil && layoutManager != nil && container != nil && nsText.length > 0; }

    void build(const std::string& utf8, NSFont* font, NSColor* color, CGFloat maxWidth, CGFloat lineSpacing = 3.2) {
        clear();
        if (utf8.empty()) return;
        utf8Text = utf8;
        nsText = macui::nsFromUtf8(utf8);
        if (nsText.length == 0) return;

        NSMutableParagraphStyle* ps = [[NSMutableParagraphStyle alloc] init];
        ps.lineSpacing = lineSpacing;
        ps.lineBreakMode = NSLineBreakByWordWrapping;

        NSDictionary* attrs = @{
            NSFontAttributeName : font,
            NSForegroundColorAttributeName : color,
            NSParagraphStyleAttributeName : ps,
        };
        storage = [[NSTextStorage alloc] initWithString:nsText attributes:attrs];
        layoutManager = [[NSLayoutManager alloc] init];
        container = [[NSTextContainer alloc] initWithContainerSize:NSMakeSize(std::max<CGFloat>(40.0, maxWidth), 100000.0)];
        container.lineFragmentPadding = 0.0;
        [layoutManager addTextContainer:container];
        [storage addLayoutManager:layoutManager];
        [layoutManager ensureLayoutForTextContainer:container];
        NSRect used = [layoutManager usedRectForTextContainer:container];
        size = NSMakeSize(std::ceil(used.size.width), std::ceil(used.size.height));
    }

    void drawAt(NSPoint pt) const {
        if (!valid()) return;
        NSRange gr = [layoutManager glyphRangeForTextContainer:container];
        [layoutManager drawGlyphsForGlyphRange:gr atPoint:pt];
    }

    std::vector<NSRange> rangesFromUtf8Spans(const std::vector<TextSpan>& spans) const {
        std::vector<NSRange> out;
        if (!valid() || spans.empty()) return out;
        NSUInteger totalLen = nsText.length;
        for (const auto& sp : spans) {
            uint32_t s16 = 0, l16 = 0;
            utf8SpanToUtf16Span(utf8Text, sp.start, sp.length, s16, l16);
            if (l16 == 0 || s16 >= totalLen) continue;
            NSUInteger end = std::min<NSUInteger>(totalLen, static_cast<NSUInteger>(s16) + l16);
            NSUInteger start = s16;
            NSCharacterSet* ws = [NSCharacterSet whitespaceAndNewlineCharacterSet];
            while (start < end && [ws characterIsMember:[nsText characterAtIndex:start]]) ++start;
            while (end > start && [ws characterIsMember:[nsText characterAtIndex:end - 1]]) --end;
            if (end > start) out.push_back(NSMakeRange(start, end - start));
        }
        return out;
    }

    void drawHighlights(CGContextRef ctx, NSPoint origin, const std::vector<NSRange>& ranges,
                        const ui::RgbaColor& bgCol, const ui::RgbaColor& ulCol, bool isCjk) const {
        if (!valid() || ranges.empty()) return;
        const CGFloat padX = isCjk ? 1.2 : 2.0;
        for (const NSRange& r : ranges) {
            if (NSMaxRange(r) > storage.length || r.length == 0) continue;
            NSRange gr = [layoutManager glyphRangeForCharacterRange:r actualCharacterRange:nullptr];
            if (gr.length == 0) continue;
            [layoutManager enumerateEnclosingRectsForGlyphRange:gr
                                       withinSelectedGlyphRange:NSMakeRange(NSNotFound, 0)
                                                inTextContainer:container
                                                     usingBlock:^(NSRect rect, BOOL*) {
                if (rect.size.width <= 0.5) return;
                CGRect rBox = CGRectMake(origin.x + rect.origin.x - padX,
                                         origin.y + rect.origin.y + 0.5,
                                         rect.size.width + padX * 2.0,
                                         std::max<CGFloat>(rect.size.height - 1.0, 12.0));
                macui::fillRoundedRect(ctx, rBox, ui::kRadiusHighlight, bgCol, 1.0f);
                if (ulCol.a > 0.01f) {
                    CGContextSetRGBStrokeColor(ctx, ulCol.r, ulCol.g, ulCol.b, ulCol.a);
                    CGContextSetLineWidth(ctx, 1.4);
                    CGContextMoveToPoint(ctx, CGRectGetMinX(rBox) + 1.0, CGRectGetMaxY(rBox) - 0.8);
                    CGContextAddLineToPoint(ctx, CGRectGetMaxX(rBox) - 1.0, CGRectGetMaxY(rBox) - 0.8);
                    CGContextStrokePath(ctx);
                }
            }];
        }
    }

    int hitTestCharIndex(NSPoint pt, NSPoint origin) const {
        if (!valid()) return -1;
        NSPoint rel = NSMakePoint(pt.x - origin.x, pt.y - origin.y);
        if (rel.x < -2.0 || rel.y < -2.0 || rel.x > size.width + 4.0 || rel.y > size.height + 4.0) return -1;
        CGFloat frac = 0.0;
        NSUInteger idx = [layoutManager characterIndexForPoint:rel inTextContainer:container
                              fractionOfDistanceBetweenInsertionPoints:&frac];
        if (idx >= storage.length) return -1;
        NSRange gr = [layoutManager glyphRangeForCharacterRange:NSMakeRange(idx, 1) actualCharacterRange:nullptr];
        NSRect br = [layoutManager boundingRectForGlyphRange:gr inTextContainer:container];
        if (rel.x < br.origin.x - 3.0 || rel.x > NSMaxX(br) + 3.0 ||
            rel.y < br.origin.y - 2.0 || rel.y > NSMaxY(br) + 2.0) {
            return -1;
        }
        return static_cast<int>(idx);
    }
};

struct MainAlignRange {
    std::vector<NSRange> srcRanges;
    std::vector<NSRange> trRanges;
    std::string srcSpeakText;
    std::string trSpeakText;
};

NSImage* makeSenseNumBadgeImage(const std::string& num, bool active, float alphaMul,
                                const ui::ThemePalette& pal) {
    NSFont* font = macui::uiFont(10.5, active ? NSFontWeightBold : NSFontWeightSemibold);
    NSString* nsNum = macui::nsFromUtf8(num);
    NSSize textSz = [nsNum sizeWithAttributes:@{ NSFontAttributeName : font }];
    constexpr CGFloat kBox = 16.5;
    return [NSImage imageWithSize:NSMakeSize(kBox, kBox) flipped:YES drawingHandler:^BOOL(NSRect dst) {
        CGContextRef ctx = [NSGraphicsContext currentContext].CGContext;
        if (active) {
            CGRect r = CGRectInset(NSRectToCGRect(dst), 0.5, 0.5);
            macui::fillRoundedRect(ctx, r, 4.5, pal.accentSoft.withAlpha(std::min(1.0f, pal.accentSoft.a * 1.25f)));
            macui::strokeRoundedRect(ctx, r, 4.5, 0.85, pal.senseMatchBar.withAlpha(0.55f));
        }
        NSColor* fg = active
            ? macui::toNsColor(pal.accentText)
            : [macui::toNsColor(pal.textMuted) colorWithAlphaComponent:(pal.textMuted.a * alphaMul)];
        CGFloat tx = (dst.size.width - textSz.width) * 0.5;
        CGFloat ty = (dst.size.height - textSz.height) * 0.5 - 0.2;
        [nsNum drawAtPoint:NSMakePoint(tx, ty) withAttributes:@{
            NSFontAttributeName : font,
            NSForegroundColorAttributeName : fg,
        }];
        return YES;
    }];
}

struct MacDictDecorations {
    NSRange matchedCharRange = NSMakeRange(0, 0);
    CGFloat matchedDotCenterX = 0.0;
    NSRange appendixRuleAnchorRange = NSMakeRange(0, 0);
    struct ExampleBar { NSRange range; CGFloat barX = 0.0; bool active = false; float alpha = 1.0f; };
    std::vector<ExampleBar> exampleBars;
};

NSImage* makePosPillImage(const std::string& pos, bool dark, bool activeRing = false,
                          const ui::ThemePalette* pal = nullptr) {
    NSFont* font = macui::uiFont(10.5, NSFontWeightSemibold);
    NSString* nsPos = macui::nsFromUtf8(pos);
    NSSize textSz = [nsPos sizeWithAttributes:@{ NSFontAttributeName : font }];
    CGFloat w = std::clamp<CGFloat>(std::ceil(textSz.width) + 12.0, 24.0, 58.0);
    CGFloat h = 18.0;
    macui::MacPosStyle st = macui::posBadgeStyle(pos, dark);
    const ui::RgbaColor ringCol = (activeRing && pal) ? pal->senseMatchBar : st.border;
    const CGFloat ringW = (activeRing && pal) ? 1.15 : 0.75;
    return [NSImage imageWithSize:NSMakeSize(w, h) flipped:YES drawingHandler:^BOOL(NSRect dst) {
        CGContextRef ctx = [NSGraphicsContext currentContext].CGContext;
        CGRect r = CGRectInset(NSRectToCGRect(dst), 0.6, 0.6);
        macui::fillRoundedRect(ctx, r, ui::kRadiusPill, st.bg);
        macui::strokeRoundedRect(ctx, r, ui::kRadiusPill, ringW, ringCol);
        NSDictionary* attrs = @{
            NSFontAttributeName : font,
            NSForegroundColorAttributeName : macui::toNsColor(st.fg),
        };
        CGFloat tx = (dst.size.width - textSz.width) * 0.5;
        CGFloat ty = (dst.size.height - textSz.height) * 0.5 - 0.5;
        [nsPos drawAtPoint:NSMakePoint(tx, ty) withAttributes:attrs];
        return YES;
    }];
}

std::string extractTokenAroundIndex(NSString* ns, int charIdx) {
    if (!ns || charIdx < 0 || static_cast<NSUInteger>(charIdx) >= ns.length) return {};
    NSCharacterSet* ws = [NSCharacterSet whitespaceAndNewlineCharacterSet];
    NSCharacterSet* punct = [NSCharacterSet punctuationCharacterSet];
    unichar c0 = [ns characterAtIndex:static_cast<NSUInteger>(charIdx)];
    if ([ws characterIsMember:c0] || [punct characterIsMember:c0]) return {};
    if (isCjkIdeographCp(c0)) {
        return macui::utf8FromNs([ns substringWithRange:NSMakeRange(static_cast<NSUInteger>(charIdx), 1)]);
    }
    NSUInteger s = static_cast<NSUInteger>(charIdx);
    NSUInteger e = s + 1;
    auto isTokChar = [&](unichar c) {
        return ![ws characterIsMember:c] && (![punct characterIsMember:c] || c == '\'' || c == '-' || c == 0x2019);
    };
    while (s > 0 && isTokChar([ns characterAtIndex:s - 1])) --s;
    while (e < ns.length && isTokChar([ns characterAtIndex:e])) ++e;
    return trimAscii(macui::utf8FromNs([ns substringWithRange:NSMakeRange(s, e - s)]));
}

void stopProgressIndicatorsInView(NSView* view) {
    if (!view) return;
    if ([view isKindOfClass:[NSProgressIndicator class]]) {
        [(NSProgressIndicator*)view stopAnimation:nil];
    }
    for (NSView* sub in view.subviews) {
        stopProgressIndicatorsInView(sub);
    }
}

} // namespace
} // namespace hoverdict

// ---------------------------------------------------------------------------
// Custom AppKit views: flipped document, auto-height text, ghost icon button,
// horizontal sliding history pill rail with hover-revealed X, & sentence box
// ---------------------------------------------------------------------------

@interface HoverDictMainFlippedView : NSView
@end
@implementation HoverDictMainFlippedView
- (BOOL)isFlipped { return YES; }
@end

@interface HoverDictAutoHeightTextView : NSTextView
- (void)setDictDecorations:(const hoverdict::MacDictDecorations&)dec;
@end
@implementation HoverDictAutoHeightTextView {
    hoverdict::MacDictDecorations _dec;
}
- (void)setDictDecorations:(const hoverdict::MacDictDecorations&)dec {
    _dec = dec;
    [self setNeedsDisplay:YES];
}
- (void)drawViewBackgroundInRect:(NSRect)rect {
    [super drawViewBackgroundInRect:rect];
    NSTextStorage* ts = self.textStorage;
    NSLayoutManager* lm = self.layoutManager;
    NSTextContainer* tc = self.textContainer;
    if (!ts || !lm || !tc) return;
    CGContextRef ctx = [NSGraphicsContext currentContext].CGContext;
    if (!ctx) return;

    const BOOL dark = hoverdict::macui::isDarkAppearance(self.effectiveAppearance);
    const auto pal = hoverdict::ui::getThemePalette(dark);
    const CGFloat ox = self.textContainerOrigin.x;
    const CGFloat oy = self.textContainerOrigin.y;

    if (_dec.appendixRuleAnchorRange.length > 0 && NSMaxRange(_dec.appendixRuleAnchorRange) <= ts.length) {
        NSRange gr = [lm glyphRangeForCharacterRange:_dec.appendixRuleAnchorRange actualCharacterRange:nullptr];
        if (gr.length > 0) {
            NSRect br = [lm boundingRectForGlyphRange:gr inTextContainer:tc];
            const CGFloat ry = std::round((oy + br.origin.y - 5.0) * 2.0) * 0.5;
            CGContextSetRGBStrokeColor(ctx, pal.divider.r, pal.divider.g, pal.divider.b, pal.divider.a);
            CGContextSetLineWidth(ctx, 0.75);
            CGContextMoveToPoint(ctx, ox, ry);
            CGContextAddLineToPoint(ctx, ox + tc.size.width, ry);
            CGContextStrokePath(ctx);
        }
    }

    for (const auto& eb : _dec.exampleBars) {
        if (eb.range.length == 0 || NSMaxRange(eb.range) > ts.length) continue;
        NSRange gr = [lm glyphRangeForCharacterRange:eb.range actualCharacterRange:nullptr];
        if (gr.length == 0) continue;
        NSRect br = [lm boundingRectForGlyphRange:gr inTextContainer:tc];
        const CGFloat bt = oy + br.origin.y + 2.0;
        const CGFloat bh = std::max<CGFloat>(8.0, br.size.height - 4.0);
        hoverdict::ui::RgbaColor col = eb.active
            ? pal.senseMatchBar.withAlpha(0.72f)
            : (dark ? hoverdict::ui::RgbaColor(0.62f, 0.70f, 0.82f, 0.28f * eb.alpha)
                    : hoverdict::ui::RgbaColor(0.35f, 0.44f, 0.56f, 0.24f * eb.alpha));
        hoverdict::macui::fillRoundedRect(ctx, CGRectMake(ox + eb.barX, bt, 1.6, bh), 0.8, col);
    }

    if (_dec.matchedCharRange.length > 0 && _dec.matchedDotCenterX > 0.0 &&
        NSMaxRange(_dec.matchedCharRange) <= ts.length) {
        NSRange gr = [lm glyphRangeForCharacterRange:_dec.matchedCharRange actualCharacterRange:nullptr];
        if (gr.length > 0) {
            __block BOOL gotFirstLine = NO;
            __block CGFloat firstMidY = 0.0;
            [lm enumerateLineFragmentsForGlyphRange:gr usingBlock:^(NSRect, NSRect usedRect, NSTextContainer*, NSRange, BOOL* stop) {
                firstMidY = NSMidY(usedRect);
                gotFirstLine = YES;
                *stop = YES;
            }];
            if (gotFirstLine) {
                const CGFloat cx = ox + _dec.matchedDotCenterX;
                const CGFloat cy = oy + firstMidY;
                CGContextSetRGBFillColor(ctx, pal.senseMatchBar.r, pal.senseMatchBar.g, pal.senseMatchBar.b, pal.senseMatchBar.a);
                CGContextFillEllipseInRect(ctx, CGRectMake(cx - 2.2, cy - 2.2, 4.4, 4.4));
            }
        }
    }
}
- (NSSize)intrinsicContentSize {
    NSTextContainer* tc = self.textContainer;
    NSLayoutManager* lm = self.layoutManager;
    if (!tc || !lm) return NSMakeSize(NSViewNoIntrinsicMetric, 20.0);
    CGFloat w = self.bounds.size.width;
    if (w > 24.0) {
        tc.containerSize = NSMakeSize(std::max<CGFloat>(24.0, w - self.textContainerInset.width * 2.0), CGFLOAT_MAX);
    }
    [lm ensureLayoutForTextContainer:tc];
    NSRect used = [lm usedRectForTextContainer:tc];
    return NSMakeSize(NSViewNoIntrinsicMetric, std::ceil(used.size.height) + self.textContainerInset.height * 2.0 + 2.0);
}
- (void)setFrameSize:(NSSize)newSize {
    BOOL widthChanged = std::fabs(newSize.width - self.frame.size.width) > 0.5;
    [super setFrameSize:newSize];
    if (widthChanged && newSize.width > 24.0 && self.textContainer) {
        self.textContainer.containerSize = NSMakeSize(std::max<CGFloat>(24.0, newSize.width - self.textContainerInset.width * 2.0), CGFLOAT_MAX);
        [self invalidateIntrinsicContentSize];
    }
}
@end

@interface HoverDictGhostIconButton : NSButton
@property (nonatomic, assign) BOOL dangerHover;
@property (nonatomic, assign) BOOL activeTint;
@property (nonatomic, assign) BOOL hovered;
@property (nonatomic, assign) CGFloat hoverCornerRadius;
- (void)refreshAppearance;
@end

@implementation HoverDictGhostIconButton {
    NSTrackingArea* _trackArea;
}
- (instancetype)initWithFrame:(NSRect)frame {
    if ((self = [super initWithFrame:frame])) {
        self.bordered = NO;
        self.bezelStyle = NSBezelStyleRegularSquare;
        self.imagePosition = NSImageOnly;
        self.wantsLayer = YES;
        self.hoverCornerRadius = 6.0;
        self.layer.cornerRadius = self.hoverCornerRadius;
        self.layer.masksToBounds = YES;
    }
    return self;
}
- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_trackArea) [self removeTrackingArea:_trackArea];
    _trackArea = [[NSTrackingArea alloc] initWithRect:self.bounds
                                              options:(NSTrackingMouseEnteredAndExited | NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect)
                                                owner:self
                                             userInfo:nil];
    [self addTrackingArea:_trackArea];
}
- (void)mouseEntered:(NSEvent*)event {
    (void)event;
    self.hovered = YES;
    [self refreshAppearance];
}
- (void)mouseExited:(NSEvent*)event {
    (void)event;
    self.hovered = NO;
    [self refreshAppearance];
}
- (void)resetCursorRects {
    [super resetCursorRects];
    [self addCursorRect:self.bounds cursor:[NSCursor pointingHandCursor]];
}
- (void)refreshAppearance {
    if (!self.layer) return;
    self.layer.cornerRadius = self.hoverCornerRadius;
    if (self.dangerHover) {
        if (self.hovered) {
            self.layer.backgroundColor = [[NSColor systemRedColor] colorWithAlphaComponent:0.18].CGColor;
            self.contentTintColor = [NSColor systemRedColor];
        } else {
            self.layer.backgroundColor = [NSColor clearColor].CGColor;
            self.contentTintColor = [NSColor secondaryLabelColor];
        }
        return;
    }
    if (self.activeTint) {
        self.layer.backgroundColor = [[NSColor controlAccentColor] colorWithAlphaComponent:0.16].CGColor;
        self.contentTintColor = [NSColor controlAccentColor];
    } else if (self.hovered) {
        self.layer.backgroundColor = [[NSColor labelColor] colorWithAlphaComponent:0.08].CGColor;
        self.contentTintColor = [NSColor controlAccentColor];
    } else {
        self.layer.backgroundColor = [NSColor clearColor].CGColor;
        self.contentTintColor = [NSColor secondaryLabelColor];
    }
}
- (void)viewDidChangeEffectiveAppearance {
    [super viewDidChangeEffectiveAppearance];
    [self refreshAppearance];
}
@end

struct MacHistoryPillEntry {
    uint64_t id = 0;
    NSString* title = nil;
    CGFloat x = 0.0;
    CGFloat width = 0.0;
};

// Unified single-view horizontal sliding history pill rail:
// - Single authoritative hover index makes multi-pill stuck hover / stuck X mathematically impossible.
// - Tiny hover delay (~260ms) + smooth fade-in reveals the trailing circular X button without moving pill text,
//   so quick clicks anywhere on a pill reliably select it and never accidentally delete it.
// - Supports trackpad two-finger swipe, mouse wheel horizontal slide, click-and-drag panning, and soft edge fades.
@interface HoverDictHistoryRailView : NSView
@property (nonatomic, assign) uint64_t selectedId;
@property (nonatomic, copy) NSString* removeMenuTitle;
@property (nonatomic, copy) NSString* clearMenuTitle;
@property (nonatomic, copy) void (^onSelect)(uint64_t entryId);
@property (nonatomic, copy) void (^onDelete)(uint64_t entryId);
@property (nonatomic, copy) void (^onClearAll)(void);
- (void)setPills:(std::vector<MacHistoryPillEntry>)pills scrollToStart:(BOOL)scrollToStart;
- (void)setSelectedEntryId:(uint64_t)entryId;
- (void)clearHover;
- (void)syncHoverFromCursor;
- (void)updateEdgeFadeMask;
@end

@implementation HoverDictHistoryRailView {
    std::vector<MacHistoryPillEntry> _pills;
    CGFloat _totalContentW;
    CGFloat _scrollX;
    CGFloat _maxScrollX;

    int _hoveredIdx;
    uint64_t _hoveredEntryId;
    BOOL _deleteRevealed;
    BOOL _deleteHovered;
    CGFloat _deleteAlpha;

    NSTimer* _revealDelayTimer;
    hoverdict::macui::MacDisplayFramePacer _fadePacer;
    CFTimeInterval _fadeStartTime;

    BOOL _mouseDownActive;
    BOOL _didDrag;
    NSPoint _downPt;
    CGFloat _downScrollX;
    uint64_t _downEntryId;
    BOOL _downOnDelete;
    uint64_t _contextMenuEntryId;

    NSTrackingArea* _trackArea;
    CAGradientLayer* _maskLayer;
}

- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)event { (void)event; return YES; }

- (instancetype)initWithFrame:(NSRect)frame {
    if ((self = [super initWithFrame:frame])) {
        _hoveredIdx = -1;
        _hoveredEntryId = 0;
        _totalContentW = 0.0;
        _scrollX = 0.0;
        _maxScrollX = 0.0;
        self.wantsLayer = YES;
        _maskLayer = [CAGradientLayer layer];
        _maskLayer.startPoint = CGPointMake(0.0, 0.5);
        _maskLayer.endPoint = CGPointMake(1.0, 0.5);
    }
    return self;
}

- (void)dealloc {
    [self cancelTimers];
}

- (void)viewWillMoveToWindow:(NSWindow*)newWindow {
    [super viewWillMoveToWindow:newWindow];
    if (!newWindow) [self clearHover];
}

- (void)cancelTimers {
    if (_revealDelayTimer) {
        [_revealDelayTimer invalidate];
        _revealDelayTimer = nil;
    }
    _fadePacer.stop();
}

- (CGRect)pillRectAtIndex:(int)idx {
    if (idx < 0 || static_cast<size_t>(idx) >= _pills.size()) return CGRectZero;
    const auto& p = _pills[static_cast<size_t>(idx)];
    return CGRectMake(p.x - _scrollX, 2.0, p.width, 28.0);
}

- (CGRect)deleteRectForPillRect:(CGRect)pillR {
    return CGRectMake(CGRectGetMaxX(pillR) - 22.0, CGRectGetMinY(pillR) + 5.0, 18.0, 18.0);
}

- (void)hitTestPoint:(NSPoint)pt pillIdx:(int*)outIdx onDelete:(BOOL*)outDel {
    *outIdx = -1;
    *outDel = NO;
    if (!NSPointInRect(pt, self.bounds)) return;
    CGPoint cgp = NSPointToCGPoint(pt);
    for (int i = 0; i < static_cast<int>(_pills.size()); ++i) {
        CGRect r = [self pillRectAtIndex:i];
        if (CGRectGetMaxX(r) < 0.0) continue;
        if (CGRectGetMinX(r) > self.bounds.size.width) break;
        if (CGRectContainsPoint(r, cgp)) {
            *outIdx = i;
            if (_deleteRevealed && _hoveredIdx == i && _hoveredEntryId == _pills[static_cast<size_t>(i)].id) {
                *outDel = CGRectContainsPoint([self deleteRectForPillRect:r], cgp);
            }
            return;
        }
    }
}

- (void)reclampScroll {
    CGFloat viewW = std::max<CGFloat>(1.0, self.bounds.size.width);
    _maxScrollX = std::max<CGFloat>(0.0, _totalContentW - viewW);
    _scrollX = std::clamp<CGFloat>(_scrollX, 0.0, _maxScrollX);
    [self updateEdgeFadeMask];
}

- (void)layout {
    [super layout];
    [self reclampScroll];
}

- (void)setFrameSize:(NSSize)newSize {
    [super setFrameSize:newSize];
    [self reclampScroll];
}

- (void)updateEdgeFadeMask {
    if (!self.layer) return;
    CGFloat viewW = self.bounds.size.width;
    BOOL fadeLeft = (_scrollX > 2.0);
    BOOL fadeRight = (_totalContentW > viewW + 2.0) && (_scrollX + viewW < _totalContentW - 2.0);
    if (!fadeLeft && !fadeRight) {
        self.layer.mask = nil;
        return;
    }
    _maskLayer.frame = self.bounds;
    CGFloat lFrac = fadeLeft ? std::min<CGFloat>(0.10, 20.0 / std::max<CGFloat>(1.0, viewW)) : 0.0;
    CGFloat rFrac = fadeRight ? std::min<CGFloat>(0.12, 26.0 / std::max<CGFloat>(1.0, viewW)) : 0.0;
    id clearCol = (id)[NSColor clearColor].CGColor;
    id opaqueCol = (id)[NSColor blackColor].CGColor;
    _maskLayer.colors = @[
        fadeLeft ? clearCol : opaqueCol,
        opaqueCol,
        opaqueCol,
        fadeRight ? clearCol : opaqueCol,
    ];
    _maskLayer.locations = @[ @(0.0), @(lFrac), @(1.0 - rFrac), @(1.0) ];
    self.layer.mask = _maskLayer;
}

- (void)setPills:(std::vector<MacHistoryPillEntry>)pills scrollToStart:(BOOL)scrollToStart {
    uint64_t prevHoverId = _hoveredEntryId;
    BOOL prevRevealed = _deleteRevealed;

    _pills = std::move(pills);
    CGFloat x = 1.0;
    constexpr CGFloat kGap = 7.0;
    NSFont* measureFont = hoverdict::macui::uiFont(12.0, NSFontWeightMedium);
    for (auto& p : _pills) {
        NSSize sz = [p.title sizeWithAttributes:@{ NSFontAttributeName : measureFont }];
        p.width = std::clamp<CGFloat>(std::ceil(sz.width) + 28.0, 52.0, 188.0);
        p.x = x;
        x += p.width + kGap;
    }
    _totalContentW = _pills.empty() ? 0.0 : std::max<CGFloat>(1.0, x - kGap + 1.0);
    if (scrollToStart) _scrollX = 0.0;
    [self reclampScroll];

    // Preserve reveal state ONLY if the exact same pill remains under the cursor; otherwise reset cleanly.
    [self cancelTimers];
    _hoveredIdx = -1;
    _hoveredEntryId = 0;
    _deleteRevealed = NO;
    _deleteHovered = NO;
    _deleteAlpha = 0.0;
    self.toolTip = nil;

    if (self.window && self.window.isVisible) {
        NSPoint pt = [self convertPoint:self.window.mouseLocationOutsideOfEventStream fromView:nil];
        int idx = -1;
        BOOL onDel = NO;
        [self hitTestPoint:pt pillIdx:&idx onDelete:&onDel];
        if (idx >= 0) {
            uint64_t curId = _pills[static_cast<size_t>(idx)].id;
            _hoveredIdx = idx;
            _hoveredEntryId = curId;
            if (curId == prevHoverId && prevRevealed) {
                _deleteRevealed = YES;
                _deleteAlpha = 1.0;
                CGRect r = [self pillRectAtIndex:idx];
                _deleteHovered = CGRectContainsPoint([self deleteRectForPillRect:r], NSPointToCGPoint(pt));
            } else {
                [self scheduleDeleteRevealForEntryId:curId];
            }
        }
    }
    [self setNeedsDisplay:YES];
}

- (void)setSelectedEntryId:(uint64_t)entryId {
    if (_selectedId != entryId) {
        _selectedId = entryId;
        [self setNeedsDisplay:YES];
    }
}

- (void)scheduleDeleteRevealForEntryId:(uint64_t)targetId {
    [self cancelTimers];
    __weak HoverDictHistoryRailView* weakSelf = self;
    _revealDelayTimer = [NSTimer scheduledTimerWithTimeInterval:0.26 repeats:NO block:^(NSTimer* /*t*/) {
        HoverDictHistoryRailView* s = weakSelf;
        if (!s) return;
        s->_revealDelayTimer = nil;
        if (s->_mouseDownActive || s->_didDrag || !s.window || !s.window.isVisible) return;
        if (s->_hoveredIdx < 0 || s->_hoveredEntryId != targetId) return;
        // Re-verify cursor is genuinely still inside the same pill before revealing X.
        NSPoint pt = [s convertPoint:s.window.mouseLocationOutsideOfEventStream fromView:nil];
        int idx = -1;
        BOOL dummyDel = NO;
        [s hitTestPoint:pt pillIdx:&idx onDelete:&dummyDel];
        if (idx != s->_hoveredIdx || static_cast<size_t>(idx) >= s->_pills.size() ||
            s->_pills[static_cast<size_t>(idx)].id != targetId) {
            [s clearHover];
            return;
        }
        s->_deleteRevealed = YES;
        CGRect r = [s pillRectAtIndex:idx];
        s->_deleteHovered = CGRectContainsPoint([s deleteRectForPillRect:r], NSPointToCGPoint(pt));
        s->_fadeStartTime = CACurrentMediaTime();
        s->_deleteAlpha = 0.08;
        [s setNeedsDisplay:YES];

        s->_fadePacer.start(s.window, [weakSelf, targetId]() {
            HoverDictHistoryRailView* fs = weakSelf;
            if (!fs) return;
            if (!fs->_deleteRevealed || fs->_hoveredEntryId != targetId) {
                fs->_fadePacer.stop();
                return;
            }
            CGFloat elapsed = static_cast<CGFloat>(CACurrentMediaTime() - fs->_fadeStartTime);
            CGFloat t = std::clamp<CGFloat>(elapsed / 0.11, 0.0, 1.0);
            fs->_deleteAlpha = 1.0 - (1.0 - t) * (1.0 - t);
            [fs setNeedsDisplay:YES];
            if (t >= 1.0) {
                fs->_fadePacer.stop();
            }
        });
    }];
    [[NSRunLoop mainRunLoop] addTimer:_revealDelayTimer forMode:NSRunLoopCommonModes];
}

- (void)clearHover {
    [self cancelTimers];
    BOOL changed = (_hoveredIdx >= 0 || _hoveredEntryId != 0 || _deleteRevealed || _deleteHovered || _deleteAlpha > 0.0);
    _hoveredIdx = -1;
    _hoveredEntryId = 0;
    _deleteRevealed = NO;
    _deleteHovered = NO;
    _deleteAlpha = 0.0;
    if (self.toolTip != nil) self.toolTip = nil;
    if (changed) {
        [[NSCursor arrowCursor] set];
        [self setNeedsDisplay:YES];
    }
}

- (void)updateHoverAtPoint:(NSPoint)pt {
    if (_didDrag || !self.window || !self.window.isVisible) {
        [self clearHover];
        return;
    }
    int idx = -1;
    BOOL onDel = NO;
    [self hitTestPoint:pt pillIdx:&idx onDelete:&onDel];
    if (idx < 0) {
        [self clearHover];
        return;
    }
    uint64_t curId = _pills[static_cast<size_t>(idx)].id;
    if (idx != _hoveredIdx || curId != _hoveredEntryId) {
        [self cancelTimers];
        _hoveredIdx = idx;
        _hoveredEntryId = curId;
        _deleteRevealed = NO;
        _deleteHovered = NO;
        _deleteAlpha = 0.0;
        [[NSCursor pointingHandCursor] set];
        [self scheduleDeleteRevealForEntryId:curId];
        [self setNeedsDisplay:YES];
        return;
    }
    if (onDel != _deleteHovered) {
        _deleteHovered = onDel;
        [self setNeedsDisplay:YES];
    }
    [[NSCursor pointingHandCursor] set];
}

- (void)syncHoverFromCursor {
    if (!self.window || !self.window.isVisible) {
        [self clearHover];
        return;
    }
    NSPoint pt = [self convertPoint:self.window.mouseLocationOutsideOfEventStream fromView:nil];
    [self updateHoverAtPoint:pt];
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_trackArea) [self removeTrackingArea:_trackArea];
    _trackArea = [[NSTrackingArea alloc] initWithRect:self.bounds
                                              options:(NSTrackingMouseEnteredAndExited | NSTrackingMouseMoved | NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect)
                                                owner:self
                                             userInfo:nil];
    [self addTrackingArea:_trackArea];
}

- (void)mouseEntered:(NSEvent*)event {
    [self updateHoverAtPoint:[self convertPoint:event.locationInWindow fromView:nil]];
}

- (void)mouseMoved:(NSEvent*)event {
    [self updateHoverAtPoint:[self convertPoint:event.locationInWindow fromView:nil]];
}

- (void)mouseExited:(NSEvent*)event {
    (void)event;
    [self clearHover];
}

- (void)scrollWheel:(NSEvent*)event {
    if (_maxScrollX <= 0.5) {
        [super scrollWheel:event];
        return;
    }
    const CGFloat absX = std::fabs(event.scrollingDeltaX);
    const CGFloat absY = std::fabs(event.scrollingDeltaY);
    CGFloat delta = 0.0;
    if (absX >= absY * 0.75 && absX > 0.01) {
        delta = event.scrollingDeltaX * (event.hasPreciseScrollingDeltas ? 1.0 : 14.0);
    } else if (absY > 0.01) {
        delta = event.scrollingDeltaY * (event.hasPreciseScrollingDeltas ? 1.0 : 14.0);
    }
    if (std::fabs(delta) <= 0.01) return;

    CGFloat nextX = std::clamp<CGFloat>(_scrollX - delta, 0.0, _maxScrollX);
    if (std::fabs(nextX - _scrollX) > 0.1) {
        _scrollX = nextX;
        [self updateEdgeFadeMask];
        // Reset X reveal while actively scrolling so X doesn't chase moving pills.
        if (_deleteRevealed || _revealDelayTimer) {
            [self cancelTimers];
            _deleteRevealed = NO;
            _deleteHovered = NO;
            _deleteAlpha = 0.0;
        }
        [self syncHoverFromCursor];
        [self setNeedsDisplay:YES];
    }
}

- (void)mouseDown:(NSEvent*)event {
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    int idx = -1;
    BOOL onDel = NO;
    [self hitTestPoint:pt pillIdx:&idx onDelete:&onDel];
    _mouseDownActive = YES;
    _didDrag = NO;
    _downPt = pt;
    _downScrollX = _scrollX;
    _downEntryId = (idx >= 0) ? _pills[static_cast<size_t>(idx)].id : 0;
    _downOnDelete = (idx >= 0) && onDel;
}

- (void)mouseDragged:(NSEvent*)event {
    if (!_mouseDownActive || _downOnDelete || _maxScrollX <= 0.5) return;
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    CGFloat dx = pt.x - _downPt.x;
    if (!_didDrag && std::fabs(dx) > 4.5) {
        _didDrag = YES;
        [self clearHover];
    }
    if (_didDrag) {
        _scrollX = std::clamp<CGFloat>(_downScrollX - dx, 0.0, _maxScrollX);
        [self updateEdgeFadeMask];
        [self setNeedsDisplay:YES];
    }
}

- (void)mouseUp:(NSEvent*)event {
    const BOOL wasDrag = _didDrag;
    const uint64_t downId = _downEntryId;
    const BOOL downDel = _downOnDelete;
    _mouseDownActive = NO;
    _didDrag = NO;
    _downEntryId = 0;
    _downOnDelete = NO;

    if (wasDrag) {
        [self syncHoverFromCursor];
        return;
    }
    if (downId == 0) return;

    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    int idx = -1;
    BOOL onDel = NO;
    [self hitTestPoint:pt pillIdx:&idx onDelete:&onDel];
    if (idx < 0 || _pills[static_cast<size_t>(idx)].id != downId) {
        [self syncHoverFromCursor];
        return;
    }

    if (downDel && onDel) {
        [self clearHover];
        if (self.onDelete) self.onDelete(downId);
    } else if (!downDel) {
        if (self.onSelect) self.onSelect(downId);
    }
}

- (NSMenu*)menuForEvent:(NSEvent*)event {
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    int idx = -1;
    BOOL onDel = NO;
    [self hitTestPoint:pt pillIdx:&idx onDelete:&onDel];
    if (idx < 0) return nil;
    _contextMenuEntryId = _pills[static_cast<size_t>(idx)].id;
    NSMenu* m = [[NSMenu alloc] initWithTitle:@""];
    NSMenuItem* rm = [[NSMenuItem alloc] initWithTitle:(self.removeMenuTitle ?: @"Remove")
                                                action:@selector(onMenuRemove:)
                                         keyEquivalent:@""];
    rm.target = self;
    [m addItem:rm];
    [m addItem:[NSMenuItem separatorItem]];
    NSMenuItem* clr = [[NSMenuItem alloc] initWithTitle:(self.clearMenuTitle ?: @"Clear")
                                                 action:@selector(onMenuClear:)
                                          keyEquivalent:@""];
    clr.target = self;
    [m addItem:clr];
    return m;
}

- (void)onMenuRemove:(id)sender {
    (void)sender;
    if (_contextMenuEntryId != 0 && self.onDelete) self.onDelete(_contextMenuEntryId);
}

- (void)onMenuClear:(id)sender {
    (void)sender;
    if (self.onClearAll) self.onClearAll();
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    CGContextRef ctx = [NSGraphicsContext currentContext].CGContext;
    if (!ctx || _pills.empty()) return;

    const BOOL dark = hoverdict::macui::isDarkAppearance(self.effectiveAppearance);
    const auto pal = hoverdict::ui::getThemePalette(dark);
    const CGFloat viewW = self.bounds.size.width;

    for (int i = 0; i < static_cast<int>(_pills.size()); ++i) {
        const auto& p = _pills[static_cast<size_t>(i)];
        CGRect rFull = [self pillRectAtIndex:i];
        if (CGRectGetMaxX(rFull) < -2.0) continue;
        if (CGRectGetMinX(rFull) > viewW + 2.0) break;

        const BOOL selected = (p.id == _selectedId);
        const BOOL hovered = (i == _hoveredIdx && p.id == _hoveredEntryId);
        const BOOL showDel = hovered && _deleteRevealed && _deleteAlpha > 0.01;

        CGRect r = CGRectInset(rFull, 0.5, 0.5);
        CGFloat rad = r.size.height * 0.5;

        hoverdict::ui::RgbaColor fill = selected ? pal.accentSoft
            : (hovered ? (dark ? hoverdict::ui::RgbaColor(1.0f, 1.0f, 1.0f, 0.11f)
                               : hoverdict::ui::RgbaColor(0.0f, 0.0f, 0.0f, 0.065f))
                       : (dark ? hoverdict::ui::RgbaColor(1.0f, 1.0f, 1.0f, 0.06f)
                               : hoverdict::ui::RgbaColor(1.0f, 1.0f, 1.0f, 0.78f)));
        hoverdict::ui::RgbaColor border = selected ? pal.accentBorder
            : (hovered ? pal.accentBorder.withAlpha(0.75f)
                       : (dark ? hoverdict::ui::RgbaColor(1.0f, 1.0f, 1.0f, 0.12f)
                               : hoverdict::ui::RgbaColor(0.0f, 0.0f, 0.0f, 0.10f)));

        hoverdict::macui::fillRoundedRect(ctx, r, rad, fill);
        hoverdict::macui::strokeRoundedRect(ctx, r, rad, 0.85, border);

        // Keep pill text perfectly centered and rock-steady (ZERO horizontal jump when X fades in!)
        NSFont* font = hoverdict::macui::uiFont(12.0, selected ? NSFontWeightSemibold : NSFontWeightMedium);
        NSColor* fg = selected ? hoverdict::macui::toNsColor(pal.accentText)
                               : (hovered ? hoverdict::macui::toNsColor(pal.textPrimary)
                                          : hoverdict::macui::toNsColor(pal.textSecondary));
        NSMutableParagraphStyle* ps = [[NSMutableParagraphStyle alloc] init];
        ps.lineBreakMode = NSLineBreakByTruncatingTail;
        ps.alignment = NSTextAlignmentCenter;

        CGFloat textW = std::max<CGFloat>(16.0, rFull.size.width - 24.0);
        NSDictionary* attrs = @{
            NSFontAttributeName : font,
            NSForegroundColorAttributeName : fg,
            NSParagraphStyleAttributeName : ps,
        };
        NSSize measured = [p.title sizeWithAttributes:@{ NSFontAttributeName : font }];
        CGFloat ty = rFull.origin.y + (rFull.size.height - std::ceil(measured.height)) * 0.5 - 0.5;
        NSRect textRect = NSMakeRect(rFull.origin.x + 12.0, ty, textW, std::ceil(measured.height) + 2.0);

        if (showDel) {
            // Softly dissolve only the trailing text pixels behind the circular X button via transparency layer.
            CGContextSaveGState(ctx);
            CGContextBeginTransparencyLayerWithRect(ctx, rFull, nullptr);
            [p.title drawInRect:textRect withAttributes:attrs];

            CGRect delR = [self deleteRectForPillRect:rFull];
            CGFloat fadeStartX = std::max<CGFloat>(rFull.origin.x + 8.0, CGRectGetMinX(delR) - 10.0);
            CGFloat fadeEndX = CGRectGetMinX(delR) + 2.0;
            CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
            CGFloat comps[8] = { 0, 0, 0, 0.0, 0, 0, 0, _deleteAlpha };
            CGFloat locs[2] = { 0.0, 1.0 };
            CGGradientRef grad = CGGradientCreateWithColorComponents(cs, comps, locs, 2);
            CGContextSetBlendMode(ctx, kCGBlendModeDestinationOut);
            CGContextClipToRect(ctx, CGRectMake(fadeStartX, rFull.origin.y, CGRectGetMaxX(rFull) - fadeStartX, rFull.size.height));
            CGContextDrawLinearGradient(ctx, grad,
                                        CGPointMake(fadeStartX, CGRectGetMidY(rFull)),
                                        CGPointMake(fadeEndX, CGRectGetMidY(rFull)),
                                        kCGGradientDrawsAfterEndLocation);
            CGGradientRelease(grad);
            CGColorSpaceRelease(cs);
            CGContextEndTransparencyLayer(ctx);
            CGContextRestoreGState(ctx);

            // Draw the trailing circular X button with smooth reveal alpha
            float alphaF = static_cast<float>(_deleteAlpha);
            hoverdict::ui::RgbaColor discCol = _deleteHovered
                ? pal.dangerSoft
                : (dark ? hoverdict::ui::RgbaColor(1.0f, 1.0f, 1.0f, 0.14f)
                        : hoverdict::ui::RgbaColor(0.0f, 0.0f, 0.0f, 0.085f));
            hoverdict::macui::fillRoundedRect(ctx, delR, delR.size.height * 0.5, discCol, alphaF);

            const auto& xCol = _deleteHovered ? pal.danger : pal.textMuted;
            CGFloat cx = CGRectGetMidX(delR);
            CGFloat cy = CGRectGetMidY(delR);
            CGContextSaveGState(ctx);
            CGContextSetRGBStrokeColor(ctx, xCol.r, xCol.g, xCol.b, xCol.a * alphaF);
            CGContextSetLineWidth(ctx, 1.35);
            CGContextSetLineCap(ctx, kCGLineCapRound);
            CGContextMoveToPoint(ctx, cx - 3.0, cy - 3.0);
            CGContextAddLineToPoint(ctx, cx + 3.0, cy + 3.0);
            CGContextMoveToPoint(ctx, cx + 3.0, cy - 3.0);
            CGContextAddLineToPoint(ctx, cx - 3.0, cy + 3.0);
            CGContextStrokePath(ctx);
            CGContextRestoreGState(ctx);
        } else {
            [p.title drawInRect:textRect withAttributes:attrs];
        }
    }
}
@end

// Interactive bilingual sentence card with editorial highlights, hover alignment, click-to-speak & merged inline speaker.
@interface HoverDictMainSentenceView : NSView
@property (nonatomic, assign) BOOL isDark;
@property (nonatomic, assign) BOOL sentencePulsing;
@property (nonatomic, assign) BOOL showCopyAction;
@property (nonatomic, assign) BOOL copiedFeedback;
@property (nonatomic, copy) void (^onSpeakSentence)(void);
@property (nonatomic, copy) void (^onSpeakWord)(const std::string& word, bool isTranslation);
@property (nonatomic, copy) void (^onCopy)(void);
- (void)configureWithSentence:(const hoverdict::HighlightedText&)src
                  translation:(const hoverdict::HighlightedText&)tr
                   alignments:(const std::vector<hoverdict::WordAlignment>&)alignments
                         dark:(BOOL)dark;
@end

@implementation HoverDictMainSentenceView {
    hoverdict::HighlightedText _src;
    hoverdict::HighlightedText _tr;
    std::vector<hoverdict::WordAlignment> _alignments;
    hoverdict::MainTextBoxLayout _laySrc;
    hoverdict::MainTextBoxLayout _layTr;
    std::vector<NSRange> _srcHl;
    std::vector<NSRange> _trHl;
    std::vector<hoverdict::MainAlignRange> _alignRanges;
    CGFloat _builtWidth;
    CGFloat _srcY;
    CGFloat _trY;
    CGFloat _totalH;
    CGRect _speakerRect;
    CGRect _copyRect;
    BOOL _hoverSpeaker;
    BOOL _hoverCopy;
    int _hoverAlignIdx;
    int _hoverFallbackSide;
    NSRange _hoverFallbackRange;
    std::string _hoverSpeakText;
    BOOL _hoverSpeakIsTranslation;
    NSPoint _lastMovePt;
    BOOL _hasLastMovePt;
    NSTrackingArea* _trackArea;
}

- (BOOL)isFlipped { return YES; }

- (instancetype)initWithFrame:(NSRect)frame {
    if ((self = [super initWithFrame:frame])) {
        _builtWidth = 0.0;
        _totalH = 44.0;
        _hoverAlignIdx = -1;
        _hoverFallbackSide = 0;
        _hoverFallbackRange = NSMakeRange(NSNotFound, 0);
    }
    return self;
}

- (void)configureWithSentence:(const hoverdict::HighlightedText&)src
                  translation:(const hoverdict::HighlightedText&)tr
                   alignments:(const std::vector<hoverdict::WordAlignment>&)alignments
                         dark:(BOOL)dark {
    _src = src;
    _tr = tr;
    _alignments = alignments;
    self.isDark = dark;
    _builtWidth = 0.0;
    _hoverAlignIdx = -1;
    _hoverFallbackSide = 0;
    _hoverFallbackRange = NSMakeRange(NSNotFound, 0);
    _hoverSpeakText.clear();
    _hoverSpeakIsTranslation = NO;
    [self rebuildLayoutForWidth:(self.bounds.size.width > 40.0 ? self.bounds.size.width : 640.0)];
    [self invalidateIntrinsicContentSize];
    [self setNeedsDisplay:YES];
}

- (void)rebuildLayoutForWidth:(CGFloat)w {
    if (w < 60.0) w = 640.0;
    if (std::fabs(w - _builtWidth) < 0.5 && (_laySrc.valid() || _layTr.valid())) return;
    _builtWidth = w;

    const auto pal = hoverdict::ui::getThemePalette(self.isDark);
    constexpr CGFloat kPadX = 14.0;
    constexpr CGFloat kPadY = 12.0;
    CGFloat y = kPadY;
    _speakerRect = CGRectZero;
    _copyRect = CGRectZero;
    _laySrc.clear();
    _layTr.clear();
    _srcHl.clear();
    _trHl.clear();
    _alignRanges.clear();

    const bool hasSrc = !_src.text.empty();
    const bool hasTr = !_tr.text.empty();
    CGFloat rightToolsW = 0.0;
    if (hasSrc) rightToolsW += 26.0;
    if (self.showCopyAction) rightToolsW += 26.0;

    if (hasSrc) {
        _srcY = y;
        CGFloat srcW = std::max<CGFloat>(100.0, w - kPadX * 2.0 - rightToolsW - 4.0);
        _laySrc.build(_src.text, hoverdict::macui::uiFont(14.0, NSFontWeightRegular),
                      hoverdict::macui::toNsColor(pal.textPrimary), srcW, 3.6);
        _srcHl = _laySrc.rangesFromUtf8Spans(_src.highlights);

        CGFloat rx = w - kPadX;
        if (self.showCopyAction) {
            _copyRect = CGRectMake(rx - 22.0, y - 1.0, 22.0, 22.0);
            rx -= 26.0;
        }
        _speakerRect = CGRectMake(rx - 22.0, y - 1.0, 22.0, 22.0);
        y += std::max<CGFloat>(22.0, _laySrc.size.height);
    }

    if (hasTr) {
        if (hasSrc) y += 8.0;
        _trY = y;
        CGFloat trW = std::max<CGFloat>(100.0, w - kPadX * 2.0 - (!hasSrc && self.showCopyAction ? 28.0 : 0.0));
        _layTr.build(_tr.text, hoverdict::macui::uiFont(14.0, NSFontWeightRegular),
                     hoverdict::macui::toNsColor(pal.textSecondary), trW, 3.8);
        _trHl = _layTr.rangesFromUtf8Spans(_tr.highlights);
        if (!hasSrc && self.showCopyAction) {
            _copyRect = CGRectMake(w - kPadX - 22.0, y - 1.0, 22.0, 22.0);
        }
        y += std::max<CGFloat>(20.0, _layTr.size.height);
    }

    if (hasSrc && hasTr && !_alignments.empty()) {
        for (const auto& al : _alignments) {
            hoverdict::MainAlignRange rar;
            rar.srcRanges = _laySrc.rangesFromUtf8Spans(al.sourceSpans);
            rar.trRanges = _layTr.rangesFromUtf8Spans(al.translationSpans);
            if (rar.srcRanges.empty() || rar.trRanges.empty()) continue;
            if (!al.sourceSpans.empty() && al.sourceSpans.front().start < _src.text.size()) {
                const auto& sp = al.sourceSpans.front();
                rar.srcSpeakText = _src.text.substr(sp.start, std::min(sp.length, _src.text.size() - sp.start));
            }
            if (!al.translationSpans.empty() && al.translationSpans.front().start < _tr.text.size()) {
                const auto& sp = al.translationSpans.front();
                rar.trSpeakText = _tr.text.substr(sp.start, std::min(sp.length, _tr.text.size() - sp.start));
            }
            _alignRanges.push_back(std::move(rar));
        }
    }

    _totalH = y + kPadY;
}

- (NSSize)intrinsicContentSize {
    if (self.bounds.size.width > 40.0) {
        [self rebuildLayoutForWidth:self.bounds.size.width];
    }
    return NSMakeSize(NSViewNoIntrinsicMetric, std::max<CGFloat>(40.0, _totalH));
}

- (void)setFrameSize:(NSSize)newSize {
    BOOL widthChanged = std::fabs(newSize.width - self.frame.size.width) > 0.5;
    [super setFrameSize:newSize];
    if (widthChanged && newSize.width > 40.0) {
        [self rebuildLayoutForWidth:newSize.width];
        [self invalidateIntrinsicContentSize];
        [self setNeedsDisplay:YES];
    }
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_trackArea) [self removeTrackingArea:_trackArea];
    _trackArea = [[NSTrackingArea alloc] initWithRect:self.bounds
                                              options:(NSTrackingMouseEnteredAndExited | NSTrackingMouseMoved | NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect)
                                                owner:self
                                             userInfo:nil];
    [self addTrackingArea:_trackArea];
}

- (void)updateHoverAt:(NSPoint)pt {
    BOOL nextSpk = !CGRectIsEmpty(_speakerRect) && CGRectContainsPoint(_speakerRect, NSPointToCGPoint(pt));
    BOOL nextCopy = !CGRectIsEmpty(_copyRect) && CGRectContainsPoint(_copyRect, NSPointToCGPoint(pt));
    int nextAlign = -1;
    int nextFbSide = 0;
    NSRange nextFbRange = NSMakeRange(NSNotFound, 0);
    std::string nextSpeak;
    BOOL nextIsTr = NO;

    if (!nextSpk && !nextCopy) {
        constexpr CGFloat kPadX = 14.0;
        auto probeSide = [&](const hoverdict::MainTextBoxLayout& lay, CGFloat originY, int side) {
            int idx = lay.hitTestCharIndex(pt, NSMakePoint(kPadX, originY));
            if (idx < 0) return false;
            NSUInteger uIdx = static_cast<NSUInteger>(idx);
            int bestIdx = -1;
            NSUInteger bestLen = NSUIntegerMax;
            for (size_t i = 0; i < _alignRanges.size(); ++i) {
                const auto& ranges = (side == 1) ? _alignRanges[i].srcRanges : _alignRanges[i].trRanges;
                bool hit = false;
                NSUInteger totalLen = 0;
                for (const auto& r : ranges) {
                    totalLen += r.length;
                    if (uIdx >= r.location && uIdx < NSMaxRange(r)) hit = true;
                }
                if (hit && totalLen < bestLen) {
                    bestLen = totalLen;
                    bestIdx = static_cast<int>(i);
                }
            }
            if (bestIdx >= 0) {
                nextAlign = bestIdx;
                nextSpeak = (side == 1) ? _alignRanges[static_cast<size_t>(bestIdx)].srcSpeakText
                                        : _alignRanges[static_cast<size_t>(bestIdx)].trSpeakText;
                nextIsTr = (side == 2) ? YES : NO;
                return true;
            }
            std::string tok = hoverdict::extractTokenAroundIndex(lay.nsText, idx);
            if (!tok.empty()) {
                nextFbSide = side;
                NSRange found = [lay.nsText rangeOfString:hoverdict::macui::nsFromUtf8(tok)
                                                  options:0
                                                    range:NSMakeRange(uIdx > 24 ? uIdx - 24 : 0,
                                                                      std::min<NSUInteger>(lay.nsText.length - (uIdx > 24 ? uIdx - 24 : 0), 48))];
                nextFbRange = found;
                nextSpeak = std::move(tok);
                nextIsTr = (side == 2) ? YES : NO;
                return true;
            }
            return false;
        };
        if (!probeSide(_laySrc, _srcY, 1)) {
            probeSide(_layTr, _trY, 2);
        }
    }

    if (nextSpk != _hoverSpeaker || nextCopy != _hoverCopy || nextAlign != _hoverAlignIdx ||
        nextFbSide != _hoverFallbackSide || !NSEqualRanges(nextFbRange, _hoverFallbackRange)) {
        _hoverSpeaker = nextSpk;
        _hoverCopy = nextCopy;
        _hoverAlignIdx = nextAlign;
        _hoverFallbackSide = nextFbSide;
        _hoverFallbackRange = nextFbRange;
        _hoverSpeakText = std::move(nextSpeak);
        _hoverSpeakIsTranslation = nextIsTr;
        if (_hoverSpeaker || _hoverCopy || _hoverAlignIdx >= 0 || _hoverFallbackSide != 0) {
            [[NSCursor pointingHandCursor] set];
        } else {
            [[NSCursor arrowCursor] set];
        }
        [self setNeedsDisplay:YES];
    }
}

- (void)mouseMoved:(NSEvent*)event {
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    if (_hasLastMovePt && std::fabs(pt.x - _lastMovePt.x) < 0.5 && std::fabs(pt.y - _lastMovePt.y) < 0.5) {
        return;
    }
    _lastMovePt = pt;
    _hasLastMovePt = YES;
    [self updateHoverAt:pt];
}

- (void)mouseExited:(NSEvent*)event {
    (void)event;
    _hasLastMovePt = NO;
    if (_hoverSpeaker || _hoverCopy || _hoverAlignIdx >= 0 || _hoverFallbackSide != 0) {
        _hoverSpeaker = NO;
        _hoverCopy = NO;
        _hoverAlignIdx = -1;
        _hoverFallbackSide = 0;
        _hoverFallbackRange = NSMakeRange(NSNotFound, 0);
        _hoverSpeakText.clear();
        _hoverSpeakIsTranslation = NO;
        [[NSCursor arrowCursor] set];
        [self setNeedsDisplay:YES];
    }
}

- (void)mouseUp:(NSEvent*)event {
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    [self updateHoverAt:pt];
    if (_hoverSpeaker && self.onSpeakSentence) {
        self.onSpeakSentence();
    } else if (_hoverCopy && self.onCopy) {
        self.onCopy();
    } else if (!_hoverSpeakText.empty() && self.onSpeakWord) {
        self.onSpeakWord(_hoverSpeakText, _hoverSpeakIsTranslation ? true : false);
    }
}

- (void)viewDidChangeEffectiveAppearance {
    [super viewDidChangeEffectiveAppearance];
    BOOL nextDark = hoverdict::macui::isDarkAppearance(self.effectiveAppearance);
    if (nextDark != self.isDark) {
        self.isDark = nextDark;
        _builtWidth = 0.0;
        [self rebuildLayoutForWidth:self.bounds.size.width];
        [self setNeedsDisplay:YES];
    }
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    BOOL liveDark = hoverdict::macui::isDarkAppearance(self.effectiveAppearance);
    if (liveDark != self.isDark) {
        self.isDark = liveDark;
        _builtWidth = 0.0;
    }
    [self rebuildLayoutForWidth:self.bounds.size.width];
    CGContextRef ctx = [NSGraphicsContext currentContext].CGContext;
    if (!ctx) return;

    const auto pal = hoverdict::ui::getThemePalette(self.isDark);
    CGRect box = CGRectInset(NSRectToCGRect(self.bounds), 0.5, 0.5);
    hoverdict::macui::fillRoundedRect(ctx, box, hoverdict::ui::kRadiusInset, pal.insetBg);
    hoverdict::macui::strokeRoundedRect(ctx, box, hoverdict::ui::kRadiusInset, 1.0, pal.insetBorder);

    constexpr CGFloat kPadX = 14.0;
    const bool srcCjk = hoverdict::isCjkDominantUtf8(_src.text);
    const bool trCjk = hoverdict::isCjkDominantUtf8(_tr.text);

    if (_laySrc.valid()) {
        _laySrc.drawHighlights(ctx, NSMakePoint(kPadX, _srcY), _srcHl, pal.hlBg, pal.hlUnderline, srcCjk);
        if (_hoverAlignIdx >= 0 && static_cast<size_t>(_hoverAlignIdx) < _alignRanges.size()) {
            _laySrc.drawHighlights(ctx, NSMakePoint(kPadX, _srcY), _alignRanges[static_cast<size_t>(_hoverAlignIdx)].srcRanges,
                                   pal.hlHoverBg, pal.hlHoverUnderline, srcCjk);
        } else if (_hoverFallbackSide == 1 && _hoverFallbackRange.location != NSNotFound) {
            _laySrc.drawHighlights(ctx, NSMakePoint(kPadX, _srcY), { _hoverFallbackRange },
                                   pal.hlHoverBg.withAlpha(0.65f), pal.hlHoverUnderline.withAlpha(0.55f), srcCjk);
        }
        _laySrc.drawAt(NSMakePoint(kPadX, _srcY));
    }

    if (!CGRectIsEmpty(_speakerRect)) {
        hoverdict::macui::drawSpeakerIcon(ctx, _speakerRect, _hoverSpeaker, self.sentencePulsing, 0.0f, pal);
    }

    if (!CGRectIsEmpty(_copyRect)) {
        if (_hoverCopy || self.copiedFeedback) {
            hoverdict::macui::fillRoundedRect(ctx, _copyRect, 6.0,
                                              self.copiedFeedback ? pal.successSoft : pal.controlHover);
        }
        const CGFloat cx = CGRectGetMidX(_copyRect);
        const CGFloat cy = CGRectGetMidY(_copyRect);
        CGContextSaveGState(ctx);
        CGContextSetLineCap(ctx, kCGLineCapRound);
        CGContextSetLineJoin(ctx, kCGLineJoinRound);
        if (self.copiedFeedback) {
            const auto& col = pal.success;
            CGContextSetRGBStrokeColor(ctx, col.r, col.g, col.b, col.a);
            CGContextSetLineWidth(ctx, 1.6);
            CGContextBeginPath(ctx);
            CGContextMoveToPoint(ctx, cx - 4.0, cy + 0.2);
            CGContextAddLineToPoint(ctx, cx - 1.2, cy + 3.0);
            CGContextAddLineToPoint(ctx, cx + 4.2, cy - 3.0);
            CGContextStrokePath(ctx);
        } else {
            const auto& col = _hoverCopy ? pal.accentText : pal.textMuted;
            CGRect backR = CGRectMake(cx - 4.5, cy - 4.8, 6.4, 7.2);
            CGRect frontR = CGRectMake(cx - 1.6, cy - 2.0, 6.4, 7.2);
            hoverdict::macui::strokeRoundedRect(ctx, backR, 1.4, 1.2, col);
            hoverdict::macui::fillRoundedRect(ctx, frontR, 1.4, _hoverCopy ? pal.controlHover : pal.insetBg);
            hoverdict::macui::strokeRoundedRect(ctx, frontR, 1.4, 1.2, col);
        }
        CGContextRestoreGState(ctx);
    }

    if (_layTr.valid()) {
        _layTr.drawHighlights(ctx, NSMakePoint(kPadX, _trY), _trHl, pal.hlBg, pal.hlUnderline, trCjk);
        if (_hoverAlignIdx >= 0 && static_cast<size_t>(_hoverAlignIdx) < _alignRanges.size()) {
            _layTr.drawHighlights(ctx, NSMakePoint(kPadX, _trY), _alignRanges[static_cast<size_t>(_hoverAlignIdx)].trRanges,
                                  pal.hlHoverBg, pal.hlHoverUnderline, trCjk);
        } else if (_hoverFallbackSide == 2 && _hoverFallbackRange.location != NSNotFound) {
            _layTr.drawHighlights(ctx, NSMakePoint(kPadX, _trY), { _hoverFallbackRange },
                                  pal.hlHoverBg.withAlpha(0.65f), pal.hlHoverUnderline.withAlpha(0.55f), trCjk);
        }
        _layTr.drawAt(NSMakePoint(kPadX, _trY));
    }
}
@end

// ---------------------------------------------------------------------------
// Main Window Delegate & Impl
// ---------------------------------------------------------------------------

@interface HoverDictMainDelegate : NSObject <NSWindowDelegate, NSSearchFieldDelegate, NSToolbarDelegate>
@property (nonatomic, assign) hoverdict::MacMainWindow::Impl* owner;
- (void)onLookupAction:(id)sender;
- (void)onHoverToggleAction:(id)sender;
- (void)onLiveCaptionAction:(id)sender;
- (void)onSnipAction:(id)sender;
- (void)onSettingsAction:(id)sender;
- (void)onOnboardingAction:(id)sender;
- (void)onSpeakWordAction:(id)sender;
- (void)onCopyResultAction:(id)sender;
- (void)onLemmaAction:(id)sender;
- (void)onGenerateAiAction:(id)sender;
- (void)applicationDidHide:(NSNotification*)notification;
@end

namespace hoverdict {

struct MacMainWindow::Impl {
    NSWindow* window = nil;
    HoverDictMainDelegate* delegate = nil;
    bool open = false;

    // Unified Liquid Glass toolbar items
    NSToolbar* toolbar = nil;
    NSToolbarItem* hoverToggleItem = nil;
    NSToolbarItem* liveCaptionItem = nil;
    NSToolbarItem* snipItem = nil;
    NSToolbarItem* settingsItem = nil;
    bool liveCaptionActive = false;

    // Permissions / setup banner
    NSBox* bannerBox = nil;
    NSLayoutConstraint* bannerWidthConstraint = nil;
    NSImageView* bannerIcon = nil;
    NSTextField* bannerLabel = nil;
    NSButton* bannerActionBtn = nil;

    // Search bar
    NSSearchField* searchField = nil;
    NSButton* lookupBtn = nil;

    // Minimalist horizontal sliding history pill rail (auto-hides when history is empty)
    HoverDictHistoryRailView* historyRailView = nil;
    NSLayoutConstraint* historyRailWidthConstraint = nil;

    // Full-width unified detail card
    NSBox* resultCardBox = nil;
    NSScrollView* resultScroll = nil;
    HoverDictMainFlippedView* detailDocView = nil;
    NSStackView* detailStack = nil;

    // Dynamic inline controls inside current detail view
    HoverDictGhostIconButton* inlineWordSpeakBtn = nil;
    HoverDictGhostIconButton* inlineCopyBtn = nil;
    std::vector<HoverDictMainSentenceView*> activeSentenceViews;
    HoverDictMainSentenceView* speakingSentenceView = nil;

    // Bottom status bar
    NSImageView* statusDot = nil;
    NSTextField* statusLabel = nil;

    AppConfig cfg{};
    size_t totalDictEntries = 0;
    bool hasSystemDict = false;
    std::string aiStatusText;
    bool aiStatusReady = false;
    const LookupHistoryStore* history = nullptr;
    Callbacks cbs;

    uint64_t nextReqId = 1;
    uint64_t activeReqId = 0;
    uint64_t selectedHistoryId = 0;

    // Currently displayed detail state
    bool hasDisplay = false;
    bool displayIsSentence = false;
    std::string currentQuery;
    DictEntry currentDict;
    bool hasAi = false;
    AiExplainResult currentAi;
    bool aiLoading = false;
    LookupOrigin currentOrigin = LookupOrigin::ManualSearch;
    int currentLookupCount = 0;
    std::vector<LookupContextEntry> currentContexts;
    int64_t currentTimestampMs = 0;

    bool copiedFeedback = false;
    uint64_t copiedFeedbackToken = 0;
    SpeakerController speaker;

    std::string activeSourceLang() const {
        if (hasAi && !currentAi.sourceLang.empty()) return currentAi.sourceLang;
        for (const auto& ce : currentContexts) {
            if (ce.hasAi && !ce.ai.sourceLang.empty()) return ce.ai.sourceLang;
        }
        const std::string w = !currentDict.headword.empty() ? currentDict.headword : currentQuery;
        const std::string& sent = !currentAi.sentence.text.empty() ? currentAi.sentence.text : currentQuery;
        return inferContextualSourceLanguage(w, sent, currentDict.phonetic, cfg.sourceLanguages);
    }

    void applyThemeAppearance() {
        if (!window) return;
        macui::applyWindowAppearanceForTheme(window, cfg.theme);
    }

    void cleanupForHideOrMiniaturize(bool stopSpinners) {
        if (window) [window makeFirstResponder:nil];
        if (historyRailView) [historyRailView clearHover];
        if (stopSpinners && detailStack) stopProgressIndicatorsInView(detailStack);
    }

    void ensureWindow() {
        if (window) return;
        delegate = [[HoverDictMainDelegate alloc] init];
        delegate.owner = this;

        NSRect frame = NSMakeRect(0, 0, 780, 588);
        NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                  NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable |
                                  NSWindowStyleMaskFullSizeContentView;
        window = [[HoverDictStandardWindow alloc] initWithContentRect:frame styleMask:style backing:NSBackingStoreBuffered defer:NO];
        window.title = @"HoverDict";
        window.titleVisibility = NSWindowTitleHidden;
        window.titlebarAppearsTransparent = YES;
        window.toolbarStyle = NSWindowToolbarStyleUnifiedCompact;
        window.titlebarSeparatorStyle = NSTitlebarSeparatorStyleNone;
        window.minSize = NSMakeSize(620, 460);
        window.delegate = delegate;
        window.releasedWhenClosed = NO;
        [window center];
        [[NSNotificationCenter defaultCenter] addObserver:delegate
                                                 selector:@selector(applicationDidHide:)
                                                     name:NSApplicationDidHideNotification
                                                   object:NSApp];

        toolbar = [[NSToolbar alloc] initWithIdentifier:@"HoverDictMainToolbar"];
        toolbar.delegate = delegate;
        toolbar.displayMode = NSToolbarDisplayModeIconOnly;
        toolbar.allowsUserCustomization = NO;
        window.toolbar = toolbar;

        macui::installWindowBackdrop(window, NSVisualEffectMaterialUnderWindowBackground);

        NSView* root = window.contentView;
        NSStackView* mainStack = [[NSStackView alloc] init];
        mainStack.orientation = NSUserInterfaceLayoutOrientationVertical;
        mainStack.alignment = NSLayoutAttributeLeading;
        mainStack.distribution = NSStackViewDistributionFill;
        mainStack.spacing = 12.0;
        mainStack.edgeInsets = NSEdgeInsetsMake(8, 20, 12, 20);
        mainStack.translatesAutoresizingMaskIntoConstraints = NO;
        [root addSubview:mainStack];

        [NSLayoutConstraint activateConstraints:@[
            [mainStack.topAnchor constraintEqualToAnchor:root.safeAreaLayoutGuide.topAnchor],
            [mainStack.bottomAnchor constraintEqualToAnchor:root.bottomAnchor],
            [mainStack.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
            [mainStack.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],
        ]];

        // 1) Permissions / Setup Banner (hidden when all set)
        bannerBox = [[NSBox alloc] init];
        bannerBox.boxType = NSBoxCustom;
        bannerBox.titlePosition = NSNoTitle;
        bannerBox.cornerRadius = 12.0;
        bannerBox.borderWidth = 0.75;
        bannerBox.contentViewMargins = NSMakeSize(14, 10);
        bannerBox.translatesAutoresizingMaskIntoConstraints = NO;

        NSStackView* bannerRow = [[NSStackView alloc] init];
        bannerRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        bannerRow.alignment = NSLayoutAttributeCenterY;
        bannerRow.spacing = 10.0;
        bannerRow.translatesAutoresizingMaskIntoConstraints = NO;

        bannerIcon = [[NSImageView alloc] init];
        bannerIcon.translatesAutoresizingMaskIntoConstraints = NO;
        [bannerIcon.widthAnchor constraintEqualToConstant:18.0].active = YES;
        [bannerIcon.heightAnchor constraintEqualToConstant:18.0].active = YES;

        bannerLabel = [NSTextField wrappingLabelWithString:@""];
        bannerLabel.font = macui::uiFont(12.5, NSFontWeightMedium);
        bannerLabel.textColor = [NSColor labelColor];
        [bannerLabel setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
        [bannerLabel setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];

        bannerActionBtn = [NSButton buttonWithTitle:@"" target:delegate action:@selector(onOnboardingAction:)];
        macui::styleGlassButton(bannerActionBtn, true);

        [bannerRow addArrangedSubview:bannerIcon];
        [bannerRow addArrangedSubview:bannerLabel];
        [bannerRow addArrangedSubview:bannerActionBtn];
        [bannerBox.contentView addSubview:bannerRow];
        [NSLayoutConstraint activateConstraints:@[
            [bannerRow.topAnchor constraintEqualToAnchor:bannerBox.contentView.topAnchor],
            [bannerRow.bottomAnchor constraintEqualToAnchor:bannerBox.contentView.bottomAnchor],
            [bannerRow.leadingAnchor constraintEqualToAnchor:bannerBox.contentView.leadingAnchor],
            [bannerRow.trailingAnchor constraintEqualToAnchor:bannerBox.contentView.trailingAnchor],
        ]];
        [mainStack addArrangedSubview:bannerBox];
        bannerWidthConstraint = [bannerBox.widthAnchor constraintEqualToAnchor:mainStack.widthAnchor constant:-40.0];
        bannerWidthConstraint.active = YES;

        // 2) Search & Translate Bar
        NSStackView* searchRow = [[NSStackView alloc] init];
        searchRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        searchRow.alignment = NSLayoutAttributeCenterY;
        searchRow.spacing = 10.0;
        searchRow.translatesAutoresizingMaskIntoConstraints = NO;

        searchField = [[NSSearchField alloc] init];
        searchField.font = macui::uiFont(14.0, NSFontWeightRegular);
        searchField.controlSize = NSControlSizeLarge;
        searchField.delegate = delegate;
        searchField.target = delegate;
        searchField.action = @selector(onLookupAction:);
        searchField.sendsWholeSearchString = YES;
        [searchField setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];

        lookupBtn = [NSButton buttonWithTitle:@"" target:delegate action:@selector(onLookupAction:)];
        lookupBtn.controlSize = NSControlSizeLarge;
        macui::stylePrimaryButton(lookupBtn);
        lookupBtn.keyEquivalent = @"\r";

        [searchRow addArrangedSubview:searchField];
        [searchRow addArrangedSubview:lookupBtn];
        [mainStack addArrangedSubview:searchRow];
        [searchRow.widthAnchor constraintEqualToAnchor:mainStack.widthAnchor constant:-40.0].active = YES;

        // 3) Minimalist Horizontal Sliding History Pill Rail (auto-hides when empty, zero static words!)
        historyRailView = [[HoverDictHistoryRailView alloc] initWithFrame:NSMakeRect(0, 0, 740, 32)];
        historyRailView.translatesAutoresizingMaskIntoConstraints = NO;
        Impl* selfPtr = this;
        historyRailView.onSelect = ^(uint64_t entryId) {
            if (!selfPtr) return;
            if (selfPtr->searchField && selfPtr->searchField.stringValue.length > 0) {
                selfPtr->searchField.stringValue = @"";
            }
            if (selfPtr->selectedHistoryId == entryId && selfPtr->hasDisplay) {
                selfPtr->clearDisplayState();
                selfPtr->syncPillSelectionStates();
                selfPtr->rebuildDetailView();
            } else {
                selfPtr->selectHistoryItem(entryId, true, false);
            }
        };
        historyRailView.onDelete = ^(uint64_t entryId) {
            if (selfPtr) selfPtr->deleteHistoryItem(entryId);
        };
        historyRailView.onClearAll = ^{
            if (selfPtr) selfPtr->clearAllHistory();
        };
        [historyRailView.heightAnchor constraintEqualToConstant:32.0].active = YES;
        [mainStack addArrangedSubview:historyRailView];
        historyRailWidthConstraint = [historyRailView.widthAnchor constraintEqualToAnchor:mainStack.widthAnchor constant:-40.0];
        historyRailWidthConstraint.active = YES;

        // 4) Full-Width Unified Detail Surface Card (stretches 100% across window!)
        resultCardBox = macui::makeGroupedCardBox(14.0);

        resultScroll = [[NSScrollView alloc] init];
        resultScroll.hasVerticalScroller = YES;
        resultScroll.hasHorizontalScroller = NO;
        resultScroll.borderType = NSNoBorder;
        resultScroll.drawsBackground = NO;
        resultScroll.autohidesScrollers = YES;
        resultScroll.translatesAutoresizingMaskIntoConstraints = NO;

        detailDocView = [[HoverDictMainFlippedView alloc] initWithFrame:NSMakeRect(0, 0, 740, 360)];
        detailDocView.translatesAutoresizingMaskIntoConstraints = NO;

        detailStack = [[NSStackView alloc] init];
        detailStack.orientation = NSUserInterfaceLayoutOrientationVertical;
        detailStack.alignment = NSLayoutAttributeLeading;
        detailStack.spacing = 12.0;
        detailStack.edgeInsets = NSEdgeInsetsMake(20, 22, 22, 22);
        detailStack.translatesAutoresizingMaskIntoConstraints = NO;
        [detailDocView addSubview:detailStack];

        [NSLayoutConstraint activateConstraints:@[
            [detailStack.topAnchor constraintEqualToAnchor:detailDocView.topAnchor],
            [detailStack.bottomAnchor constraintEqualToAnchor:detailDocView.bottomAnchor],
            [detailStack.leadingAnchor constraintEqualToAnchor:detailDocView.leadingAnchor],
            [detailStack.trailingAnchor constraintEqualToAnchor:detailDocView.trailingAnchor],
        ]];

        resultScroll.documentView = detailDocView;
        [resultCardBox.contentView addSubview:resultScroll];
        [NSLayoutConstraint activateConstraints:@[
            [resultScroll.topAnchor constraintEqualToAnchor:resultCardBox.contentView.topAnchor],
            [resultScroll.bottomAnchor constraintEqualToAnchor:resultCardBox.contentView.bottomAnchor],
            [resultScroll.leadingAnchor constraintEqualToAnchor:resultCardBox.contentView.leadingAnchor],
            [resultScroll.trailingAnchor constraintEqualToAnchor:resultCardBox.contentView.trailingAnchor],
            [detailDocView.leadingAnchor constraintEqualToAnchor:resultScroll.contentView.leadingAnchor],
            [detailDocView.widthAnchor constraintEqualToAnchor:resultScroll.contentView.widthAnchor],
        ]];

        [mainStack addArrangedSubview:resultCardBox];
        [resultCardBox.widthAnchor constraintEqualToAnchor:mainStack.widthAnchor constant:-40.0].active = YES;
        [resultCardBox.heightAnchor constraintGreaterThanOrEqualToConstant:260.0].active = YES;
        [resultCardBox setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationVertical];

        // 5) Bottom Status Bar
        NSStackView* statusRow = [[NSStackView alloc] init];
        statusRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        statusRow.alignment = NSLayoutAttributeCenterY;
        statusRow.spacing = 7.0;
        statusRow.edgeInsets = NSEdgeInsetsMake(0, 4, 0, 4);
        statusRow.translatesAutoresizingMaskIntoConstraints = NO;

        statusDot = [NSImageView imageViewWithImage:macui::symbolImage(@"circle.fill", nil, 8.0)];
        statusDot.translatesAutoresizingMaskIntoConstraints = NO;
        [statusDot.widthAnchor constraintEqualToConstant:10.0].active = YES;
        [statusDot.heightAnchor constraintEqualToConstant:10.0].active = YES;

        statusLabel = [NSTextField labelWithString:@""];
        statusLabel.font = macui::uiFont(11.5, NSFontWeightRegular);
        statusLabel.textColor = [NSColor secondaryLabelColor];
        statusLabel.lineBreakMode = NSLineBreakByTruncatingTail;
        [statusLabel setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];

        [statusRow addArrangedSubview:statusDot];
        [statusRow addArrangedSubview:statusLabel];
        [mainStack addArrangedSubview:statusRow];
        [statusRow.widthAnchor constraintEqualToAnchor:mainStack.widthAnchor constant:-40.0].active = YES;

        applyThemeAppearance();
        refreshUiLabels();
        rebuildHistoryRail(true);
        rebuildDetailView();
    }

    void refreshBanner() {
        if (!bannerBox) return;
        const bool hasScreen = MacScreenCapture::hasScreenCapturePermission();
        const bool hasAx = AXIsProcessTrusted() == true;
        UiLang lang = resolveUiLanguage(cfg.uiLanguage);

        if (!hasScreen || !hasAx) {
            std::string missing;
            if (!hasScreen) missing += trUtf8(lang, StrId::MacPermScreenName);
            if (!hasAx) {
                if (!missing.empty()) missing += " & ";
                missing += trUtf8(lang, StrId::MacPermAxName);
            }
            bannerLabel.stringValue = macui::nsFromUtf8(
                trFmtUtf8(lang, StrId::MainPermBannerFmt, missing));
            bannerActionBtn.title = macui::nsFromUtf8(trUtf8(lang, StrId::MainPermBannerBtn));
            if (bannerIcon) {
                bannerIcon.image = macui::symbolImage(@"exclamationmark.triangle.fill", nil, 15.0);
                bannerIcon.contentTintColor = [NSColor systemOrangeColor];
            }
            bannerBox.fillColor = [NSColor colorWithName:nil dynamicProvider:^NSColor*(NSAppearance* app) {
                return [[NSColor systemOrangeColor] colorWithAlphaComponent:(macui::isDarkAppearance(app) ? 0.16 : 0.11)];
            }];
            bannerBox.borderColor = [NSColor colorWithName:nil dynamicProvider:^NSColor*(NSAppearance* app) {
                return [[NSColor systemOrangeColor] colorWithAlphaComponent:(macui::isDarkAppearance(app) ? 0.36 : 0.28)];
            }];
            bannerBox.hidden = NO;
            if (bannerWidthConstraint) bannerWidthConstraint.active = YES;
        } else if (totalDictEntries == 0 && !hasSystemDict && !isAiEffectivelyConfigured(cfg)) {
            bannerLabel.stringValue = macui::nsFromUtf8(trUtf8(lang, StrId::MainSetupBannerTitle));
            bannerActionBtn.title = macui::nsFromUtf8(trUtf8(lang, StrId::MainOpenSetupBtn));
            if (bannerIcon) {
                bannerIcon.image = macui::symbolImage(@"sparkles", nil, 15.0);
                bannerIcon.contentTintColor = [NSColor controlAccentColor];
            }
            bannerBox.fillColor = macui::adaptiveAccentSoftFill();
            bannerBox.borderColor = macui::adaptiveAccentSoftBorder();
            bannerBox.hidden = NO;
            if (bannerWidthConstraint) bannerWidthConstraint.active = YES;
        } else {
            bannerBox.hidden = YES;
        }
    }

    void syncPillSelectionStates() {
        if (!historyRailView) return;
        [historyRailView setSelectedEntryId:selectedHistoryId];
    }

    void rebuildHistoryRail(bool scrollToStart = false) {
        if (!historyRailView) return;
        if (!cfg.historyEnabled || !history || history->empty()) {
            [historyRailView setPills:{} scrollToStart:YES];
            historyRailView.hidden = YES;
            return;
        }
        historyRailView.hidden = NO;
        if (historyRailWidthConstraint) historyRailWidthConstraint.active = YES;

        UiLang lang = resolveUiLanguage(cfg.uiLanguage);
        const auto& items = history->items();

        historyRailView.removeMenuTitle = macui::nsFromUtf8(trUtf8(lang, StrId::MainHistoryDeleteTip));
        historyRailView.clearMenuTitle = macui::nsFromUtf8(trUtf8(lang, StrId::MainHistoryClear));

        std::vector<MacHistoryPillEntry> entries;
        entries.reserve(items.size());
        for (const auto& item : items) {
            MacHistoryPillEntry e;
            e.id = item.id;
            e.title = macui::nsFromUtf8(item.query);
            entries.push_back(std::move(e));
        }

        [historyRailView setSelectedEntryId:selectedHistoryId];
        [historyRailView setPills:std::move(entries) scrollToStart:(scrollToStart ? YES : NO)];
    }

    void refreshUiLabels() {
        if (!window) return;
        UiLang lang = resolveUiLanguage(cfg.uiLanguage);
        std::string sc = macui::formatMacShortcut(cfg.shortcutVks);

        if (hoverToggleItem) {
            std::string hoverShort = cfg.enabled
                ? trFmtUtf8(lang, StrId::MainHoverActiveFmt, sc, std::to_string(cfg.holdMs))
                : std::string(trUtf8(lang, StrId::MainHoverPaused));
            std::string hoverTip = hoverShort + " — " +
                trUtf8(lang, cfg.enabled ? StrId::MainTipHoverActive : StrId::MainTipHoverPaused);
            hoverToggleItem.title = @"";
            hoverToggleItem.label = macui::nsFromUtf8(hoverShort);
            hoverToggleItem.toolTip = macui::nsFromUtf8(hoverTip);
            hoverToggleItem.image = macui::symbolImage(cfg.enabled ? @"cursorarrow.rays" : @"pause.circle",
                                                       macui::nsFromUtf8(hoverShort));
        }
        if (liveCaptionItem) {
            NSString* t = macui::nsFromUtf8(trUtf8(lang, liveCaptionActive ? StrId::MainLiveCaptionActive : StrId::MainLiveCaption));
            liveCaptionItem.label = t;
            liveCaptionItem.toolTip = t;
            liveCaptionItem.image = macui::symbolImage(liveCaptionActive ? @"captions.bubble.fill" : @"captions.bubble", t);
        }
        if (snipItem) {
            NSString* t = macui::nsFromUtf8(trUtf8(lang, StrId::MainSnipRegion));
            snipItem.label = t;
            snipItem.toolTip = t;
        }
        if (settingsItem) {
            NSString* t = macui::nsFromUtf8(trUtf8(lang, StrId::Settings));
            settingsItem.label = t;
            settingsItem.toolTip = t;
        }
        searchField.placeholderString = macui::nsFromUtf8(trUtf8(lang, StrId::MainSearchCue));
        lookupBtn.title = macui::nsFromUtf8(trUtf8(lang, StrId::Lookup));

        std::string aiText = aiStatusText;
        if (aiText.empty()) {
            aiText = isAiEffectivelyConfigured(cfg)
                ? std::string(trUtf8(lang, StrId::MainAiStatusReady))
                : std::string(trUtf8(lang, StrId::MainAiStatusOffline));
        }
        std::string hoverSummary = cfg.enabled
            ? trFmtUtf8(lang, StrId::MainHoverActiveFmt, sc, std::to_string(cfg.holdMs))
            : std::string(trUtf8(lang, StrId::MainHoverPaused));
        std::string dictAiStatus;
        if (hasSystemDict) {
            dictAiStatus = totalDictEntries > 0
                ? trFmtUtf8(lang, StrId::MainStatusSystemDictFmt, std::to_string(totalDictEntries), aiText)
                : trFmtUtf8(lang, StrId::MainStatusSystemDictOnlyFmt, aiText);
        } else {
            dictAiStatus = trFmtUtf8(lang, StrId::MainStatusDictFmt, std::to_string(totalDictEntries), aiText);
        }
        statusLabel.stringValue = macui::nsFromUtf8(hoverSummary + "   \xC2\xB7   " + dictAiStatus);
        if (statusDot) {
            if (!cfg.enabled) {
                statusDot.contentTintColor = [NSColor tertiaryLabelColor];
            } else if (aiStatusReady || !isAiEffectivelyConfigured(cfg)) {
                statusDot.contentTintColor = [NSColor systemGreenColor];
            } else {
                statusDot.contentTintColor = [NSColor systemOrangeColor];
            }
        }
        refreshBanner();
    }

    NSAttributedString* buildDictBlockAttributedString(const ui::DictViewBlock& vb,
                                                       bool dark,
                                                       const ui::ThemePalette& pal,
                                                       MacDictDecorations* outDec = nullptr) {
        if (outDec) *outDec = MacDictDecorations{};
        NSMutableAttributedString* doc = [[NSMutableAttributedString alloc] init];
        NSColor* priCol = macui::toNsColor(pal.textPrimary);
        NSColor* secCol = macui::toNsColor(pal.textSecondary);
        NSColor* mutedCol = macui::toNsColor(pal.textMuted);

        NSFont* posMeasureFont = macui::uiFont(10.5, NSFontWeightSemibold);
        CGFloat maxPillW = 0.0;
        CGFloat firstPillW = 24.0;
        bool sawFirstPill = false;
        for (const auto& ln : vb.lines) {
            if (ln.pos.empty()) continue;
            NSSize textSz = [macui::nsFromUtf8(ln.pos) sizeWithAttributes:@{ NSFontAttributeName : posMeasureFont }];
            const CGFloat pw = std::clamp<CGFloat>(std::ceil(textSz.width) + 12.0, 24.0, 58.0);
            maxPillW = std::max(maxPillW, pw);
            if (!sawFirstPill) { firstPillW = pw; sawFirstPill = true; }
        }
        const CGFloat numColX = (maxPillW > 0.0) ? (maxPillW + 8.0) : 0.0;
        const CGFloat textColX = numColX + (vb.hasSenseNumbers ? 22.0 : 0.0);

        auto makeParaStyle = [&](CGFloat spaceBefore, CGFloat spaceAfter, CGFloat firstIndent,
                                 CGFloat headIndent, CGFloat lineSpacing,
                                 CGFloat tab1 = 0.0, CGFloat tab2 = 0.0) {
            NSMutableParagraphStyle* ps = [[NSMutableParagraphStyle alloc] init];
            ps.paragraphSpacingBefore = spaceBefore;
            ps.paragraphSpacing = spaceAfter;
            ps.firstLineHeadIndent = firstIndent;
            ps.headIndent = headIndent;
            ps.lineSpacing = lineSpacing;
            NSMutableArray<NSTextTab*>* tabs = [NSMutableArray array];
            if (tab1 > 0.0) [tabs addObject:[[NSTextTab alloc] initWithTextAlignment:NSTextAlignmentLeft location:tab1 options:@{}]];
            if (tab2 > tab1) [tabs addObject:[[NSTextTab alloc] initWithTextAlignment:NSTextAlignmentLeft location:tab2 options:@{}]];
            if (tabs.count > 0) ps.tabStops = tabs;
            return ps;
        };

        const bool hasMatch = (vb.matchedLineIdx >= 0 && static_cast<size_t>(vb.matchedLineIdx) < vb.lines.size());
        const CGFloat dimAlpha = dark ? 0.74 : 0.76;
        int owningPosRowIdx = -1;
        if (hasMatch) {
            for (int k = vb.matchedLineIdx; k >= 0; --k) {
                if (vb.lines[static_cast<size_t>(k)].kind == ui::DictLineKind::AppendixHeading) break;
                if (!vb.lines[static_cast<size_t>(k)].pos.empty()) { owningPosRowIdx = k; break; }
            }
        }
        auto isChildKind = [](ui::DictLineKind k) {
            return k == ui::DictLineKind::Example || k == ui::DictLineKind::SubSense;
        };
        auto isInMatchedGroup = [&](size_t idx) -> bool {
            if (!hasMatch) return true;
            const size_t m = static_cast<size_t>(vb.matchedLineIdx);
            if (idx == m) return true;
            if (idx < m) return false;
            for (size_t k = m + 1; k <= idx; ++k) {
                if (!isChildKind(vb.lines[k].kind)) return false;
            }
            return true;
        };

        NSFont* defRegFont = macui::uiFont(14.0, NSFontWeightRegular);
        NSFont* defMedFont = macui::uiFont(14.0, NSFontWeightMedium);
        NSFont* secDefFont = macui::uiFont(12.6, NSFontWeightRegular);
        NSFont* metaTagFont = macui::uiFont(11.2, NSFontWeightRegular);
        NSFont* appHdrFont = macui::uiFont(10.5, NSFontWeightSemibold);
        NSFont* exItalicFont = [[NSFontManager sharedFontManager] convertFont:macui::uiFont(12.6, NSFontWeightRegular)
                                                                  toHaveTrait:NSItalicFontMask];
        if (!exItalicFont) exItalicFont = secDefFont;
        NSFont* exTransFont = macui::uiFont(12.0, NSFontWeightRegular);

        bool inAppendixSection = false;
        for (size_t li = 0; li < vb.lines.size(); ++li) {
            const auto& ln = vb.lines[li];
            const bool isLast = (li + 1 == vb.lines.size());
            const bool nextIsChild = !isLast && isChildKind(vb.lines[li + 1].kind);
            const std::string nl = isLast ? "" : "\n";
            const NSUInteger lineStart = doc.length;
            const bool isExactMatch = (hasMatch && static_cast<int>(li) == vb.matchedLineIdx);
            const bool inGroup = hasMatch && isInMatchedGroup(li);
            const bool inFocus = !hasMatch || inGroup;
            const auto applyDim = [&](NSColor* c) -> NSColor* {
                return inFocus ? c : [c colorWithAlphaComponent:(c.alphaComponent * dimAlpha)];
            };

            if (ln.kind == ui::DictLineKind::AppendixHeading) {
                const bool firstAppendix = !inAppendixSection && li > 0;
                inAppendixSection = true;
                NSParagraphStyle* ps = makeParaStyle(firstAppendix ? 11.0 : (li > 0 ? 7.0 : 2.0), 3.0, 0.0, 0.0, 2.0);
                NSUInteger hdrStart = doc.length;
                [doc appendAttributedString:[[NSAttributedString alloc]
                    initWithString:macui::nsFromUtf8(ln.text + nl)
                        attributes:@{ NSFontAttributeName : appHdrFont,
                                      NSForegroundColorAttributeName : applyDim(mutedCol),
                                      NSParagraphStyleAttributeName : ps }]];
                if (firstAppendix && outDec && doc.length > hdrStart) {
                    outDec->appendixRuleAnchorRange = NSMakeRange(hdrStart, std::max<NSUInteger>(1, doc.length - hdrStart - (nl.empty() ? 0 : 1)));
                }
                continue;
            }
            if (!ln.pos.empty()) inAppendixSection = false;

            const bool useCols = (!inAppendixSection && ln.kind != ui::DictLineKind::MetaNote);
            const CGFloat baseTextX = useCols ? textColX : 0.0;

            if (ln.kind == ui::DictLineKind::Example) {
                const CGFloat exTextX = baseTextX + 9.5;
                NSParagraphStyle* ps = makeParaStyle(0.0, isLast ? 0.0 : (nextIsChild ? 3.5 : 5.5),
                                                     exTextX, exTextX, 2.4);
                [doc appendAttributedString:[[NSAttributedString alloc]
                    initWithString:macui::nsFromUtf8(ln.text)
                        attributes:@{ NSFontAttributeName : exItalicFont,
                                      NSForegroundColorAttributeName : applyDim(secCol),
                                      NSParagraphStyleAttributeName : ps }]];
                if (!ln.secondaryText.empty()) {
                    [doc appendAttributedString:[[NSAttributedString alloc]
                        initWithString:macui::nsFromUtf8("  " + ln.secondaryText)
                            attributes:@{ NSFontAttributeName : exTransFont,
                                          NSForegroundColorAttributeName : applyDim(mutedCol),
                                          NSParagraphStyleAttributeName : ps }]];
                }
                if (outDec && doc.length > lineStart) {
                    outDec->exampleBars.push_back({ NSMakeRange(lineStart, doc.length - lineStart),
                                                    baseTextX + 1.0, inGroup, static_cast<float>(inFocus ? 1.0 : dimAlpha) });
                }
                if (!nl.empty()) {
                    [doc appendAttributedString:[[NSAttributedString alloc]
                        initWithString:@"\n"
                            attributes:@{ NSFontAttributeName : exTransFont,
                                          NSForegroundColorAttributeName : applyDim(mutedCol),
                                          NSParagraphStyleAttributeName : ps }]];
                }
                continue;
            }

            if (ln.kind == ui::DictLineKind::SubSense) {
                const CGFloat subX = inAppendixSection ? 0.0 : (baseTextX + 1.0);
                NSParagraphStyle* ps = makeParaStyle(0.0, isLast ? 0.0 : (inAppendixSection ? 3.5 : (nextIsChild ? 3.5 : 5.5)),
                                                     subX, subX, 2.6);
                if (!ln.metaTag.empty()) {
                    [doc appendAttributedString:[[NSAttributedString alloc]
                        initWithString:macui::nsFromUtf8(ln.metaTag + "  ")
                            attributes:@{ NSFontAttributeName : appHdrFont,
                                          NSForegroundColorAttributeName : applyDim(mutedCol),
                                          NSParagraphStyleAttributeName : ps }]];
                }
                NSFont* leadF = !ln.secondaryText.empty() ? macui::uiFont(12.8, NSFontWeightMedium) : secDefFont;
                [doc appendAttributedString:[[NSAttributedString alloc]
                    initWithString:macui::nsFromUtf8(ln.text)
                        attributes:@{ NSFontAttributeName : leadF,
                                      NSForegroundColorAttributeName : applyDim(secCol),
                                      NSParagraphStyleAttributeName : ps }]];
                if (!ln.secondaryText.empty()) {
                    [doc appendAttributedString:[[NSAttributedString alloc]
                        initWithString:macui::nsFromUtf8("  " + ln.secondaryText)
                            attributes:@{ NSFontAttributeName : exTransFont,
                                          NSForegroundColorAttributeName : applyDim(mutedCol),
                                          NSParagraphStyleAttributeName : ps }]];
                }
                if (!nl.empty()) {
                    [doc appendAttributedString:[[NSAttributedString alloc]
                        initWithString:@"\n"
                            attributes:@{ NSFontAttributeName : secDefFont,
                                          NSForegroundColorAttributeName : applyDim(secCol),
                                          NSParagraphStyleAttributeName : ps }]];
                }
                continue;
            }

            // Definition or MetaNote:
            const bool hasPill = !ln.pos.empty();
            const bool hasNum  = useCols && !ln.senseNum.empty();
            const CGFloat spaceBefore = (hasPill && li > 0) ? 7.0 : 0.0;
            const CGFloat spaceAfterPrim = !ln.secondaryText.empty() ? 1.5 : (isLast ? 0.0 : (nextIsChild ? 3.2 : 5.5));
            const CGFloat firstIndent = hasPill ? 0.0 : (hasNum ? numColX : baseTextX);
            const CGFloat t1 = (hasPill && hasNum) ? numColX : ((hasPill || hasNum) ? baseTextX : 0.0);
            const CGFloat t2 = (hasPill && hasNum) ? baseTextX : 0.0;
            NSParagraphStyle* ps = makeParaStyle(spaceBefore, spaceAfterPrim, firstIndent, baseTextX, 3.0, t1, t2);

            if (hasPill) {
                NSImage* pillImg = makePosPillImage(ln.pos, dark, isExactMatch && !hasNum, &pal);
                const bool keepPosBright = inFocus || (static_cast<int>(li) == owningPosRowIdx);
                if (!keepPosBright && pillImg) {
                    NSSize sz = pillImg.size;
                    pillImg = [NSImage imageWithSize:sz flipped:YES drawingHandler:^BOOL(NSRect dst) {
                        [pillImg drawInRect:dst fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:dimAlpha];
                        return YES;
                    }];
                }
                NSTextAttachment* att = [[NSTextAttachment alloc] init];
                att.image = pillImg;
                att.bounds = NSMakeRect(0, -3.8, pillImg.size.width, pillImg.size.height);
                NSMutableAttributedString* pillStr = [[NSAttributedString attributedStringWithAttachment:att] mutableCopy];
                [pillStr addAttribute:NSParagraphStyleAttributeName value:ps range:NSMakeRange(0, pillStr.length)];
                [doc appendAttributedString:pillStr];
                [doc appendAttributedString:[[NSAttributedString alloc]
                    initWithString:(t1 > 0.0 ? @"\t" : @"  ")
                        attributes:@{ NSFontAttributeName : defRegFont,
                                      NSParagraphStyleAttributeName : ps }]];
            }

            if (hasNum) {
                NSImage* numImg = makeSenseNumBadgeImage(ln.senseNum, isExactMatch, static_cast<float>(inFocus ? 1.0 : dimAlpha), pal);
                NSTextAttachment* natt = [[NSTextAttachment alloc] init];
                natt.image = numImg;
                natt.bounds = NSMakeRect(0, -3.2, numImg.size.width, numImg.size.height);
                NSMutableAttributedString* numStr = [[NSAttributedString attributedStringWithAttachment:natt] mutableCopy];
                [numStr addAttribute:NSParagraphStyleAttributeName value:ps range:NSMakeRange(0, numStr.length)];
                [doc appendAttributedString:numStr];
                [doc appendAttributedString:[[NSAttributedString alloc]
                    initWithString:@"\t"
                        attributes:@{ NSFontAttributeName : defRegFont,
                                      NSParagraphStyleAttributeName : ps }]];
            }

            NSFont* headF = (ln.kind == ui::DictLineKind::MetaNote) ? secDefFont : (!ln.secondaryText.empty() ? defMedFont : defRegFont);
            NSColor* headC = applyDim((ln.kind == ui::DictLineKind::MetaNote) ? mutedCol : priCol);
            [doc appendAttributedString:[[NSAttributedString alloc]
                initWithString:macui::nsFromUtf8(ln.text)
                    attributes:@{ NSFontAttributeName : headF,
                                  NSForegroundColorAttributeName : headC,
                                  NSParagraphStyleAttributeName : ps }]];
            if (!ln.metaTag.empty()) {
                [doc appendAttributedString:[[NSAttributedString alloc]
                    initWithString:macui::nsFromUtf8("  " + ln.metaTag)
                        attributes:@{ NSFontAttributeName : metaTagFont,
                                      NSForegroundColorAttributeName : applyDim(mutedCol),
                                      NSParagraphStyleAttributeName : ps }]];
            }

            if (!ln.secondaryText.empty()) {
                NSParagraphStyle* psSec = makeParaStyle(0.0, isLast ? 0.0 : (nextIsChild ? 3.2 : 5.5),
                                                        baseTextX, baseTextX, 2.4);
                [doc appendAttributedString:[[NSAttributedString alloc]
                    initWithString:@"\n"
                        attributes:@{ NSFontAttributeName : headF,
                                      NSForegroundColorAttributeName : headC,
                                      NSParagraphStyleAttributeName : ps }]];
                [doc appendAttributedString:[[NSAttributedString alloc]
                    initWithString:macui::nsFromUtf8(ln.secondaryText)
                        attributes:@{ NSFontAttributeName : secDefFont,
                                      NSForegroundColorAttributeName : applyDim(secCol),
                                      NSParagraphStyleAttributeName : psSec }]];
                if (isExactMatch && outDec && doc.length > lineStart) {
                    outDec->matchedCharRange = NSMakeRange(lineStart, doc.length - lineStart);
                    if (!hasPill && !hasNum && maxPillW > 0.0) outDec->matchedDotCenterX = firstPillW * 0.5;
                }
                if (!nl.empty()) {
                    [doc appendAttributedString:[[NSAttributedString alloc]
                        initWithString:@"\n"
                            attributes:@{ NSFontAttributeName : secDefFont,
                                          NSForegroundColorAttributeName : applyDim(secCol),
                                          NSParagraphStyleAttributeName : psSec }]];
                }
                continue;
            }

            if (isExactMatch && outDec && doc.length > lineStart) {
                outDec->matchedCharRange = NSMakeRange(lineStart, doc.length - lineStart);
                if (!hasPill && !hasNum && maxPillW > 0.0) outDec->matchedDotCenterX = firstPillW * 0.5;
            }
            if (!nl.empty()) {
                [doc appendAttributedString:[[NSAttributedString alloc]
                    initWithString:@"\n"
                        attributes:@{ NSFontAttributeName : headF,
                                      NSForegroundColorAttributeName : headC,
                                      NSParagraphStyleAttributeName : ps }]];
            }
        }
        return doc;
    }

    HoverDictGhostIconButton* makeInlineWordSpeakButton(UiLang lang) {
        HoverDictGhostIconButton* btn = [[HoverDictGhostIconButton alloc] initWithFrame:NSMakeRect(0, 0, 24, 24)];
        btn.image = macui::symbolImage(@"speaker.wave.2", nil, 12.5);
        btn.toolTip = macui::nsFromUtf8(trUtf8(lang, StrId::MainSpeakWord));
        btn.target = delegate;
        btn.action = @selector(onSpeakWordAction:);
        btn.activeTint = speaker.isWordPulsing() ? YES : NO;
        btn.translatesAutoresizingMaskIntoConstraints = NO;
        [btn.widthAnchor constraintEqualToConstant:24.0].active = YES;
        [btn.heightAnchor constraintEqualToConstant:24.0].active = YES;
        [btn refreshAppearance];
        return btn;
    }

    HoverDictGhostIconButton* makeInlineCopyButton(UiLang lang) {
        HoverDictGhostIconButton* btn = [[HoverDictGhostIconButton alloc] initWithFrame:NSMakeRect(0, 0, 24, 24)];
        btn.image = macui::symbolImage(copiedFeedback ? @"checkmark" : @"doc.on.doc", nil, 12.0);
        btn.toolTip = macui::nsFromUtf8(trUtf8(lang, copiedFeedback ? StrId::Copied : StrId::Copy));
        btn.target = delegate;
        btn.action = @selector(onCopyResultAction:);
        btn.activeTint = copiedFeedback ? YES : NO;
        btn.translatesAutoresizingMaskIntoConstraints = NO;
        [btn.widthAnchor constraintEqualToConstant:24.0].active = YES;
        [btn.heightAnchor constraintEqualToConstant:24.0].active = YES;
        [btn refreshAppearance];
        if (copiedFeedback) {
            btn.contentTintColor = [NSColor systemGreenColor];
        }
        return btn;
    }

    void rebuildDetailView() {
        if (!detailStack) return;
        stopProgressIndicatorsInView(detailStack);
        for (NSView* v in [detailStack.arrangedSubviews copy]) {
            [detailStack removeArrangedSubview:v];
            [v removeFromSuperview];
        }
        inlineWordSpeakBtn = nil;
        inlineCopyBtn = nil;
        activeSentenceViews.clear();
        speakingSentenceView = nil;

        const bool dark = ui::resolveDarkTheme(cfg.theme);
        const auto pal = ui::getThemePalette(dark);
        UiLang lang = resolveUiLanguage(cfg.uiLanguage);

        auto addFullWidth = [&](NSView* v) {
            v.translatesAutoresizingMaskIntoConstraints = NO;
            [detailStack addArrangedSubview:v];
            [v.widthAnchor constraintEqualToAnchor:detailStack.widthAnchor constant:-44.0].active = YES;
        };

        if (!hasDisplay) {
            std::string sc = macui::formatMacShortcut(cfg.shortcutVks);

            NSTextField* hdr = [NSTextField labelWithString:macui::nsFromUtf8(trFmtUtf8(lang, StrId::MainSandboxHeaderFmt, sc))];
            hdr.font = macui::uiFont(11.0, NSFontWeightSemibold);
            hdr.textColor = macui::toNsColor(pal.accentText);
            addFullWidth(hdr);

            const bool touchpadTapOn = platform::detectTouchpadCapabilities().hasTouchpad &&
                parseTouchpadLookupMode(cfg.trackpadLookupGesture) != TouchpadLookupMode::Off;
            NSTextField* sample = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(
                trFmtUtf8(lang, touchpadTapOn ? StrId::MainSandboxSampleFmt : StrId::MainSandboxSampleNoTpFmt,
                          sc, std::to_string(cfg.holdMs)))];
            sample.font = macui::uiFont(15.0, NSFontWeightRegular);
            sample.textColor = macui::toNsColor(pal.textPrimary);
            sample.selectable = YES;
            addFullWidth(sample);

            NSBox* sep = macui::makeHairlineSeparator();
            addFullWidth(sep);

            NSTextField* holdTip = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(
                trFmtUtf8(lang, StrId::MainStatusHoldFmt, sc, std::to_string(cfg.holdMs)))];
            holdTip.font = macui::uiFont(12.5, NSFontWeightRegular);
            holdTip.textColor = macui::toNsColor(pal.textMuted);
            addFullWidth(holdTip);

            if (cfg.paragraphTranslateEnabled) {
                std::string dragSc = macui::formatMacShortcut(cfg.paragraphDragVks);
                std::string snipSc = macui::formatMacShortcut(cfg.paragraphShortcutVks);
                NSTextField* snipTip = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(
                    trFmtUtf8(lang, StrId::MainSandboxSnipFmt, dragSc, snipSc))];
                snipTip.font = macui::uiFont(12.5, NSFontWeightRegular);
                snipTip.textColor = macui::toNsColor(pal.textMuted);
                addFullWidth(snipTip);
            }
            return;
        }

        if (!displayIsSentence) {
            ui::DictCardModel model = ui::buildDictCardModel(
                currentDict, cfg.targetLanguage, lang, {}, ui::DictCollapsePolicy::FullExpand);
            const AiExplainResult* matchAi = (hasAi && currentAi.ok) ? &currentAi : nullptr;
            if (!matchAi) {
                for (const auto& ce : currentContexts) {
                    if (ce.hasAi && ce.ai.ok) { matchAi = &ce.ai; break; }
                }
            }
            if (matchAi) {
                ui::applyAiSenseMatchesToCardModel(model, currentDict, *matchAi, cfg.targetLanguage);
            }
            std::string hw = !model.headword.empty() ? model.headword : currentQuery;
            const bool hasPhonetic = !model.phonetic.empty();

            // 1) Headword Row (+ inline lemma chip, + inline speak/copy if no phonetic, + quiet passive tags pill)
            NSStackView* hwRow = [[NSStackView alloc] init];
            hwRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
            hwRow.alignment = NSLayoutAttributeCenterY;
            hwRow.spacing = 8.0;

            NSTextField* hwLabel = [NSTextField labelWithString:macui::nsFromUtf8(hw)];
            hwLabel.font = macui::uiFont(24.0, NSFontWeightBold);
            hwLabel.textColor = macui::toNsColor(pal.textPrimary);
            hwLabel.selectable = YES;
            hwLabel.lineBreakMode = NSLineBreakByTruncatingTail;
            [hwLabel setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
            [hwRow addArrangedSubview:hwLabel];

            if (!currentDict.typoOriginal.empty() &&
                toLowerUtf8(currentDict.typoOriginal, false) != toLowerUtf8(hw, false)) {
                NSBox* typoPill = [[NSBox alloc] init];
                typoPill.boxType = NSBoxCustom;
                typoPill.titlePosition = NSNoTitle;
                typoPill.cornerRadius = 6.0;
                typoPill.borderWidth = 0.75;
                typoPill.fillColor = macui::toNsColor(pal.warningSoft);
                typoPill.borderColor = macui::toNsColor(pal.warningBorder);
                typoPill.contentViewMargins = NSMakeSize(7, 2);
                std::string typoText = "\xE2\x86\x90 " + trFmtUtf8(lang, StrId::PopupTypoChipFmt, currentDict.typoOriginal);
                NSTextField* typoLbl = [NSTextField labelWithString:macui::nsFromUtf8(typoText)];
                typoLbl.font = macui::uiFont(11.5, NSFontWeightMedium);
                typoLbl.textColor = macui::toNsColor(pal.warning);
                typoLbl.translatesAutoresizingMaskIntoConstraints = NO;
                [typoPill.contentView addSubview:typoLbl];
                [NSLayoutConstraint activateConstraints:@[
                    [typoLbl.topAnchor constraintEqualToAnchor:typoPill.contentView.topAnchor],
                    [typoLbl.bottomAnchor constraintEqualToAnchor:typoPill.contentView.bottomAnchor],
                    [typoLbl.leadingAnchor constraintEqualToAnchor:typoPill.contentView.leadingAnchor],
                    [typoLbl.trailingAnchor constraintEqualToAnchor:typoPill.contentView.trailingAnchor],
                ]];
                [hwRow addArrangedSubview:typoPill];
            }

            if (!model.lemma.empty() && toLowerUtf8(model.lemma, false) != toLowerUtf8(hw, false)) {
                NSButton* lemmaBtn = [NSButton buttonWithTitle:macui::nsFromUtf8("\xE2\x86\x92 " + model.lemma)
                                                        target:delegate
                                                        action:@selector(onLemmaAction:)];
                lemmaBtn.bordered = NO;
                lemmaBtn.font = macui::uiFont(11.5, NSFontWeightMedium);
                lemmaBtn.contentTintColor = macui::toNsColor(pal.lemmaText);
                lemmaBtn.wantsLayer = YES;
                lemmaBtn.layer.backgroundColor = macui::toNsColor(pal.lemmaBg).CGColor;
                lemmaBtn.layer.borderColor = macui::toNsColor(pal.lemmaBorder).CGColor;
                lemmaBtn.layer.borderWidth = 0.75;
                lemmaBtn.layer.cornerRadius = 6.0;
                lemmaBtn.translatesAutoresizingMaskIntoConstraints = NO;
                [lemmaBtn.heightAnchor constraintEqualToConstant:21.0].active = YES;
                [hwRow addArrangedSubview:lemmaBtn];
            }

            if (!hasPhonetic) {
                inlineWordSpeakBtn = makeInlineWordSpeakButton(lang);
                inlineCopyBtn = makeInlineCopyButton(lang);
                [hwRow addArrangedSubview:inlineWordSpeakBtn];
                [hwRow addArrangedSubview:inlineCopyBtn];
            }

            NSView* spacer = [[NSView alloc] init];
            [spacer setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
            [hwRow addArrangedSubview:spacer];

            if (!model.tags.empty()) {
                NSBox* tagPill = [[NSBox alloc] init];
                tagPill.boxType = NSBoxCustom;
                tagPill.titlePosition = NSNoTitle;
                tagPill.cornerRadius = 6.0;
                tagPill.borderWidth = 0.75;
                tagPill.fillColor = macui::toNsColor(pal.tagBg);
                tagPill.borderColor = macui::toNsColor(pal.tagBorder);
                tagPill.contentViewMargins = NSMakeSize(7, 2);
                NSTextField* tgLbl = [NSTextField labelWithString:macui::nsFromUtf8(model.tags)];
                tgLbl.font = macui::uiFont(10.5, NSFontWeightMedium);
                tgLbl.textColor = macui::toNsColor(pal.textMuted);
                tgLbl.translatesAutoresizingMaskIntoConstraints = NO;
                [tagPill.contentView addSubview:tgLbl];
                [NSLayoutConstraint activateConstraints:@[
                    [tgLbl.topAnchor constraintEqualToAnchor:tagPill.contentView.topAnchor],
                    [tgLbl.bottomAnchor constraintEqualToAnchor:tagPill.contentView.bottomAnchor],
                    [tgLbl.leadingAnchor constraintEqualToAnchor:tagPill.contentView.leadingAnchor],
                    [tgLbl.trailingAnchor constraintEqualToAnchor:tagPill.contentView.trailingAnchor],
                ]];
                [hwRow addArrangedSubview:tagPill];
            }
            addFullWidth(hwRow);

            // 2) Phonetic & merged inline actions / lookup count row
            std::string countCaption;
            if (currentLookupCount > 0) {
                countCaption = (currentLookupCount == 1)
                    ? std::string(trUtf8(lang, StrId::MainLookupCountOnce))
                    : trFmtUtf8(lang, StrId::MainLookupCountFmt, std::to_string(currentLookupCount));
            }
            if (hasPhonetic || !countCaption.empty()) {
                NSStackView* subRow = [[NSStackView alloc] init];
                subRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
                subRow.alignment = NSLayoutAttributeCenterY;
                subRow.spacing = 6.0;

                if (hasPhonetic) {
                    NSTextField* phLabel = [NSTextField labelWithString:macui::nsFromUtf8(model.phonetic)];
                    phLabel.font = macui::uiFont(13.5, NSFontWeightRegular);
                    phLabel.textColor = macui::toNsColor(pal.textMuted);
                    phLabel.selectable = YES;
                    [subRow addArrangedSubview:phLabel];

                    inlineWordSpeakBtn = makeInlineWordSpeakButton(lang);
                    inlineCopyBtn = makeInlineCopyButton(lang);
                    [subRow addArrangedSubview:inlineWordSpeakBtn];
                    [subRow addArrangedSubview:inlineCopyBtn];
                }
                if (!countCaption.empty()) {
                    if (hasPhonetic) {
                        NSTextField* dot = [NSTextField labelWithString:@"\xC2\xB7"];
                        dot.font = macui::uiFont(12.0, NSFontWeightRegular);
                        dot.textColor = [NSColor tertiaryLabelColor];
                        [subRow addArrangedSubview:dot];
                    }
                    NSTextField* countLbl = [NSTextField labelWithString:macui::nsFromUtf8(countCaption)];
                    countLbl.font = macui::uiFont(11.5, NSFontWeightRegular);
                    countLbl.textColor = macui::toNsColor(pal.textMuted);
                    countLbl.lineBreakMode = NSLineBreakByTruncatingTail;
                    [countLbl setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
                    [subRow addArrangedSubview:countLbl];
                }
                addFullWidth(subRow);
                [detailStack setCustomSpacing:14.0 afterView:subRow];
            } else {
                [detailStack setCustomSpacing:14.0 afterView:hwRow];
            }

            // 3) Full-Expanded Dictionary Definitions (ZERO collapsing!)
            if (!model.blocks.empty()) {
                for (size_t bi = 0; bi < model.blocks.size(); ++bi) {
                    const auto& vb = model.blocks[bi];
                    MacDictDecorations dec;
                    NSAttributedString* attr = buildDictBlockAttributedString(vb, dark, pal, &dec);
                    HoverDictAutoHeightTextView* tv = [[HoverDictAutoHeightTextView alloc] initWithFrame:NSMakeRect(0, 0, 640, 40)];
                    tv.editable = NO;
                    tv.selectable = YES;
                    tv.richText = YES;
                    [tv setDictDecorations:dec];
                    const bool needBgDraw = !dec.exampleBars.empty() || dec.appendixRuleAnchorRange.length > 0 ||
                                            (dec.matchedCharRange.length > 0 && dec.matchedDotCenterX > 0.0);
                    tv.drawsBackground = needBgDraw ? YES : NO;
                    tv.backgroundColor = [NSColor clearColor];
                    tv.clipsToBounds = NO;
                    tv.textContainerInset = NSZeroSize;
                    tv.textContainer.lineFragmentPadding = 0.0;
                    tv.verticallyResizable = NO;
                    tv.horizontallyResizable = NO;
                    tv.textContainer.widthTracksTextView = YES;
                    [tv.textStorage setAttributedString:attr];

                    const std::string metaCaption = ui::formatDictBlockMeta(vb);
                    NSStackView* blkStack = [[NSStackView alloc] init];
                    blkStack.orientation = NSUserInterfaceLayoutOrientationVertical;
                    blkStack.alignment = NSLayoutAttributeLeading;
                    blkStack.spacing = 6.0;
                    blkStack.translatesAutoresizingMaskIntoConstraints = NO;
                    tv.translatesAutoresizingMaskIntoConstraints = NO;
                    [blkStack addArrangedSubview:tv];
                    [tv.widthAnchor constraintEqualToAnchor:blkStack.widthAnchor].active = YES;

                    if (!metaCaption.empty()) {
                        NSTextField* srcLbl = [NSTextField labelWithString:macui::nsFromUtf8(metaCaption)];
                        srcLbl.font = macui::uiFont(11.0, NSFontWeightRegular);
                        srcLbl.textColor = macui::toNsColor(pal.textMuted);
                        srcLbl.lineBreakMode = NSLineBreakByTruncatingTail;
                        [srcLbl setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
                        [blkStack addArrangedSubview:srcLbl];
                    }

                    if (model.hasMultipleDicts) {
                        NSBox* card = [[NSBox alloc] init];
                        card.boxType = NSBoxCustom;
                        card.titlePosition = NSNoTitle;
                        card.cornerRadius = 10.0;
                        card.borderWidth = 0.5;
                        card.contentViewMargins = NSMakeSize(14, 11);
                        card.fillColor = [NSColor colorWithName:nil dynamicProvider:^NSColor*(NSAppearance* app) {
                            return macui::isDarkAppearance(app)
                                ? [NSColor colorWithSRGBRed:1.0 green:1.0 blue:1.0 alpha:0.045]
                                : [NSColor colorWithSRGBRed:0.0 green:0.0 blue:0.0 alpha:0.028];
                        }];
                        card.borderColor = macui::adaptiveHairlineColor();
                        [card.contentView addSubview:blkStack];
                        [NSLayoutConstraint activateConstraints:@[
                            [blkStack.topAnchor constraintEqualToAnchor:card.contentView.topAnchor],
                            [blkStack.bottomAnchor constraintEqualToAnchor:card.contentView.bottomAnchor],
                            [blkStack.leadingAnchor constraintEqualToAnchor:card.contentView.leadingAnchor],
                            [blkStack.trailingAnchor constraintEqualToAnchor:card.contentView.trailingAnchor],
                        ]];
                        addFullWidth(card);
                    } else {
                        addFullWidth(blkStack);
                    }
                }
            } else if (aiLoading) {
                NSTextField* missLbl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(
                    trUtf8(lang, StrId::MainWordMissingLoading))];
                missLbl.font = macui::uiFont(13.5, NSFontWeightRegular);
                missLbl.textColor = macui::toNsColor(pal.textMuted);
                addFullWidth(missLbl);
            } else if (!(hasAi && currentAi.ok)) {
                NSTextField* missLbl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(
                    trUtf8(lang, StrId::PopupNotFound))];
                missLbl.font = macui::uiFont(13.5, NSFontWeightRegular);
                missLbl.textColor = macui::toNsColor(pal.textMuted);
                addFullWidth(missLbl);
            }

            // 4) Merged Chronological Context & Example List (latest on top!)
            std::vector<LookupContextEntry> displayContexts = currentContexts;
            if (displayContexts.empty() && hasAi && currentAi.ok) {
                displayContexts.push_back({ currentTimestampMs, currentAi.sentence.text, true, currentAi });
            }
            bool anyAiCtx = false, anySentCtx = false;
            for (const auto& ce : displayContexts) {
                if (ce.hasAi && ce.ai.ok) {
                    anyAiCtx = true;
                    if (ce.ai.hasSentence()) anySentCtx = true;
                } else if (!ce.sourceSentence.empty()) {
                    anySentCtx = true;
                }
            }
            const bool showAiSection = aiLoading || !displayContexts.empty() ||
                                       !currentAi.errorMessage.empty() ||
                                       (!anyAiCtx && isAiEffectivelyConfigured(cfg));
            if (showAiSection) {
                NSBox* sep = macui::makeHairlineSeparator();
                addFullWidth(sep);

                if (aiLoading) {
                    NSStackView* loadRow = [[NSStackView alloc] init];
                    loadRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
                    loadRow.alignment = NSLayoutAttributeCenterY;
                    loadRow.spacing = 8.0;
                    NSProgressIndicator* spin = [[NSProgressIndicator alloc] init];
                    spin.style = NSProgressIndicatorStyleSpinning;
                    spin.controlSize = NSControlSizeSmall;
                    [spin startAnimation:nil];
                    std::string mdl = cfg.ai.effectivePrimaryModel();
                    NSTextField* loadLbl = [NSTextField labelWithString:macui::nsFromUtf8(
                        trFmtUtf8(lang, StrId::MainAiAnalyzingFmt, mdl.empty() ? (aiStatusText.empty() ? "AI" : aiStatusText) : mdl))];
                    loadLbl.font = macui::uiFont(13.0, NSFontWeightRegular);
                    loadLbl.textColor = macui::toNsColor(pal.textMuted);
                    [loadRow addArrangedSubview:spin];
                    [loadRow addArrangedSubview:loadLbl];
                    addFullWidth(loadRow);
                } else if (!displayContexts.empty()) {
                    const int64_t nowMs = LookupHistoryStore::nowEpochMs();
                    NSStackView* aiHdrRow = [[NSStackView alloc] init];
                    aiHdrRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
                    aiHdrRow.alignment = NSLayoutAttributeCenterY;
                    aiHdrRow.spacing = 8.0;
                    StrId hdrId = anyAiCtx
                        ? (anySentCtx ? StrId::MainAiWordHeader : StrId::PopupAiContextHeader)
                        : StrId::MainCapturedContext;
                    NSTextField* aiHdr = [NSTextField labelWithString:macui::nsFromUtf8(trUtf8(lang, hdrId))];
                    aiHdr.font = macui::uiFont(12.0, NSFontWeightSemibold);
                    aiHdr.textColor = macui::toNsColor(anyAiCtx ? pal.accentText : pal.textMuted);
                    [aiHdrRow addArrangedSubview:aiHdr];

                    if (displayContexts.size() == 1) {
                        std::string meta;
                        if (displayContexts[0].hasAi && !displayContexts[0].ai.providerLabel.empty()) {
                            meta = displayContexts[0].ai.providerLabel;
                        }
                        std::string rel = LookupHistoryStore::formatRelativeTime(displayContexts[0].timestampMs, nowMs, lang);
                        if (!rel.empty()) {
                            if (!meta.empty()) meta += "  \xC2\xB7  ";
                            meta += rel;
                        }
                        if (!meta.empty()) {
                            NSTextField* prov = [NSTextField labelWithString:macui::nsFromUtf8("\xC2\xB7  " + meta)];
                            prov.font = macui::uiFont(11.5, NSFontWeightRegular);
                            prov.textColor = macui::toNsColor(pal.textMuted);
                            prov.lineBreakMode = NSLineBreakByTruncatingTail;
                            [prov setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
                            [aiHdrRow addArrangedSubview:prov];
                        }
                    }
                    addFullWidth(aiHdrRow);

                    const bool multi = displayContexts.size() > 1;
                    for (size_t ci = 0; ci < displayContexts.size(); ++ci) {
                        const auto& ce = displayContexts[ci];
                        if (ci > 0) {
                            addFullWidth(macui::makeHairlineSeparator());
                        }
                        if (multi) {
                            std::string meta = LookupHistoryStore::formatRelativeTime(ce.timestampMs, nowMs, lang);
                            if (ce.hasAi && !ce.ai.providerLabel.empty()) {
                                if (!meta.empty()) meta += "  \xC2\xB7  ";
                                meta += ce.ai.providerLabel;
                            }
                            if (!meta.empty()) {
                                NSTextField* metaLbl = [NSTextField labelWithString:macui::nsFromUtf8(meta)];
                                metaLbl.font = macui::uiFont(11.5, NSFontWeightRegular);
                                metaLbl.textColor = macui::toNsColor(pal.textMuted);
                                addFullWidth(metaLbl);
                            }
                        }
                        if (ce.hasAi && ce.ai.ok) {
                            if (!ce.ai.contextMeaning.empty()) {
                                NSTextField* ctxLbl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(ce.ai.contextMeaning)];
                                ctxLbl.font = macui::uiFont(14.0, NSFontWeightRegular);
                                ctxLbl.textColor = macui::toNsColor(pal.textPrimary);
                                ctxLbl.selectable = YES;
                                addFullWidth(ctxLbl);
                            }
                            if (ce.ai.hasSentence()) {
                                addSentenceView(ce.ai.sentence, ce.ai.translation, ce.ai.alignments, dark, false, ce.ai.sourceLang);
                            }
                        } else if (!ce.sourceSentence.empty()) {
                            HighlightedText srcOnly = highlightWordInSentence(ce.sourceSentence, hw);
                            addSentenceView(srcOnly, {}, {}, dark, false);
                        }
                    }

                    if (!anyAiCtx && isAiEffectivelyConfigured(cfg) && cbs.onAiQuery) {
                        NSButton* genBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::MainGenerateAiBtn))
                                                              target:delegate
                                                              action:@selector(onGenerateAiAction:)];
                        genBtn.bordered = NO;
                        genBtn.image = macui::symbolImage(@"sparkles", nil, 12.0);
                        genBtn.imagePosition = NSImageLeading;
                        genBtn.font = macui::uiFont(12.5, NSFontWeightMedium);
                        genBtn.contentTintColor = macui::toNsColor(pal.accentText);
                        [detailStack addArrangedSubview:genBtn];
                    }
                } else if (!currentAi.errorMessage.empty()) {
                    NSTextField* errLbl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(
                        trFmtUtf8(lang, StrId::PopupAiErrorFmt, currentAi.errorMessage))];
                    errLbl.font = macui::uiFont(12.5, NSFontWeightRegular);
                    errLbl.textColor = macui::toNsColor(pal.warning);
                    addFullWidth(errLbl);
                } else if (isAiEffectivelyConfigured(cfg) && cbs.onAiQuery) {
                    NSButton* genBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::MainGenerateAiBtn))
                                                          target:delegate
                                                          action:@selector(onGenerateAiAction:)];
                    genBtn.bordered = NO;
                    genBtn.image = macui::symbolImage(@"sparkles", nil, 12.0);
                    genBtn.imagePosition = NSImageLeading;
                    genBtn.font = macui::uiFont(12.5, NSFontWeightMedium);
                    genBtn.contentTintColor = macui::toNsColor(pal.accentText);
                    [detailStack addArrangedSubview:genBtn];
                }
            }
        } else {
            // Sentence Translation Detail View (all actions merged inline — no floating top-right button!)
            NSStackView* aiHdrRow = [[NSStackView alloc] init];
            aiHdrRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
            aiHdrRow.alignment = NSLayoutAttributeCenterY;
            aiHdrRow.spacing = 8.0;

            NSTextField* aiHdr = [NSTextField labelWithString:macui::nsFromUtf8(trUtf8(lang, StrId::MainAiSentenceHeader))];
            aiHdr.font = macui::uiFont(12.5, NSFontWeightSemibold);
            aiHdr.textColor = macui::toNsColor(pal.accentText);
            [aiHdrRow addArrangedSubview:aiHdr];

            if (hasAi && currentAi.ok && !currentAi.providerLabel.empty()) {
                NSTextField* prov = [NSTextField labelWithString:macui::nsFromUtf8("\xC2\xB7  " + currentAi.providerLabel)];
                prov.font = macui::uiFont(11.5, NSFontWeightRegular);
                prov.textColor = macui::toNsColor(pal.textMuted);
                prov.lineBreakMode = NSLineBreakByTruncatingTail;
                [prov setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
                [aiHdrRow addArrangedSubview:prov];
            }
            addFullWidth(aiHdrRow);

            if (aiLoading) {
                NSTextField* qLbl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(currentQuery)];
                qLbl.font = macui::uiFont(14.5, NSFontWeightRegular);
                qLbl.textColor = macui::toNsColor(pal.textPrimary);
                qLbl.selectable = YES;
                addFullWidth(qLbl);

                NSStackView* loadRow = [[NSStackView alloc] init];
                loadRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
                loadRow.alignment = NSLayoutAttributeCenterY;
                loadRow.spacing = 8.0;
                NSProgressIndicator* spin = [[NSProgressIndicator alloc] init];
                spin.style = NSProgressIndicatorStyleSpinning;
                spin.controlSize = NSControlSizeSmall;
                [spin startAnimation:nil];
                std::string mdl = cfg.ai.effectivePrimaryModel();
                NSTextField* loadLbl = [NSTextField labelWithString:macui::nsFromUtf8(
                    trFmtUtf8(lang, StrId::MainAiAnalyzingFmt, mdl.empty() ? "AI" : mdl))];
                loadLbl.font = macui::uiFont(13.0, NSFontWeightRegular);
                loadLbl.textColor = macui::toNsColor(pal.textMuted);
                [loadRow addArrangedSubview:spin];
                [loadRow addArrangedSubview:loadLbl];
                addFullWidth(loadRow);
            } else if (hasAi && currentAi.ok) {
                HighlightedText srcHt = currentAi.sentence.text.empty() ? HighlightedText{ currentQuery, {} } : currentAi.sentence;
                addSentenceView(srcHt, currentAi.translation, currentAi.alignments, dark, true, currentAi.sourceLang);

                if (!currentAi.contextMeaning.empty()) {
                    NSTextField* noteLbl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(
                        std::string(trUtf8(lang, StrId::MainNotePrefix)) + currentAi.contextMeaning)];
                    noteLbl.font = macui::uiFont(13.5, NSFontWeightRegular);
                    noteLbl.textColor = macui::toNsColor(pal.textSecondary);
                    noteLbl.selectable = YES;
                    addFullWidth(noteLbl);
                }
            } else {
                HighlightedText srcOnly{ currentQuery, {} };
                addSentenceView(srcOnly, {}, {}, dark, true);
                if (!currentAi.errorMessage.empty()) {
                    NSTextField* errLbl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(
                        trFmtUtf8(lang, StrId::PopupAiErrorFmt, currentAi.errorMessage))];
                    errLbl.font = macui::uiFont(12.5, NSFontWeightRegular);
                    errLbl.textColor = macui::toNsColor(pal.warning);
                    addFullWidth(errLbl);
                } else if (isAiEffectivelyConfigured(cfg) && cbs.onAiQuery) {
                    NSButton* genBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::MainGenerateAiBtn))
                                                          target:delegate
                                                          action:@selector(onGenerateAiAction:)];
                    genBtn.bordered = NO;
                    genBtn.image = macui::symbolImage(@"sparkles", nil, 12.0);
                    genBtn.imagePosition = NSImageLeading;
                    genBtn.font = macui::uiFont(12.5, NSFontWeightMedium);
                    genBtn.contentTintColor = macui::toNsColor(pal.accentText);
                    [detailStack addArrangedSubview:genBtn];
                }
            }
        }
    }

    void addSentenceView(const HighlightedText& src,
                         const HighlightedText& tr,
                         const std::vector<WordAlignment>& alignments,
                         bool dark,
                         bool includeCopyIcon,
                         const std::string& srcLangHint = {}) {
        HoverDictMainSentenceView* sv = [[HoverDictMainSentenceView alloc] initWithFrame:NSMakeRect(0, 0, 640, 64)];
        sv.showCopyAction = includeCopyIcon ? YES : NO;
        sv.copiedFeedback = copiedFeedback ? YES : NO;
        sv.sentencePulsing = speaker.isSentencePulsing() ? YES : NO;
        [sv configureWithSentence:src translation:tr alignments:alignments dark:dark];
        std::string speakSentText = src.text;
        std::string sentSrcLang = !srcLangHint.empty()
            ? srcLangHint
            : inferContextualSourceLanguage(currentQuery, src.text, currentDict.phonetic, cfg.sourceLanguages);
        std::string trLang = normalizeLanguageHintTag(cfg.targetLanguage);
        __weak HoverDictMainSentenceView* weakSv = sv;
        sv.onSpeakSentence = ^{
            if (!cbs.onSpeak || speakSentText.empty()) return;
            speakingSentenceView = weakSv;
            auto stopFn = [this]() { if (cbs.onStopSpeak) cbs.onStopSpeak(); };
            speaker.clickSentence(speakSentText, cbs.onSpeak, stopFn, sentSrcLang);
            syncSpeakerVisuals();
        };
        sv.onSpeakWord = ^(const std::string& w, bool isTranslation) {
            if (!cbs.onSpeak || w.empty()) return;
            speaker.clickInlineWord(w, cbs.onSpeak, isTranslation ? trLang : sentSrcLang);
            syncSpeakerVisuals();
        };
        sv.onCopy = ^{
            performCopy();
        };
        activeSentenceViews.push_back(sv);
        sv.translatesAutoresizingMaskIntoConstraints = NO;
        [detailStack addArrangedSubview:sv];
        [sv.widthAnchor constraintEqualToAnchor:detailStack.widthAnchor constant:-44.0].active = YES;
    }

    void syncSpeakerVisuals() {
        if (inlineWordSpeakBtn) {
            inlineWordSpeakBtn.activeTint = speaker.isWordPulsing() ? YES : NO;
            [inlineWordSpeakBtn refreshAppearance];
        }
        const bool sentPulsing = speaker.isSentencePulsing();
        for (HoverDictMainSentenceView* sv : activeSentenceViews) {
            if (!sv) continue;
            sv.sentencePulsing = (sentPulsing && (speakingSentenceView == nil || sv == speakingSentenceView)) ? YES : NO;
            [sv setNeedsDisplay:YES];
        }
    }

    void performCopy() {
        std::string text = LookupHistoryStore::formatPlainTextForCopy(
            currentQuery, displayIsSentence, currentDict, hasAi ? &currentAi : nullptr, cfg.targetLanguage);
        if (text.empty()) return;
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        [pb setString:macui::nsFromUtf8(text) forType:NSPasteboardTypeString];

        copiedFeedback = true;
        uint64_t tok = ++copiedFeedbackToken;
        if (inlineCopyBtn) {
            UiLang lang = resolveUiLanguage(cfg.uiLanguage);
            inlineCopyBtn.image = macui::symbolImage(@"checkmark", nil, 12.0);
            inlineCopyBtn.toolTip = macui::nsFromUtf8(trUtf8(lang, StrId::Copied));
            inlineCopyBtn.activeTint = YES;
            [inlineCopyBtn refreshAppearance];
            inlineCopyBtn.contentTintColor = [NSColor systemGreenColor];
        }
        for (HoverDictMainSentenceView* sv : activeSentenceViews) {
            if (sv && sv.showCopyAction) {
                sv.copiedFeedback = YES;
                [sv setNeedsDisplay:YES];
            }
        }
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(1.1 * NSEC_PER_SEC)),
                       dispatch_get_main_queue(), ^{
            if (copiedFeedbackToken != tok) return;
            copiedFeedback = false;
            if (inlineCopyBtn) {
                UiLang lang = resolveUiLanguage(cfg.uiLanguage);
                inlineCopyBtn.image = macui::symbolImage(@"doc.on.doc", nil, 12.0);
                inlineCopyBtn.toolTip = macui::nsFromUtf8(trUtf8(lang, StrId::Copy));
                inlineCopyBtn.activeTint = NO;
                [inlineCopyBtn refreshAppearance];
            }
            for (HoverDictMainSentenceView* sv : activeSentenceViews) {
                if (sv && sv.showCopyAction) {
                    sv.copiedFeedback = NO;
                    [sv setNeedsDisplay:YES];
                }
            }
        });
    }

    void selectHistoryItem(uint64_t id, bool scrollToTop = true, bool rebuildRail = false, bool scrollRailToStart = false) {
        const LookupHistoryItem* item = history ? history->findById(id) : nullptr;
        if (!item) {
            clearDisplayState();
            rebuildHistoryRail(true);
            rebuildDetailView();
            return;
        }
        selectedHistoryId = item->id;
        activeReqId = 0; // Never regenerate LLM when selecting cached history!
        aiLoading = false;
        hasDisplay = true;
        displayIsSentence = item->isSentence;
        currentQuery = item->query;
        currentOrigin = item->origin;
        currentLookupCount = std::max(1, item->lookupCount);
        currentContexts = item->contexts;
        currentTimestampMs = item->timestampMs;
        hasAi = item->hasAi && item->ai.ok;
        currentAi = hasAi ? item->ai : AiExplainResult{};
        currentDict = DictEntry{};
        speaker.reset();
        copiedFeedback = false;

        if (!displayIsSentence && cbs.onOfflineLookup) {
            currentDict = cbs.onOfflineLookup(currentQuery);
            if (hasAi) {
                if (currentDict.headword.empty()) currentDict.headword = currentDict.queriedWord = currentQuery;
                applyAiDictionaryGaps(currentDict, currentAi, cfg.targetLanguage, cbs.onOfflineLookup);
            }
        }
        if (rebuildRail) rebuildHistoryRail(scrollRailToStart);
        else syncPillSelectionStates();
        rebuildDetailView();
        if (scrollToTop && resultScroll) {
            [resultScroll.contentView scrollToPoint:NSZeroPoint];
            [resultScroll reflectScrolledClipView:resultScroll.contentView];
        }
    }

    void clearDisplayState() {
        selectedHistoryId = 0;
        activeReqId = 0;
        hasDisplay = false;
        displayIsSentence = false;
        aiLoading = false;
        hasAi = false;
        currentQuery.clear();
        currentDict = {};
        currentAi = {};
        currentLookupCount = 0;
        currentContexts.clear();
        currentTimestampMs = 0;
        speaker.reset();
    }

    void executeLookup(const std::string& raw) {
        std::string q = trimAscii(raw);
        if (q.empty()) {
            clearDisplayState();
            rebuildHistoryRail(false);
            rebuildDetailView();
            return;
        }
        const bool isSent = (q.find(' ') != std::string::npos || q.size() > 40);
        currentQuery = q;
        hasDisplay = true;
        displayIsSentence = isSent;
        hasAi = false;
        currentAi = {};
        currentDict = {};
        currentOrigin = LookupOrigin::ManualSearch;
        currentLookupCount = 0;
        currentContexts.clear();
        currentTimestampMs = LookupHistoryStore::nowEpochMs();
        speaker.reset();
        copiedFeedback = false;

        if (!isSent && cbs.onOfflineLookup) {
            currentDict = cbs.onOfflineLookup(q);
        }

        uint64_t reqId = 0;
        if (isAiEffectivelyConfigured(cfg) && cbs.onAiQuery) {
            aiLoading = true;
            reqId = ++nextReqId;
            activeReqId = reqId;
        } else {
            aiLoading = false;
            activeReqId = 0;
        }

        if (cfg.historyEnabled && cbs.onRecordManualSearch) {
            selectedHistoryId = cbs.onRecordManualSearch(reqId, q, isSent, isSent ? nullptr : &currentDict);
            if (selectedHistoryId != 0 && history) {
                if (const auto* it = history->findById(selectedHistoryId)) {
                    currentLookupCount = std::max(1, it->lookupCount);
                    currentContexts = it->contexts;
                }
            }
        } else {
            selectedHistoryId = 0;
        }

        if (reqId != 0 && cbs.onAiQuery) {
            cbs.onAiQuery(reqId, q);
        }
        rebuildHistoryRail(true);
        rebuildDetailView();
        if (resultScroll) {
            [resultScroll.contentView scrollToPoint:NSZeroPoint];
            [resultScroll reflectScrolledClipView:resultScroll.contentView];
        }
    }

    void requestOnDemandAiForCurrent() {
        if (!hasDisplay || currentQuery.empty() || aiLoading || !isAiEffectivelyConfigured(cfg) || !cbs.onAiQuery) return;
        uint64_t reqId = ++nextReqId;
        activeReqId = reqId;
        aiLoading = true;
        hasAi = false;
        currentAi = {};
        if (selectedHistoryId != 0 && cbs.onBindManualAiToItem) {
            cbs.onBindManualAiToItem(reqId, selectedHistoryId);
        }
        cbs.onAiQuery(reqId, currentQuery);
        rebuildDetailView();
    }

    void deleteHistoryItem(uint64_t id) {
        if (!cbs.onDeleteHistory || !history) return;
        bool wasSelected = (selectedHistoryId == id);
        cbs.onDeleteHistory(id);

        if (wasSelected) {
            if (searchField) searchField.stringValue = @"";
            clearDisplayState();
        }
        rebuildHistoryRail(false);
        rebuildDetailView();
    }

    void clearAllHistory() {
        if (!cbs.onClearHistory) return;
        cbs.onClearHistory();
        if (searchField) searchField.stringValue = @"";
        clearDisplayState();
        rebuildHistoryRail(true);
        rebuildDetailView();
    }
};

} // namespace hoverdict

@implementation HoverDictMainDelegate

- (void)onLookupAction:(id)sender {
    (void)sender;
    if (!self.owner || !self.owner->searchField) return;
    self.owner->executeLookup(hoverdict::macui::utf8FromNs(self.owner->searchField.stringValue));
}

- (void)onHoverToggleAction:(id)sender {
    (void)sender;
    if (self.owner && self.owner->cbs.onToggleHoverEnabled) self.owner->cbs.onToggleHoverEnabled();
}

- (void)onLiveCaptionAction:(id)sender {
    (void)sender;
    if (self.owner && self.owner->cbs.onToggleLiveCaption) self.owner->cbs.onToggleLiveCaption();
}

- (void)onSnipAction:(id)sender {
    (void)sender;
    if (self.owner && self.owner->cbs.onStartSnip) self.owner->cbs.onStartSnip();
}

- (void)onSettingsAction:(id)sender {
    (void)sender;
    if (self.owner && self.owner->cbs.onOpenSettings) self.owner->cbs.onOpenSettings();
}

- (void)onOnboardingAction:(id)sender {
    (void)sender;
    if (self.owner && self.owner->cbs.onOpenOnboarding) self.owner->cbs.onOpenOnboarding();
}

- (void)onSpeakWordAction:(id)sender {
    (void)sender;
    if (!self.owner || !self.owner->cbs.onSpeak) return;
    std::string w = !self.owner->currentDict.headword.empty() ? self.owner->currentDict.headword : self.owner->currentQuery;
    self.owner->speaker.clickWord(w, self.owner->cbs.onSpeak, self.owner->activeSourceLang());
    self.owner->syncSpeakerVisuals();
}

- (void)onCopyResultAction:(id)sender {
    (void)sender;
    if (self.owner) self.owner->performCopy();
}

- (void)onLemmaAction:(id)sender {
    (void)sender;
    if (!self.owner || self.owner->currentDict.lemma.empty()) return;
    std::string lemma = self.owner->currentDict.lemma;
    if (self.owner->searchField) self.owner->searchField.stringValue = hoverdict::macui::nsFromUtf8(lemma);
    self.owner->executeLookup(lemma);
}

- (void)onGenerateAiAction:(id)sender {
    (void)sender;
    if (self.owner) self.owner->requestOnDemandAiForCurrent();
}

- (void)windowDidBecomeKey:(NSNotification*)notification {
    (void)notification;
    if (self.owner && self.owner->historyRailView) {
        [self.owner->historyRailView syncHoverFromCursor];
    }
}

- (void)windowDidResignKey:(NSNotification*)notification {
    (void)notification;
    if (self.owner && self.owner->historyRailView) {
        [self.owner->historyRailView clearHover];
    }
}

- (void)windowDidMiniaturize:(NSNotification*)notification {
    (void)notification;
    if (self.owner) {
        self.owner->cleanupForHideOrMiniaturize(false);
    }
}

- (void)applicationDidHide:(NSNotification*)notification {
    (void)notification;
    if (self.owner) {
        self.owner->cleanupForHideOrMiniaturize(false);
    }
}

// ---- NSToolbarDelegate ----

- (NSArray<NSToolbarItemIdentifier>*)toolbarDefaultItemIdentifiers:(NSToolbar*)toolbar {
    (void)toolbar;
    return @[ NSToolbarFlexibleSpaceItemIdentifier, kTbHoverToggle, kTbLiveCaption, kTbSnip, kTbSettings ];
}

- (NSArray<NSToolbarItemIdentifier>*)toolbarAllowedItemIdentifiers:(NSToolbar*)toolbar {
    return [self toolbarDefaultItemIdentifiers:toolbar];
}

- (NSToolbarItem*)toolbar:(NSToolbar*)toolbar
    itemForItemIdentifier:(NSToolbarItemIdentifier)itemIdentifier
willBeInsertedIntoToolbar:(BOOL)flag {
    (void)toolbar; (void)flag;
    if (!self.owner) return nil;
    if ([itemIdentifier isEqualToString:kTbHoverToggle]) {
        NSToolbarItem* item = [[NSToolbarItem alloc] initWithItemIdentifier:itemIdentifier];
        item.bordered = YES;
        item.target = self;
        item.action = @selector(onHoverToggleAction:);
        item.image = hoverdict::macui::symbolImage(@"cursorarrow.rays");
        self.owner->hoverToggleItem = item;
        return item;
    }
    if ([itemIdentifier isEqualToString:kTbLiveCaption]) {
        NSToolbarItem* item = [[NSToolbarItem alloc] initWithItemIdentifier:itemIdentifier];
        item.bordered = YES;
        item.target = self;
        item.action = @selector(onLiveCaptionAction:);
        item.image = hoverdict::macui::symbolImage(@"captions.bubble");
        self.owner->liveCaptionItem = item;
        return item;
    }
    if ([itemIdentifier isEqualToString:kTbSnip]) {
        NSToolbarItem* item = [[NSToolbarItem alloc] initWithItemIdentifier:itemIdentifier];
        item.bordered = YES;
        item.target = self;
        item.action = @selector(onSnipAction:);
        item.image = hoverdict::macui::symbolImage(@"viewfinder");
        self.owner->snipItem = item;
        return item;
    }
    if ([itemIdentifier isEqualToString:kTbSettings]) {
        NSToolbarItem* item = [[NSToolbarItem alloc] initWithItemIdentifier:itemIdentifier];
        item.bordered = YES;
        item.target = self;
        item.action = @selector(onSettingsAction:);
        item.image = hoverdict::macui::symbolImage(@"gearshape");
        self.owner->settingsItem = item;
        return item;
    }
    return nil;
}

- (BOOL)windowShouldClose:(NSWindow*)sender {
    if (self.owner) {
        self.owner->open = false;
        self.owner->cleanupForHideOrMiniaturize(true);
    }
    [sender orderOut:nil];
    if (self.owner && self.owner->cbs.onWindowClosed) {
        self.owner->cbs.onWindowClosed();
    }
    return NO;
}

@end

namespace hoverdict {

MacMainWindow::MacMainWindow() : impl_(std::make_unique<Impl>()) {}
MacMainWindow::~MacMainWindow() {
    @autoreleasepool {
        if (impl_ && impl_->delegate) {
            [[NSNotificationCenter defaultCenter] removeObserver:impl_->delegate];
        }
    }
    close();
}

void MacMainWindow::init(const AppConfig& cfg, size_t totalDictEntries, const LookupHistoryStore* history,
                         Callbacks cbs, bool hasSystemDict) {
    impl_->cfg = cfg;
    impl_->totalDictEntries = totalDictEntries;
    impl_->history = history;
    impl_->hasSystemDict = hasSystemDict;
    impl_->cbs = std::move(cbs);
}

void MacMainWindow::showAndFocus() {
    @autoreleasepool {
        const bool wasOpen = (impl_->window != nil && (impl_->open || impl_->window.isVisible || impl_->window.isMiniaturized));
        impl_->open = true;
        impl_->ensureWindow();
        impl_->refreshUiLabels();
        if (!wasOpen) {
            if (impl_->searchField) impl_->searchField.stringValue = @"";
            impl_->clearDisplayState();
            impl_->rebuildHistoryRail(true);
            impl_->rebuildDetailView();
        } else {
            impl_->rebuildHistoryRail(false);
        }
        macui::presentStandardWindow(impl_->window);
        [impl_->window makeFirstResponder:impl_->searchField];
    }
}

void MacMainWindow::close() {
    @autoreleasepool {
        if (impl_) {
            impl_->open = false;
            impl_->cleanupForHideOrMiniaturize(true);
            if (impl_->window) [impl_->window orderOut:nil];
        }
    }
}

bool MacMainWindow::isOpen() const {
    return impl_ && impl_->open;
}

bool MacMainWindow::isVisible() const {
    return impl_ && impl_->window && impl_->window.isVisible;
}

bool MacMainWindow::isMinimized() const {
    return impl_ && impl_->window && impl_->window.isMiniaturized;
}

bool MacMainWindow::isHistoryRailVisible() const {
    return impl_ && impl_->historyRailView && !impl_->historyRailView.hidden;
}

void MacMainWindow::updateConfig(const AppConfig& cfg, size_t totalDictEntries, bool hasSystemDict) {
    const AppConfig prev = impl_->cfg;
    const size_t prevEntries = impl_->totalDictEntries;
    const bool prevHasSys = impl_->hasSystemDict;

    impl_->cfg = cfg;
    impl_->totalDictEntries = totalDictEntries;
    impl_->hasSystemDict = hasSystemDict;

    const bool themeChanged = (prev.theme != cfg.theme);
    const bool langChanged = (prev.uiLanguage != cfg.uiLanguage);
    const bool dictStateChanged = (prev.dictionaries != cfg.dictionaries) ||
                                  (prev.useSystemDictionary != cfg.useSystemDictionary) ||
                                  (prev.dictMatchMode != cfg.dictMatchMode) ||
                                  (prev.ttsAccent != cfg.ttsAccent) ||
                                  (prevEntries != totalDictEntries) ||
                                  (prevHasSys != hasSystemDict);
    const bool labelsChanged = langChanged ||
                               (prev.enabled != cfg.enabled) ||
                               (prev.shortcutVks != cfg.shortcutVks) ||
                               (prev.holdMs != cfg.holdMs) ||
                               (prev.ai != cfg.ai) ||
                               (prevEntries != totalDictEntries) ||
                               (prevHasSys != hasSystemDict);
    const bool historyVisChanged = (prev.historyEnabled != cfg.historyEnabled) || langChanged;
    const bool detailChanged = themeChanged || langChanged || dictStateChanged ||
                               (prev.targetLanguage != cfg.targetLanguage);

    @autoreleasepool {
        if (impl_->window) {
            bool clearedSelection = false;
            if (!impl_->cfg.historyEnabled && impl_->selectedHistoryId != 0) {
                impl_->clearDisplayState();
                clearedSelection = true;
            }
            if (themeChanged) impl_->applyThemeAppearance();
            if (labelsChanged) impl_->refreshUiLabels();
            if (dictStateChanged && impl_->hasDisplay && !impl_->displayIsSentence && impl_->cbs.onOfflineLookup) {
                impl_->currentDict = impl_->cbs.onOfflineLookup(impl_->currentQuery);
                if (impl_->hasAi && impl_->currentAi.ok) {
                    if (impl_->currentDict.headword.empty()) {
                        impl_->currentDict.headword = impl_->currentDict.queriedWord = impl_->currentQuery;
                    }
                    applyAiDictionaryGaps(impl_->currentDict, impl_->currentAi, impl_->cfg.targetLanguage, impl_->cbs.onOfflineLookup);
                }
            }
            if (historyVisChanged || clearedSelection) impl_->rebuildHistoryRail(false);
            if (detailChanged || clearedSelection) impl_->rebuildDetailView();
        }
    }
}

void MacMainWindow::setAiServerStatus(const std::string& statusText, bool ready) {
    impl_->aiStatusText = statusText;
    impl_->aiStatusReady = ready;
    @autoreleasepool {
        if (impl_->window) impl_->refreshUiLabels();
    }
}

void MacMainWindow::applyAiResult(uint64_t reqId, const AiExplainResult& ai,
                                  const DictEntry* correctedDict, uint64_t resolvedHistoryId) {
    if (reqId != impl_->activeReqId) return;
    impl_->aiLoading = false;
    impl_->currentAi = ai;
    impl_->hasAi = ai.ok;
    bool wordReplaced = false;
    if (ai.ok && !impl_->displayIsSentence) {
        if (correctedDict && !correctedDict->headword.empty()) {
            impl_->currentDict = *correctedDict;
            impl_->currentQuery = impl_->currentDict.headword;
            wordReplaced = true;
        } else if (!impl_->currentQuery.empty()) {
            if (impl_->currentDict.headword.empty()) impl_->currentDict.headword = impl_->currentDict.queriedWord = impl_->currentQuery;
            applyAiDictionaryGaps(impl_->currentDict, impl_->currentAi, impl_->cfg.targetLanguage, impl_->cbs.onOfflineLookup);
        }
    }
    if (resolvedHistoryId != 0) {
        impl_->selectedHistoryId = resolvedHistoryId;
    }
    if (impl_->selectedHistoryId != 0 && impl_->history) {
        if (const auto* item = impl_->history->findById(impl_->selectedHistoryId)) {
            impl_->currentLookupCount = std::max(1, item->lookupCount);
            impl_->currentContexts = item->contexts;
        }
    } else if (ai.ok && !impl_->displayIsSentence) {
        LookupContextEntry ce;
        ce.timestampMs = impl_->currentTimestampMs;
        ce.sourceSentence = ai.sentence.text;
        ce.hasAi = true;
        ce.ai = ai;
        impl_->currentContexts = { std::move(ce) };
    }
    @autoreleasepool {
        if (impl_->window) {
            impl_->rebuildHistoryRail(wordReplaced);
            impl_->rebuildDetailView();
        }
    }
}

void MacMainWindow::cancelPendingAiLoading() {
    @autoreleasepool {
        if (!impl_ || !impl_->aiLoading) return;
        impl_->aiLoading = false;
        ++impl_->activeReqId;
        if (impl_->window) {
            stopProgressIndicatorsInView(impl_->detailStack);
            impl_->rebuildDetailView();
        }
    }
}

void MacMainWindow::onHistoryUpdated(uint64_t affectedId, bool scrollRailToStart) {
    @autoreleasepool {
        if (!impl_->window) return;
        // Adding to history only updates the pill rail — never hijacks the welcome page or current view.
        // If the user already opened this exact item while its background AI/alignment was finishing, refresh it.
        if (affectedId != 0 && impl_->selectedHistoryId == affectedId && impl_->hasDisplay) {
            impl_->selectHistoryItem(affectedId, false, true, false);
        } else {
            impl_->rebuildHistoryRail(scrollRailToStart);
        }
    }
}

void MacMainWindow::onTtsStateChanged(uint64_t gen, bool speaking) {
    if (impl_->speaker.onTtsState(gen, speaking)) {
        @autoreleasepool {
            if (impl_->window) impl_->syncSpeakerVisuals();
        }
    }
}

void MacMainWindow::setLiveCaptionActive(bool active) {
    if (impl_->liveCaptionActive == active) return;
    impl_->liveCaptionActive = active;
    @autoreleasepool {
        if (impl_->window) impl_->refreshUiLabels();
    }
}

void MacMainWindow::refreshPermissionsBanner() {
    @autoreleasepool {
        if (impl_->window) impl_->refreshBanner();
    }
}

} // namespace hoverdict
