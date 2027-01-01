#pragma once

#include "common/key_codes.h"
#include "common/types.h"
#include "ui/theme_tokens.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <string>
#include <vector>

// Standard NSWindow subclass for HoverDict desktop windows with transparent titlebars.
// Prevents a macOS 26/27 AppKit bug where titlebarAppearsTransparent = YES causes a redundant
// performWindowDragWithEvent: call on top of WindowServer's already-started server-side drag,
// which breaks _windowIsBeingMoved and causes cross-monitor drags to jump.
@interface HoverDictStandardWindow : NSWindow
@end

namespace hoverdict {
namespace macui {

inline NSString* nsFromUtf8(const std::string& s) {
    if (s.empty()) return @"";
    NSString* ns = [[NSString alloc] initWithBytes:s.data() length:s.size() encoding:NSUTF8StringEncoding];
    if (ns) return ns;
    ns = [NSString stringWithUTF8String:s.c_str()];
    return ns ? ns : @"";
}

inline std::string utf8FromNs(NSString* ns) {
    if (!ns || ns.length == 0) return {};
    const char* p = [ns UTF8String];
    return p ? std::string(p) : std::string{};
}

inline NSColor* toNsColor(const ui::RgbaColor& c, float alphaMul = 1.0f) {
    return [NSColor colorWithSRGBRed:c.r green:c.g blue:c.b
                               alpha:std::clamp(c.a * alphaMul, 0.0f, 1.0f)];
}

inline CGFloat primaryDisplayHeightPts() {
    CGRect mainB = CGDisplayBounds(CGMainDisplayID());
    if (mainB.size.height > 0.0) return mainB.size.height;
    NSArray<NSScreen*>* screens = [NSScreen screens];
    return screens.count > 0 ? screens[0].frame.size.height : 900.0;
}

// Converts Quartz top-left global points rect -> AppKit bottom-left global points rect.
inline NSRect quartzRectToAppKit(const RectI& r) {
    CGFloat primaryH = primaryDisplayHeightPts();
    CGFloat w = static_cast<CGFloat>(std::max(1, r.width()));
    CGFloat h = static_cast<CGFloat>(std::max(1, r.height()));
    CGFloat x = static_cast<CGFloat>(r.left);
    CGFloat y = primaryH - static_cast<CGFloat>(r.top) - h;
    return NSMakeRect(x, y, w, h);
}

inline NSRect quartzRectToAppKitF(CGFloat left, CGFloat top, CGFloat w, CGFloat h) {
    CGFloat primaryH = primaryDisplayHeightPts();
    return NSMakeRect(left, primaryH - top - h, w, h);
}

inline PointI appKitPointToQuartz(NSPoint pt) {
    CGFloat primaryH = primaryDisplayHeightPts();
    return {
        static_cast<int>(std::lround(pt.x)),
        static_cast<int>(std::lround(primaryH - pt.y))
    };
}

inline NSFont* uiFont(CGFloat size, NSFontWeight weight = NSFontWeightRegular) {
    return [NSFont systemFontOfSize:size weight:weight];
}

inline std::string macKeyLabel(int vk) {
    if (vk == KeyCode::LControl || vk == KeyCode::RControl) vk = KeyCode::Control;
    else if (vk == KeyCode::LAlt || vk == KeyCode::RAlt)    vk = KeyCode::Alt;
    else if (vk == KeyCode::LShift || vk == KeyCode::RShift) vk = KeyCode::Shift;
    else if (vk == KeyCode::RSuper)                         vk = KeyCode::Super;
    switch (vk) {
        case KeyCode::Control:  return "Ctrl";
        case KeyCode::Alt:      return "Option";
        case KeyCode::Shift:    return "Shift";
        case KeyCode::Super:    return "Cmd";
        case KeyCode::XButton1: return "Mouse4";
        case KeyCode::XButton2: return "Mouse5";
        case KeyCode::MButton:  return "Middle Click";
        case KeyCode::RButton:  return "Right Click";
        case KeyCode::LButton:  return "Left Click";
        case KeyCode::CapsLock: return "CapsLock";
        case KeyCode::Tab:      return "Tab";
        case KeyCode::Space:    return "Space";
        case KeyCode::Grave:    return "`";
        default: break;
    }
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::string(1, static_cast<char>(vk));
    if (vk >= KeyCode::F1 && vk <= KeyCode::F12) return "F" + std::to_string(vk - KeyCode::F1 + 1);
    return "Key(" + std::to_string(vk) + ")";
}

inline std::string formatMacShortcut(const std::vector<int>& vks) {
    if (vks.empty()) return "Off";
    std::string out;
    for (size_t i = 0; i < vks.size(); ++i) {
        if (i > 0) out += " + ";
        out += macKeyLabel(vks[i]);
    }
    return out;
}

struct MacPosStyle {
    ui::RgbaColor bg;
    ui::RgbaColor border;
    ui::RgbaColor fg;
};

inline MacPosStyle posBadgeStyle(const std::string& pos, bool dark) {
    const ui::PosBadgeColors c = ui::posBadgeColors(pos, dark);
    return { c.bg, c.border, c.fg };
}

inline void fillRoundedRect(CGContextRef ctx, CGRect rect, CGFloat radius, const ui::RgbaColor& color, float alphaMul = 1.0f) {
    CGPathRef path = CGPathCreateWithRoundedRect(rect, radius, radius, nullptr);
    CGContextSetRGBFillColor(ctx, color.r, color.g, color.b, std::clamp(color.a * alphaMul, 0.0f, 1.0f));
    CGContextAddPath(ctx, path);
    CGContextFillPath(ctx);
    CGPathRelease(path);
}

inline void strokeRoundedRect(CGContextRef ctx, CGRect rect, CGFloat radius, CGFloat lineWidth,
                              const ui::RgbaColor& color, float alphaMul = 1.0f) {
    CGPathRef path = CGPathCreateWithRoundedRect(rect, radius, radius, nullptr);
    CGContextSetRGBStrokeColor(ctx, color.r, color.g, color.b, std::clamp(color.a * alphaMul, 0.0f, 1.0f));
    CGContextSetLineWidth(ctx, lineWidth);
    CGContextAddPath(ctx, path);
    CGContextStrokePath(ctx);
    CGPathRelease(path);
}

// Draws HoverDict's signature speaker icon with animated soundwave arcs in a flipped CGContext.
inline void drawSpeakerIcon(CGContextRef ctx, CGRect btn, bool hovered, bool pulsing,
                            float pulsePhase, const ui::ThemePalette& pal, float alphaMul = 1.0f) {
    if (CGRectIsEmpty(btn)) return;
    if (hovered || pulsing) {
        fillRoundedRect(ctx, btn, 6.0, pulsing ? pal.accentSoft : pal.controlHover, alphaMul);
    }
    const ui::RgbaColor col = (hovered || pulsing) ? pal.accentText : pal.textMuted;
    const CGFloat cx = CGRectGetMidX(btn);
    const CGFloat cy = CGRectGetMidY(btn);

    CGContextSaveGState(ctx);
    CGContextSetRGBFillColor(ctx, col.r, col.g, col.b, col.a * alphaMul);
    CGContextBeginPath(ctx);
    CGContextMoveToPoint(ctx, cx - 5.2, cy - 2.0);
    CGContextAddLineToPoint(ctx, cx - 2.8, cy - 2.0);
    CGContextAddLineToPoint(ctx, cx + 0.3, cy - 4.7);
    CGContextAddLineToPoint(ctx, cx + 0.3, cy + 4.7);
    CGContextAddLineToPoint(ctx, cx - 2.8, cy + 2.0);
    CGContextAddLineToPoint(ctx, cx - 5.2, cy + 2.0);
    CGContextClosePath(ctx);
    CGContextFillPath(ctx);

    CGContextSetLineWidth(ctx, 1.35);
    CGContextSetLineCap(ctx, kCGLineCapRound);
    auto drawArc = [&](CGFloat radius, float a) {
        CGContextSetRGBStrokeColor(ctx, col.r, col.g, col.b, std::clamp(col.a * a * alphaMul, 0.0f, 1.0f));
        CGContextBeginPath(ctx);
        CGContextAddArc(ctx, cx + 0.4, cy, radius, -0.78, 0.78, 0);
        CGContextStrokePath(ctx);
    };
    drawArc(3.4, pulsing ? (0.45f + 0.55f * std::sin(pulsePhase * 6.28318f)) : 0.88f);
    drawArc(5.8, pulsing ? (0.45f + 0.55f * std::sin((pulsePhase - 0.25f) * 6.28318f)) : 0.55f);
    CGContextRestoreGState(ctx);
}

// Draws HoverDict's signature pushpin icon (tilted when unpinned, vertical + filled when pinned).
inline void drawPinIcon(CGContextRef ctx, CGRect btn, bool pinned, bool hovered,
                        const ui::ThemePalette& pal, float alphaMul = 1.0f) {
    if (CGRectIsEmpty(btn)) return;
    if (pinned) {
        fillRoundedRect(ctx, btn, 6.0, hovered ? pal.accent.withAlpha(0.22f) : pal.accentSoft, alphaMul);
        strokeRoundedRect(ctx, CGRectInset(btn, 0.5, 0.5), 5.5, 0.9, pal.accentBorder, alphaMul);
    } else if (hovered) {
        fillRoundedRect(ctx, btn, 6.0, pal.controlHover, alphaMul);
    }

    const ui::RgbaColor fg = (pinned || hovered) ? pal.accentText : pal.textMuted;
    const CGFloat cx = CGRectGetMidX(btn);
    const CGFloat cy = CGRectGetMidY(btn);

    CGContextSaveGState(ctx);
    CGContextTranslateCTM(ctx, cx, cy);
    if (!pinned) CGContextRotateCTM(ctx, 38.0 * M_PI / 180.0);

    CGContextSetRGBFillColor(ctx, fg.r, fg.g, fg.b, fg.a * alphaMul);
    CGContextSetRGBStrokeColor(ctx, fg.r, fg.g, fg.b, fg.a * alphaMul);
    CGContextSetLineWidth(ctx, 1.25);
    CGContextSetLineCap(ctx, kCGLineCapRound);
    CGContextSetLineJoin(ctx, kCGLineJoinRound);

    CGContextBeginPath(ctx);
    CGContextMoveToPoint(ctx, -1.9, -4.4);
    CGContextAddLineToPoint(ctx,  1.9, -4.4);
    CGContextAddLineToPoint(ctx,  2.1, -0.5);
    CGContextAddLineToPoint(ctx,  4.0,  1.1);
    CGContextAddLineToPoint(ctx, -4.0,  1.1);
    CGContextAddLineToPoint(ctx, -2.1, -0.5);
    CGContextClosePath(ctx);
    if (pinned) {
        CGContextFillPath(ctx);
    } else {
        CGContextStrokePath(ctx);
    }

    CGContextBeginPath(ctx);
    CGContextMoveToPoint(ctx, 0.0, 1.1);
    CGContextAddLineToPoint(ctx, 0.0, 5.1);
    CGContextStrokePath(ctx);
    CGContextRestoreGState(ctx);
}

// ---------------------------------------------------------------------------
// macOS 26/27 Liquid Glass helpers (graceful NSVisualEffectView fallback on macOS 13-15)
// ---------------------------------------------------------------------------

inline bool isLiquidGlassAvailable() {
#if defined(__MAC_26_0)
    if (@available(macOS 26.0, *)) return true;
#endif
    return false;
}

inline NSImage* symbolImage(NSString* symbolName, NSString* accessibilityDesc = nil, CGFloat pointSize = 0.0) {
    if (!symbolName || symbolName.length == 0) return nil;
    const bool canCache = (accessibilityDesc == nil) && [NSThread isMainThread];
    static NSMutableDictionary<NSString*, NSImage*>* sCache = nil;
    NSString* cacheKey = nil;
    if (canCache) {
        if (!sCache) sCache = [[NSMutableDictionary alloc] initWithCapacity:32];
        cacheKey = (pointSize > 0.0)
            ? [NSString stringWithFormat:@"%@#%.2f", symbolName, pointSize]
            : symbolName;
        if (NSImage* hit = sCache[cacheKey]) return hit;
    }
    NSImage* img = [NSImage imageWithSystemSymbolName:symbolName accessibilityDescription:accessibilityDesc];
    if (img && pointSize > 0.0) {
        NSImageSymbolConfiguration* cfg = [NSImageSymbolConfiguration configurationWithPointSize:pointSize
                                                                                          weight:NSFontWeightMedium];
        NSImage* sized = [img imageWithSymbolConfiguration:cfg];
        if (sized) img = sized;
    }
    if (canCache && img && cacheKey) {
        if (sCache.count >= 96) [sCache removeAllObjects];
        sCache[cacheKey] = img;
    }
    return img;
}

inline NSView* makeGlassSurface(NSRect frame,
                                CGFloat cornerRadius,
                                bool interactive = false,
                                NSColor* tintColor = nil,
                                NSVisualEffectMaterial fallbackMaterial = NSVisualEffectMaterialPopover) {
#if defined(__MAC_26_0)
    if (@available(macOS 26.0, *)) {
        NSGlassEffectView* glass = [[NSGlassEffectView alloc] initWithFrame:frame];
        glass.style = NSGlassEffectViewStyleRegular;
        glass.cornerRadius = cornerRadius;
        if (tintColor) glass.tintColor = tintColor;
#if defined(__MAC_27_0)
        if (@available(macOS 27.0, *)) {
            glass.effectIsInteractive = interactive ? YES : NO;
        }
#else
        (void)interactive;
#endif
        return glass;
    }
#else
    (void)interactive;
    (void)tintColor;
#endif
    NSVisualEffectView* vev = [[NSVisualEffectView alloc] initWithFrame:frame];
    vev.material = fallbackMaterial;
    vev.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    vev.state = NSVisualEffectStateActive;
    vev.wantsLayer = YES;
    vev.layer.cornerRadius = cornerRadius;
    vev.layer.masksToBounds = YES;
    return vev;
}

inline void attachContentToGlassSurface(NSView* glassSurface, NSView* content, bool useAutoLayout = false) {
    if (!glassSurface || !content) return;
#if defined(__MAC_26_0)
    if (@available(macOS 26.0, *)) {
        if ([glassSurface isKindOfClass:[NSGlassEffectView class]]) {
            NSGlassEffectView* gv = (NSGlassEffectView*)glassSurface;
            gv.contentView = content;
            return;
        }
    }
#endif
    if (useAutoLayout) {
        content.translatesAutoresizingMaskIntoConstraints = NO;
        [glassSurface addSubview:content];
        [NSLayoutConstraint activateConstraints:@[
            [content.topAnchor constraintEqualToAnchor:glassSurface.topAnchor],
            [content.bottomAnchor constraintEqualToAnchor:glassSurface.bottomAnchor],
            [content.leadingAnchor constraintEqualToAnchor:glassSurface.leadingAnchor],
            [content.trailingAnchor constraintEqualToAnchor:glassSurface.trailingAnchor],
        ]];
    } else {
        content.frame = glassSurface.bounds;
        content.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [glassSurface addSubview:content];
    }
}

inline void updateGlassTint(NSView* glassSurface, NSColor* tintColor) {
#if defined(__MAC_26_0)
    if (@available(macOS 26.0, *)) {
        if ([glassSurface isKindOfClass:[NSGlassEffectView class]]) {
            ((NSGlassEffectView*)glassSurface).tintColor = tintColor;
        }
    }
#else
    (void)glassSurface;
    (void)tintColor;
#endif
}

inline NSView* makeGlassContainer(CGFloat spacing, NSView* contentView) {
    // Avoid wrapping in-card form controls in NSGlassEffectContainerView: each container
    // instantiates a live SDF metaball CABackdropLayer shader pass in WindowServer, which
    // degrades scrolling and tab-switch snappiness inside Settings/Onboarding forms (especially
    // on Intel integrated GPUs under macOS 26+). Floating overlays use makeGlassSurface directly.
    (void)spacing;
    return contentView;
}

inline void stylePrimaryButton(NSButton* btn) {
    if (!btn) return;
    btn.bezelStyle = NSBezelStylePush;
#if defined(__MAC_26_0)
    if (@available(macOS 26.0, *)) {
        btn.borderShape = NSControlBorderShapeCapsule;
        btn.tintProminence = NSTintProminencePrimary;
    }
#endif
}

inline void styleGlassButton(NSButton* btn, bool capsule = true) {
    if (!btn) return;
    // Use standard push bezel (with macOS 26+ capsule/rounded borderShape) rather than
    // NSBezelStyleGlass inside form cards so WindowServer never runs 20+ per-button live
    // behind-view refraction backdrop passes inside scrollable Settings panes.
    btn.bezelStyle = NSBezelStylePush;
#if defined(__MAC_26_0)
    if (@available(macOS 26.0, *)) {
        btn.borderShape = capsule ? NSControlBorderShapeCapsule : NSControlBorderShapeRoundedRectangle;
    }
#else
    (void)capsule;
#endif
}

inline NSVisualEffectView* installWindowBackdrop(NSWindow* win,
                                                 NSVisualEffectMaterial material = NSVisualEffectMaterialUnderWindowBackground) {
    if (!win || !win.contentView) return nil;
    NSView* root = win.contentView;
    NSVisualEffectView* bg = [[NSVisualEffectView alloc] initWithFrame:root.bounds];
    bg.material = material;
    bg.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    bg.state = NSVisualEffectStateFollowsWindowActiveState;
    bg.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [root addSubview:bg positioned:NSWindowBelow relativeTo:nil];
    return bg;
}

inline void applyWindowAppearanceForTheme(NSWindow* win, const std::string& theme) {
    if (!win) return;
    NSAppearance* target = nil;
    if (theme == "dark") {
        target = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    } else if (theme == "light") {
        target = [NSAppearance appearanceNamed:NSAppearanceNameAqua];
    }
    NSAppearance* cur = win.appearance;
    if (cur == target || (cur && target && [cur.name isEqualToString:target.name])) {
        return;
    }
    win.appearance = target;
}

inline bool isDarkAppearance(NSAppearance* appearance) {
    if (!appearance) return false;
    NSAppearanceName best = [appearance bestMatchFromAppearancesWithNames:@[
        NSAppearanceNameDarkAqua, NSAppearanceNameAqua
    ]];
    return [best isEqualToString:NSAppearanceNameDarkAqua];
}

// Dynamic macOS 26/27 grouped card colors (cached singletons; automatically re-evaluate across Dark/Light changes)
inline NSColor* adaptiveCardFillColor() {
    static NSColor* c = [NSColor colorWithName:nil dynamicProvider:^NSColor*(NSAppearance* app) {
        return isDarkAppearance(app)
            ? [NSColor colorWithSRGBRed:1.0 green:1.0 blue:1.0 alpha:0.060]
            : [NSColor colorWithSRGBRed:1.0 green:1.0 blue:1.0 alpha:0.78];
    }];
    return c;
}

inline NSColor* adaptiveCardBorderColor() {
    static NSColor* c = [NSColor colorWithName:nil dynamicProvider:^NSColor*(NSAppearance* app) {
        return isDarkAppearance(app)
            ? [NSColor colorWithSRGBRed:1.0 green:1.0 blue:1.0 alpha:0.115]
            : [NSColor colorWithSRGBRed:0.0 green:0.0 blue:0.0 alpha:0.085];
    }];
    return c;
}

inline NSColor* adaptiveHairlineColor() {
    static NSColor* c = [NSColor colorWithName:nil dynamicProvider:^NSColor*(NSAppearance* app) {
        return isDarkAppearance(app)
            ? [NSColor colorWithSRGBRed:1.0 green:1.0 blue:1.0 alpha:0.095]
            : [NSColor colorWithSRGBRed:0.0 green:0.0 blue:0.0 alpha:0.075];
    }];
    return c;
}

inline NSColor* adaptiveAccentSoftFill() {
    static NSColor* c = [NSColor colorWithName:nil dynamicProvider:^NSColor*(NSAppearance* app) {
        return [[NSColor controlAccentColor] colorWithAlphaComponent:(isDarkAppearance(app) ? 0.18 : 0.11)];
    }];
    return c;
}

inline NSColor* adaptiveAccentSoftBorder() {
    static NSColor* c = [NSColor colorWithName:nil dynamicProvider:^NSColor*(NSAppearance* app) {
        return [[NSColor controlAccentColor] colorWithAlphaComponent:(isDarkAppearance(app) ? 0.52 : 0.42)];
    }];
    return c;
}

inline NSBox* makeGroupedCardBox(CGFloat cornerRadius = 12.0) {
    NSBox* box = [[NSBox alloc] init];
    box.boxType = NSBoxCustom;
    box.titlePosition = NSNoTitle;
    box.cornerRadius = cornerRadius;
    box.borderWidth = 0.75;
    box.fillColor = adaptiveCardFillColor();
    box.borderColor = adaptiveCardBorderColor();
    box.contentViewMargins = NSZeroSize;
    box.wantsLayer = YES;
    box.layer.cornerRadius = cornerRadius;
    box.layer.masksToBounds = YES;
    box.translatesAutoresizingMaskIntoConstraints = NO;
    return box;
}

inline NSBox* makeHairlineSeparator() {
    NSBox* line = [[NSBox alloc] init];
    line.boxType = NSBoxCustom;
    line.titlePosition = NSNoTitle;
    line.borderWidth = 0.0;
    line.fillColor = adaptiveHairlineColor();
    line.translatesAutoresizingMaskIntoConstraints = NO;
    [line.heightAnchor constraintEqualToConstant:1.0].active = YES;
    return line;
}

// AppKit's horizontal NSStackView enforces vertical (cross-axis) edgeInsets only at
// huggingPriority (250) while clamping its required edge constraints to >= 0. When
// arranged subviews have different heights (e.g. a 24pt badge beside a 2-line wrapping
// text column), the shorter subview pulls row height down and creates a Simplex tie
// that can crush top/bottom padding to 0pt.
//
// Moving top/bottom padding onto an outer container (leaving top=0, bottom=0 on the inner
// horizontal stack) gives the inner stack a strictly unique height equal to max(subview
// heights) and guarantees exact, required (1000) top/bottom padding — including asymmetric
// insets and dynamically mutated subviews.
inline NSView* wrapHorizontalStackWithVerticalInsets(NSStackView* row) {
    if (!row || row.orientation != NSUserInterfaceLayoutOrientationHorizontal) return row;
    const NSEdgeInsets ins = row.edgeInsets;
    if (ins.top <= 0.0 && ins.bottom <= 0.0) return row;
    row.edgeInsets = NSEdgeInsetsMake(0.0, ins.left, 0.0, ins.right);
    row.translatesAutoresizingMaskIntoConstraints = NO;
    NSView* holder = [[NSView alloc] init];
    holder.translatesAutoresizingMaskIntoConstraints = NO;
    [holder addSubview:row];
    [NSLayoutConstraint activateConstraints:@[
        [row.topAnchor constraintEqualToAnchor:holder.topAnchor constant:ins.top],
        [row.bottomAnchor constraintEqualToAnchor:holder.bottomAnchor constant:-ins.bottom],
        [row.leadingAnchor constraintEqualToAnchor:holder.leadingAnchor],
        [row.trailingAnchor constraintEqualToAnchor:holder.trailingAnchor],
    ]];
    return holder;
}

// Creates a vertical text column configured to expand and wrap cleanly inside horizontal
// rows without fighting sibling controls or window/split-view width constraints.
inline NSStackView* makeWrappingTextColumn(CGFloat spacing = 2.0) {
    NSStackView* col = [[NSStackView alloc] init];
    col.orientation = NSUserInterfaceLayoutOrientationVertical;
    col.alignment = NSLayoutAttributeLeading;
    col.spacing = spacing;
    col.translatesAutoresizingMaskIntoConstraints = NO;
    [col setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
    [col setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
    return col;
}

// Appends a wrapping label pinned to the full inner width of a vertical text column.
inline NSTextField* addPinnedWrappingLabel(NSStackView* col,
                                           const std::string& text,
                                           NSFont* font,
                                           NSColor* color) {
    NSTextField* lbl = [NSTextField wrappingLabelWithString:nsFromUtf8(text)];
    lbl.font = font;
    lbl.textColor = color;
    lbl.alignment = NSTextAlignmentLeft;
    [lbl setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
    [lbl setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
    [col addArrangedSubview:lbl];
    [lbl.leadingAnchor constraintEqualToAnchor:col.leadingAnchor constant:col.edgeInsets.left].active = YES;
    [lbl.trailingAnchor constraintEqualToAnchor:col.trailingAnchor constant:-col.edgeInsets.right].active = YES;
    return lbl;
}

// Iconic macOS System Settings / Setup Assistant tinted rounded-square SF Symbol badge
inline NSView* makeSymbolBadge(NSString* symbolName, NSColor* tint, CGFloat size = 28.0) {
    NSBox* badge = [[NSBox alloc] init];
    badge.boxType = NSBoxCustom;
    badge.titlePosition = NSNoTitle;
    badge.borderWidth = 0.5;
    badge.cornerRadius = std::round(size * 0.27);
    badge.contentViewMargins = NSZeroSize;
    NSColor* baseTint = tint ? tint : [NSColor controlAccentColor];
    badge.fillColor = [NSColor colorWithName:nil dynamicProvider:^NSColor*(NSAppearance* app) {
        return [baseTint colorWithAlphaComponent:(isDarkAppearance(app) ? 0.22 : 0.14)];
    }];
    badge.borderColor = [NSColor colorWithName:nil dynamicProvider:^NSColor*(NSAppearance* app) {
        return [baseTint colorWithAlphaComponent:(isDarkAppearance(app) ? 0.34 : 0.22)];
    }];
    badge.translatesAutoresizingMaskIntoConstraints = NO;
    [badge.widthAnchor constraintEqualToConstant:size].active = YES;
    [badge.heightAnchor constraintEqualToConstant:size].active = YES;

    if (NSImage* img = symbolImage(symbolName, nil, size * 0.52)) {
        NSImageView* iv = [NSImageView imageViewWithImage:img];
        iv.contentTintColor = baseTint;
        iv.translatesAutoresizingMaskIntoConstraints = NO;
        [badge.contentView addSubview:iv];
        [NSLayoutConstraint activateConstraints:@[
            [iv.centerXAnchor constraintEqualToAnchor:badge.contentView.centerXAnchor],
            [iv.centerYAnchor constraintEqualToAnchor:badge.contentView.centerYAnchor],
        ]];
    }
    return badge;
}

inline void activateApp() {
    if (@available(macOS 14.0, *)) {
        [NSApp activate];
    } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        [NSApp activateIgnoringOtherApps:YES];
#pragma clang diagnostic pop
    }
}

inline void presentStandardWindow(NSWindow* win) {
    if (!win) return;
    const bool wasAccessory = ([NSApp activationPolicy] != NSApplicationActivationPolicyRegular);
    if (wasAccessory) {
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    }
    if ([NSApp isHidden]) {
        [NSApp unhideWithoutActivation];
    }
    if (win.isMiniaturized) [win deminiaturize:nil];
    activateApp();
    [win makeKeyAndOrderFront:nil];
    if (wasAccessory) {
        __weak NSWindow* weakWin = win;
        dispatch_async(dispatch_get_main_queue(), ^{
            NSWindow* strongWin = weakWin;
            if (!strongWin || !strongWin.isVisible || strongWin.isMiniaturized) return;
            if ([NSApp activationPolicy] == NSApplicationActivationPolicyRegular) {
                activateApp();
                [strongWin makeKeyAndOrderFront:nil];
            }
        });
    }
}

// Display-native VBlank frame pacer for smooth macOS animations & scrolling (ProMotion 120Hz &
// 144Hz/240Hz+ external displays). Uses NSWindow/NSScreen CADisplayLink on macOS 14+ with full
// native refresh rate range and falls back cleanly on macOS 13 to an NSTimer synced to the active
// screen's physical refresh rate (automatically retargeting across NSWindowDidChangeScreenNotification).
class MacDisplayFramePacer {
public:
    MacDisplayFramePacer();
    ~MacDisplayFramePacer();
    MacDisplayFramePacer(const MacDisplayFramePacer&) = delete;
    MacDisplayFramePacer& operator=(const MacDisplayFramePacer&) = delete;

    void start(NSWindow* window, std::function<void()> onFrame);
    void updateWindow(NSWindow* window);
    void stop();
    bool isRunning() const;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace macui
} // namespace hoverdict
