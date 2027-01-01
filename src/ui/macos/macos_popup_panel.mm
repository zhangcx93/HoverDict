#include "ui/macos/macos_presenters.h"
#include "ui/macos/macos_ui_common.h"
#include "ai/ai_client.h"
#include "audio/tts_lang.h"
#include "common/i18n.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "platform/display.h"
#include "ui/dict_sense_match.h"
#include "ui/dict_view_model.h"
#include "ui/layout.h"
#include "ui/popup_layout.h"
#include "ui/speaker_controller.h"
#include "ui/theme_tokens.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace hoverdict {

namespace {

constexpr CGFloat kPadX = 16.0;
constexpr CGFloat kPadTop = 14.0;
constexpr CGFloat kPadBottom = 14.0;
constexpr CGFloat kFontHeadword = 20.0;
constexpr CGFloat kFontPhonetic = 12.5;
constexpr CGFloat kFontBadge = 10.5;
constexpr CGFloat kFontMeta = 10.8;
constexpr CGFloat kFontDef = 13.2;
constexpr CGFloat kFontSub = 12.0;
constexpr CGFloat kFontSection = 11.2;
constexpr CGFloat kFontSent = 13.2;
constexpr CGFloat kPosPillH = 17.5;
constexpr CGFloat kPosGap = 8.0;
constexpr CGFloat kPinBtnSize = 22.0;
constexpr CGFloat kPinGap = 6.0;
constexpr CGFloat kCardRadius = 15.0;
constexpr CGFloat kInsetRadius = 9.0;
constexpr CGFloat kAnimDurationSec = 0.22;

struct TextBoxLayout {
    NSTextStorage* storage = nil;
    NSLayoutManager* layoutManager = nil;
    NSTextContainer* container = nil;
    NSString* nsText = nil;
    NSColor* currentColor = nil;
    std::string utf8Text;
    CGSize size = CGSizeZero;
    CGFloat fontSize = 13.2;
    CGFloat builtMaxWidth = 0.0;

    void clear() {
        storage = nil;
        layoutManager = nil;
        container = nil;
        nsText = nil;
        currentColor = nil;
        utf8Text.clear();
        size = CGSizeZero;
        builtMaxWidth = 0.0;
    }

    bool valid() const { return storage != nil && layoutManager != nil && container != nil && nsText.length > 0; }

    bool matches(const std::string& utf8, CGFloat maxWidth) const {
        return valid() && utf8Text == utf8 && std::fabs(builtMaxWidth - maxWidth) < 0.5;
    }

    void build(const std::string& utf8, NSFont* font, NSColor* color, CGFloat maxWidth,
               CGFloat lineSpacing = 2.8, bool singleLineTruncate = false) {
        clear();
        if (utf8.empty()) return;
        utf8Text = utf8;
        nsText = macui::nsFromUtf8(utf8);
        if (nsText.length == 0) return;
        fontSize = font.pointSize;
        builtMaxWidth = maxWidth;

        NSMutableParagraphStyle* ps = [[NSMutableParagraphStyle alloc] init];
        ps.lineSpacing = lineSpacing;
        ps.lineBreakMode = singleLineTruncate ? NSLineBreakByTruncatingTail : NSLineBreakByWordWrapping;

        NSDictionary* attrs = @{
            NSFontAttributeName : font,
            NSForegroundColorAttributeName : color,
            NSParagraphStyleAttributeName : ps
        };
        storage = [[NSTextStorage alloc] initWithString:nsText attributes:attrs];
        currentColor = color;
        layoutManager = [[NSLayoutManager alloc] init];
        container = [[NSTextContainer alloc] initWithContainerSize:NSMakeSize(std::max<CGFloat>(20.0, maxWidth),
                                                                              singleLineTruncate ? (font.pointSize * 1.8) : 100000.0)];
        container.lineFragmentPadding = 0.0;
        if (singleLineTruncate) container.maximumNumberOfLines = 1;
        [layoutManager addTextContainer:container];
        [storage addLayoutManager:layoutManager];
        [layoutManager ensureLayoutForTextContainer:container];
        NSRect used = [layoutManager usedRectForTextContainer:container];
        size = NSMakeSize(std::ceil(used.size.width), std::ceil(used.size.height));
    }

    void buildAttributed(NSAttributedString* attr, CGFloat maxWidth, bool singleLineTruncate = false) {
        clear();
        if (!attr || attr.length == 0) return;
        nsText = [attr.string copy];
        utf8Text = macui::utf8FromNs(nsText);
        storage = [[NSTextStorage alloc] initWithAttributedString:attr];
        layoutManager = [[NSLayoutManager alloc] init];
        container = [[NSTextContainer alloc] initWithContainerSize:NSMakeSize(std::max<CGFloat>(20.0, maxWidth),
                                                                              singleLineTruncate ? 28.0 : 100000.0)];
        container.lineFragmentPadding = 0.0;
        if (singleLineTruncate) container.maximumNumberOfLines = 1;
        [layoutManager addTextContainer:container];
        [storage addLayoutManager:layoutManager];
        [layoutManager ensureLayoutForTextContainer:container];
        NSRect used = [layoutManager usedRectForTextContainer:container];
        size = NSMakeSize(std::ceil(used.size.width), std::ceil(used.size.height));
    }

    void setColor(NSColor* col) {
        if (!valid() || !col) return;
        if (currentColor && [currentColor isEqual:col]) return;
        [storage addAttribute:NSForegroundColorAttributeName value:col range:NSMakeRange(0, storage.length)];
        currentColor = col;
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
                        const ui::RgbaColor& bgCol, const ui::RgbaColor& ulCol,
                        bool isCjk, float alphaMul) const {
        if (!valid() || ranges.empty() || alphaMul <= 0.01f) return;
        const CGFloat padX = isCjk ? 1.2 : 2.0;
        for (const NSRange& r : ranges) {
            if (NSMaxRange(r) > storage.length || r.length == 0) continue;
            NSRange gr = [layoutManager glyphRangeForCharacterRange:r actualCharacterRange:nullptr];
            if (gr.length == 0) continue;
            [layoutManager enumerateEnclosingRectsForGlyphRange:gr
                                       withinSelectedGlyphRange:NSMakeRange(NSNotFound, 0)
                                                inTextContainer:container
                                                     usingBlock:^(NSRect rect, BOOL* /*stop*/) {
                if (rect.size.width <= 0.5) return;
                const CGFloat minX = origin.x - 1.5;
                const CGFloat maxX = origin.x + container.size.width + 1.5;
                const CGFloat left = std::max(minX, origin.x + rect.origin.x - padX);
                const CGFloat right = std::min(maxX, origin.x + rect.origin.x + rect.size.width + padX);
                if (right <= left + 1.0) return;
                CGRect rBox = CGRectMake(left,
                                         origin.y + rect.origin.y + 0.5,
                                         right - left,
                                         std::max<CGFloat>(rect.size.height - 1.0, 12.0));
                macui::fillRoundedRect(ctx, rBox, ui::kRadiusHighlight, bgCol, alphaMul);
                if (ulCol.a > 0.01f) {
                    CGContextSetRGBStrokeColor(ctx, ulCol.r, ulCol.g, ulCol.b, std::clamp(ulCol.a * alphaMul, 0.0f, 1.0f));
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

    NSPoint endCaretPosition(NSPoint origin) const {
        if (!valid() || nsText.length == 0) return origin;
        NSRange gr = [layoutManager glyphRangeForCharacterRange:NSMakeRange(nsText.length - 1, 1) actualCharacterRange:nullptr];
        NSRect br = [layoutManager boundingRectForGlyphRange:gr inTextContainer:container];
        return NSMakePoint(origin.x + NSMaxX(br) + 2.5, origin.y + br.origin.y + std::max<CGFloat>(1.0, (br.size.height - 14.5) * 0.5));
    }
};

struct PopupLineLayout {
    ui::DictLineKind kind = ui::DictLineKind::Definition;
    std::string pos;
    std::string senseNum;
    bool drawTopRule = false;
    bool hasExampleBar = false;
    CGFloat y = 0.0;
    CGFloat x = 0.0;
    CGFloat posX = 0.0;
    CGFloat numX = 0.0;
    CGFloat exBarX = 0.0;
    CGFloat pillW = 0.0;
    CGFloat rowH = 0.0;
    TextBoxLayout textLayout;
};

struct PopupDictBlockLayout {
    size_t blockIndex = 0;
    bool drawCardBg = false;
    CGRect cardRect = CGRectZero;
    bool hasFooterBar = false;
    CGFloat footerY = 0.0;
    TextBoxLayout footerSourceLayout;
    bool canExpand = false;
    bool expanded = false;
    std::string toggleText;
    CGRect toggleBtnRect = CGRectZero;
    std::vector<PopupLineLayout> lines;

    // Zero-layout-jump collapsed sense-reel & subtle active-sense highlight state:
    bool useReel = false;
    CGFloat reelViewportTop = 0.0;
    CGFloat reelViewportBottom = 0.0;
    CGFloat reelTotalH = 0.0;
    CGFloat reelScrollY = 0.0;
    CGFloat targetReelScrollY = 0.0;
    int matchedLineIdx = -1;
    int matchedReelIdx = -1;
    std::vector<PopupLineLayout> reelLines; // 0-based y relative to reelViewportTop
};

struct ResolvedAlignmentRanges {
    std::vector<NSRange> srcRanges;
    std::vector<NSRange> trRanges;
    std::string srcSpeakText;
    std::string tgtSpeakText;
};

static std::vector<NSRange> subtractNsRanges(const std::vector<NSRange>& base,
                                             const std::vector<NSRange>& cut) {
    if (base.empty() || cut.empty()) return base;
    std::vector<NSRange> cur = base;
    for (const NSRange& c : cut) {
        if (c.length == 0) continue;
        const NSUInteger c0 = c.location, c1 = NSMaxRange(c);
        std::vector<NSRange> next;
        for (const NSRange& b : cur) {
            const NSUInteger b0 = b.location, b1 = NSMaxRange(b);
            if (b1 <= c0 || b0 >= c1) {
                next.push_back(b);
            } else {
                if (b0 < c0) next.push_back(NSMakeRange(b0, c0 - b0));
                if (b1 > c1) next.push_back(NSMakeRange(c1, b1 - c1));
            }
        }
        cur = std::move(next);
    }
    return cur;
}

static bool textSpansEqual(const std::vector<TextSpan>& a, const std::vector<TextSpan>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].start != b[i].start || a[i].length != b[i].length) return false;
    }
    return true;
}

static NSImage* popupContinuousMaskImage(CGFloat radius) {
    static NSImage* sMask = nil;
    static CGFloat sRadius = 0.0;
    if (sMask && std::fabs(sRadius - radius) < 0.01) return sMask;

    // Continuous superellipse curvature extends ~1.53*R along each straight edge; use cap = ceil(1.6*R)
    // so the 9-slice mask matches CALayer(kCACornerCurveContinuous) & shapes WindowServer's shadow cleanly.
    const CGFloat cap = std::ceil(radius * 1.6);
    const CGFloat side = cap * 2.0 + 2.0;
    NSImage* img = [NSImage imageWithSize:NSMakeSize(side, side)
                                  flipped:NO
                           drawingHandler:^BOOL(NSRect rect) {
        CGContextRef ctx = [[NSGraphicsContext currentContext] CGContext];
        if (!ctx) return NO;
        CALayer* maskLayer = [CALayer layer];
        maskLayer.frame = NSRectToCGRect(rect);
        maskLayer.cornerRadius = radius;
        maskLayer.cornerCurve = kCACornerCurveContinuous;
        maskLayer.masksToBounds = YES;
        maskLayer.backgroundColor = [NSColor blackColor].CGColor;
        [maskLayer renderInContext:ctx];
        return YES;
    }];
    img.capInsets = NSEdgeInsetsMake(cap, cap, cap, cap);
    img.resizingMode = NSImageResizingModeStretch;
    sMask = img;
    sRadius = radius;
    return sMask;
}

} // namespace

} // namespace hoverdict

@interface HoverDictPopupRootView : NSView
@property (nonatomic, assign) void* ownerImpl;
@end

@interface HoverDictPopupRimView : NSView
- (void)applyRimWithRadius:(CGFloat)radius
                outerColor:(NSColor*)outerColor
                innerColor:(NSColor*)innerColor
              backingScale:(CGFloat)scale;
@end

@interface HoverDictPopupHeaderView : NSView
@property (nonatomic, assign) void* ownerImpl;
@end

@interface HoverDictPopupBodyView : NSView
@property (nonatomic, assign) void* ownerImpl;
@end

@interface HoverDictPopupShimmerView : NSView
@property (nonatomic, assign) void* ownerImpl;
- (void)updateGradientWithAccent:(const hoverdict::ui::RgbaColor&)accent
                            glow:(const hoverdict::ui::RgbaColor&)glow;
- (void)setAnimating:(BOOL)animating;
@end

// Pure GPU CoreAnimation overlay view for pulsing aiPending dot & streaming paragraph caret
// (zero drawRect: calls and zero CADisplayLink CPU wakeups while waiting for LLM TTFB).
@interface HoverDictPopupPendingOverlayView : NSView
- (void)updateDotVisible:(BOOL)dotVis
                dotFrame:(CGRect)dotFrame
               dotRadius:(CGFloat)dotRadius
           dotMinOpacity:(float)dotMinOpacity
            caretVisible:(BOOL)caretVis
              caretFrame:(CGRect)caretFrame
             accentColor:(NSColor*)accentColor;
@end

@interface HoverDictPopupScrollObserver : NSObject
@property (nonatomic, assign) void* ownerImpl;
- (void)onScrollBoundsChanged:(NSNotification*)note;
- (void)onAccessibilityDisplayChanged:(NSNotification*)note;
@end

namespace hoverdict {

struct MacPopupPresenter::Impl {
    NSPanel* panel = nil;
    NSVisualEffectView* backdropView = nil;
    HoverDictPopupRootView* rootView = nil;
    HoverDictPopupRimView* rimView = nil;
    HoverDictPopupHeaderView* headerView = nil;
    NSScrollView* bodyScroll = nil;
    HoverDictPopupBodyView* bodyView = nil;
    HoverDictPopupPendingOverlayView* pendingOverlayView = nil;
    HoverDictPopupShimmerView* shimmerView = nil;
    HoverDictPopupScrollObserver* scrollObserver = nil;
    macui::MacDisplayFramePacer animPacer;

    MacPopupPresenter::SpeakCallback onSpeak;
    MacPopupPresenter::StopSpeakCallback onStopSpeak;
    MacPopupPresenter::LookupCallback onLookup;
    MacPopupPresenter::ContainsCallback onContains;
    MacPopupPresenter::StateCallback onState;

    // Active state
    uint64_t activeReqId = 0;
    bool visible = false;
    bool initializingShow = false;
    bool paragraphMode = false;
    bool visionFallbackPending = false;
    bool pinned = false;
    bool dark = false;
    bool highContrast = false;
    bool reduceTransparency = false;
    bool paraLayoutDirty = false;
    UiLang uiLang = UiLang::ZhHans;
    std::string targetLang = "Simplified Chinese";
    AppConfig lastCfg{};

    DictEntry dict{};
    DictEntry preLemmaDict{};
    bool viewingLemma = false;
    std::vector<bool> expandedBlocks;
    OcrHit ocrHit{};
    AiExplainResult ai{};
    std::string aiErrorText;
    bool hasOfflineContent = false;
    bool hasAi = false;
    bool aiPending = false;

    // Paragraph stream state
    std::string paraProviderLabel;
    std::string paraText;
    std::string paraStatusText;
    bool paraError = false;

    // Geometry / anchor state
    RectI wordRect{};
    RectI monitorRect{};
    RectI workRect{};
    bool isFullscreenApp = false;
    uint32_t capDpi = 96;

    // Speaker & toast state
    SpeakerController speaker;
    bool copiedToastActive = false;
    uint64_t copiedToastGen = 0;
    std::shared_ptr<std::atomic<bool>> aliveToken = std::make_shared<std::atomic<bool>>(true);

    // Placement & smooth height animation state
    PopupPlacement placement{};
    CGFloat currentCardH = 140.0;
    CGFloat animStartH = 140.0;
    CGFloat animTargetH = 140.0;
    CFTimeInterval animStartSec = 0.0;
    bool heightAnimating = false;
    bool streamingHeightLerp = false;
    float aiRevealProgress = 1.0f;
    CFTimeInterval aiRevealStartSec = 0.0;
    enum class FadePhase : uint8_t { Hidden = 0, FadingIn, Steady, FadingOut };
    static constexpr CFTimeInterval kFadeInDurationSec = 0.115;
    static constexpr CFTimeInterval kFadeOutDurationSec = 0.095;
    FadePhase fadePhase = FadePhase::Hidden;
    float fadeAlpha = 0.0f;
    float fadeStartAlpha = 0.0f;
    CFTimeInterval fadeDurationSec = kFadeInDurationSec;
    CFTimeInterval fadeStartSec = 0.0;
    float speakPulse = 0.0f;
    float lastHeaderScrollHairlineAlpha = 0.0f;
    CFTimeInterval lastTickSec = 0.0;
    bool lastSenseMatchHadAi = false;
    std::string lastSenseMatchCtxMeaning;
    std::vector<TextSpan> cachedSrcHlSpans;
    std::vector<TextSpan> cachedTrHlSpans;

    // Sticky header + native scrollable body metrics
    CGFloat stickyHeaderH = 56.0;
    CGFloat offlineBodyH = 60.0;
    CGFloat bodyContentH = 60.0;
    CGFloat onlineStartBodyY = 40.0;
    CGFloat totalContentH = 140.0;

    // Sticky header layouts (headerView-local coordinates)
    TextBoxLayout layHeadword;
    TextBoxLayout layPhonetic;
    TextBoxLayout layLemma;
    TextBoxLayout layTags;
    TextBoxLayout layParaTitle;
    TextBoxLayout layParaProvider;

    CGRect headwordRect = CGRectZero;
    CGRect lemmaChipRect = CGRectZero;
    CGRect wordSpeakerRect = CGRectZero;
    CGRect pinBtnRect = CGRectZero;
    CGRect paraCopyBtnRect = CGRectZero;
    CGFloat headwordMidY = 24.0;
    CGFloat phoneticY = 40.0;
    CGFloat paraHeaderMidY = 22.0;

    // Body layouts (bodyView-local coordinates, starting at y = 0 right under stickyHeaderH!)
    std::vector<PopupDictBlockLayout> dictBlockLayouts;
    TextBoxLayout layEmptyHint;
    TextBoxLayout layAiHeader;
    TextBoxLayout layAiProvider;
    TextBoxLayout layContextMeaning;
    TextBoxLayout laySentSrc;
    TextBoxLayout laySentTr;
    TextBoxLayout layAiLoading;
    TextBoxLayout layAiError;
    TextBoxLayout layParaBody;
    TextBoxLayout layParaStatus;

    std::vector<NSRange> srcHlRanges;
    std::vector<NSRange> trHlRanges;
    std::vector<ResolvedAlignmentRanges> alignRanges;

    CGRect sentenceSpeakerRect = CGRectZero;
    CGRect sentenceBoxRect = CGRectZero;
    CGRect paraBoxRect = CGRectZero;

    CGFloat emptyHintBodyY = 8.0;
    CGFloat aiHeaderBodyY = 0.0;
    CGFloat aiHeaderMidBodyY = 0.0;
    CGFloat contextMeaningBodyY = 0.0;
    CGFloat sentSrcBodyY = 0.0;
    CGFloat sentTrBodyY = 0.0;
    CGFloat aiLoadingBodyY = 0.0;
    CGFloat aiErrorBodyY = 0.0;
    CGFloat paraBodyY = 8.0;
    CGFloat paraStatusY = 8.0;

    std::string lemmaChipWord;
    bool lemmaChipClickable = false;
    bool lemmaChipIsTypo = false;

    // Hover states
    bool hoverHeadword = false;
    bool hoverLemma = false;
    bool hoverWordSpeaker = false;
    bool hoverPin = false;
    bool hoverSentenceSpeaker = false;
    bool hoverParaCopy = false;
    int hoveredToggleBlockIdx = -1;
    int hoveredAlignIdx = -1;

    std::string displayedHeadword() const {
        if (!dict.headword.empty()) return dict.headword;
        if (!ocrHit.word.empty()) return ocrHit.word;
        return ai.word;
    }

    std::string activeSourceLang() const {
        if (hasAi && !ai.sourceLang.empty()) return ai.sourceLang;
        const std::string hw = displayedHeadword();
        const std::string& sent = !ai.sentence.text.empty() ? ai.sentence.text : ocrHit.sentence;
        return inferContextualSourceLanguage(hw, sent, dict.phonetic, lastCfg.sourceLanguages);
    }

    CGFloat currentScrollY() const {
        if (!bodyScroll) return 0.0;
        return std::max<CGFloat>(0.0, bodyScroll.contentView.bounds.origin.y);
    }

    float computeHeaderScrollHairlineAlpha() const {
        const CGFloat sy = currentScrollY();
        return (sy > 1.5) ? static_cast<float>(std::min<CGFloat>(1.0, (sy - 1.5) / 14.0)) : 0.0f;
    }

    void syncHeaderScrollHairline() {
        const float nextAlpha = computeHeaderScrollHairlineAlpha();
        if (std::fabs(nextAlpha - lastHeaderScrollHairlineAlpha) > 0.002f && headerView) {
            [headerView setNeedsDisplay:YES];
        }
    }

    void resetScrollToTop() {
        if (!bodyScroll) return;
        [bodyScroll.contentView scrollToPoint:NSZeroPoint];
        [bodyScroll reflectScrolledClipView:bodyScroll.contentView];
        syncHeaderScrollHairline();
    }

    RectI currentCardScreenRect() const {
        int cardW = static_cast<int>(std::lround(placement.cardWidthDip));
        int cardH = static_cast<int>(std::lround(currentCardH));
        int top = placement.placedBelow
            ? placement.cardTopPx
            : (placement.anchorBottomPx - cardH);
        return { placement.cardLeftPx, top, placement.cardLeftPx + cardW, top + cardH };
    }

    void notifyState(bool isNewShow, bool requireEnter = false) {
        if (!onState) return;
        if (!visible) {
            onState(false, {}, {}, false, false, false, false);
        } else {
            onState(true, currentCardScreenRect(), wordRect, isNewShow, pinned, requireEnter,
                    speaker.isSentenceActive());
        }
    }

    void releaseCachedLayouts() {
        dictBlockLayouts.clear();
        layHeadword.clear();
        layPhonetic.clear();
        layLemma.clear();
        layTags.clear();
        layParaTitle.clear();
        layParaProvider.clear();
        layEmptyHint.clear();
        layAiHeader.clear();
        layAiProvider.clear();
        layContextMeaning.clear();
        laySentSrc.clear();
        laySentTr.clear();
        layAiLoading.clear();
        layAiError.clear();
        layParaBody.clear();
        layParaStatus.clear();
        srcHlRanges.clear();
        trHlRanges.clear();
        cachedSrcHlSpans.clear();
        cachedTrHlSpans.clear();
        alignRanges.clear();
        lastSenseMatchHadAi = false;
        lastSenseMatchCtxMeaning.clear();
    }

    ui::ThemePalette popupPalette() const {
        return ui::getTranslucentPopupPalette(dark, highContrast);
    }

    bool resolveEffectiveDark() const {
        if (lastCfg.theme == "dark") return true;
        if (lastCfg.theme == "light") return false;
        NSAppearance* app = (panel && panel.effectiveAppearance)
            ? panel.effectiveAppearance
            : [NSApp effectiveAppearance];
        if (app) return macui::isDarkAppearance(app);
        return platform::isSystemDarkMode();
    }

    bool resolveHighContrast() const {
        if ([[NSWorkspace sharedWorkspace] accessibilityDisplayShouldIncreaseContrast]) return true;
        NSAppearance* app = (panel && panel.effectiveAppearance)
            ? panel.effectiveAppearance
            : [NSApp effectiveAppearance];
        if (!app) return false;
        NSAppearanceName best = [app bestMatchFromAppearancesWithNames:@[
            NSAppearanceNameAqua,
            NSAppearanceNameDarkAqua,
            NSAppearanceNameAccessibilityHighContrastAqua,
            NSAppearanceNameAccessibilityHighContrastDarkAqua
        ]];
        return [best isEqualToString:NSAppearanceNameAccessibilityHighContrastAqua] ||
               [best isEqualToString:NSAppearanceNameAccessibilityHighContrastDarkAqua];
    }

    bool resolveReduceTransparency() const {
        return [[NSWorkspace sharedWorkspace] accessibilityDisplayShouldReduceTransparency] ? true : false;
    }

    void syncPendingIndicators() {
        const bool pendingNow = visible && aiPending;
        if (shimmerView) {
            shimmerView.hidden = !pendingNow;
            [shimmerView setAnimating:pendingNow];
        }
        if (!pendingOverlayView) return;

        bool showDot = false;
        CGRect dotFrame = CGRectZero;
        CGFloat dotRadius = 3.2;
        float dotMinOpacity = 0.40f;
        bool showCaret = false;
        CGRect caretFrame = CGRectZero;

        if (pendingNow) {
            if (paragraphMode) {
                const CGFloat tx = kPadX + 12.0;
                if (layParaBody.valid()) {
                    const NSPoint caret = layParaBody.endCaretPosition(NSMakePoint(tx, paraBodyY));
                    showCaret = true;
                    caretFrame = CGRectMake(caret.x, caret.y, 2.2, 14.5);
                }
                if (layParaStatus.valid()) {
                    showDot = true;
                    dotRadius = 3.4;
                    dotMinOpacity = 0.45f;
                    dotFrame = CGRectMake(tx, paraStatusY + 8.5 - dotRadius, dotRadius * 2.0, dotRadius * 2.0);
                }
            } else if (!hasAi || !ai.ok) {
                if (!hasOfflineContent && layEmptyHint.valid()) {
                    showDot = true;
                    dotRadius = 3.6;
                    dotMinOpacity = 0.45f;
                    dotFrame = CGRectMake(kPadX, emptyHintBodyY + 9.0 - dotRadius, dotRadius * 2.0, dotRadius * 2.0);
                } else if (hasOfflineContent && layAiLoading.valid()) {
                    showDot = true;
                    dotRadius = 3.2;
                    dotMinOpacity = 0.40f;
                    dotFrame = CGRectMake(kPadX, aiLoadingBodyY + 7.5 - dotRadius, dotRadius * 2.0, dotRadius * 2.0);
                }
            }
        }

        const ui::ThemePalette pal = popupPalette();
        [pendingOverlayView updateDotVisible:showDot
                                    dotFrame:dotFrame
                                   dotRadius:dotRadius
                               dotMinOpacity:dotMinOpacity
                                caretVisible:showCaret
                                  caretFrame:caretFrame
                                 accentColor:macui::toNsColor(pal.accent)];
    }

    void redrawAll() {
        if (headerView) [headerView setNeedsDisplay:YES];
        if (bodyView) [bodyView setNeedsDisplay:YES];
        syncPendingIndicators();
    }

    void ensurePanel() {
        if (panel) return;
        NSRect frame = NSMakeRect(200, 200, 396, 160);
        panel = [[NSPanel alloc] initWithContentRect:frame
                                           styleMask:(NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel)
                                             backing:NSBackingStoreBuffered
                                               defer:NO];
        panel.floatingPanel = YES;
        panel.hidesOnDeactivate = NO;
        panel.canHide = NO;
        panel.worksWhenModal = YES;
        panel.becomesKeyOnlyIfNeeded = YES;
        // Sit cleanly above macOS Dock (kCGDockWindowLevel = 20), borderless fullscreen games (<= 25),
        // and MacWordHighlightPresenter (NSPopUpMenuWindowLevel = 101) so auto-hide/magnified Dock
        // never covers popup content even near screen edges.
        panel.level = NSPopUpMenuWindowLevel + 1;
        panel.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                   NSWindowCollectionBehaviorFullScreenAuxiliary |
                                   NSWindowCollectionBehaviorStationary |
                                   NSWindowCollectionBehaviorIgnoresCycle;
        panel.opaque = NO;
        panel.hasShadow = YES;
        panel.backgroundColor = [NSColor clearColor];
        panel.ignoresMouseEvents = NO;
        panel.sharingType = NSWindowSharingNone;
        panel.acceptsMouseMovedEvents = NO;

        NSRect bounds = NSMakeRect(0, 0, frame.size.width, frame.size.height);
        // Single out-of-process WindowServer NSVisualEffectView (.menu, BehindWindow, Active) with a
        // cached 9-slice continuous squircle maskImage: avoids NSGlassEffectView's 15-layer SwiftUI SDF
        // metaball overhead and non-key subdued-rim state while guaranteeing a stable reading frost floor.
        backdropView = [[NSVisualEffectView alloc] initWithFrame:bounds];
        backdropView.material = NSVisualEffectMaterialMenu;
        backdropView.blendingMode = NSVisualEffectBlendingModeBehindWindow;
        backdropView.state = NSVisualEffectStateActive;
        backdropView.maskImage = popupContinuousMaskImage(kCardRadius);
        backdropView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        // Subviews are positioned explicitly by applyPanelFrame/syncSubviewFrames; disabling AppKit
        // autoresizing prevents spurious headerView invalidations during streaming height lerps.
        backdropView.autoresizesSubviews = NO;

        rootView = [[HoverDictPopupRootView alloc] initWithFrame:bounds];
        rootView.ownerImpl = this;
        rootView.autoresizingMask = NSViewNotSizable;
        rootView.autoresizesSubviews = NO;
        rootView.clipsToBounds = YES;
        rootView.wantsLayer = YES;
        rootView.layerContentsRedrawPolicy = NSViewLayerContentsRedrawNever;
        rootView.layer.cornerRadius = kCardRadius;
        rootView.layer.cornerCurve = kCACornerCurveContinuous;
        rootView.layer.masksToBounds = YES;

        headerView = [[HoverDictPopupHeaderView alloc] initWithFrame:NSMakeRect(0, 0, frame.size.width, 56)];
        headerView.ownerImpl = this;
        // On macOS 14+, NSView.clipsToBounds defaults to NO, which expands headerView's backing layer
        // to the full window and triggers drawRect: on every streaming height setFrame: step.
        headerView.clipsToBounds = YES;
        headerView.wantsLayer = YES;
        headerView.layerContentsRedrawPolicy = NSViewLayerContentsRedrawOnSetNeedsDisplay;
        headerView.layerContentsPlacement = NSViewLayerContentsPlacementTopLeft;
        [rootView addSubview:headerView];

        // Genuine native macOS NSScrollView -> authentic continuous trackpad scroll,
        // inertial momentum, rubber-band elasticity, and native auto-hiding overlay scroller!
        bodyScroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(0, 56, frame.size.width, frame.size.height - 56)];
        bodyScroll.drawsBackground = NO;
        bodyScroll.backgroundColor = [NSColor clearColor];
        bodyScroll.contentView.drawsBackground = NO;
        bodyScroll.contentView.backgroundColor = [NSColor clearColor];
        bodyScroll.borderType = NSNoBorder;
        bodyScroll.hasVerticalScroller = YES;
        bodyScroll.hasHorizontalScroller = NO;
        bodyScroll.autohidesScrollers = YES;
        bodyScroll.scrollerStyle = NSScrollerStyleOverlay;
        bodyScroll.verticalScrollElasticity = NSScrollElasticityAllowed;
        bodyScroll.horizontalScrollElasticity = NSScrollElasticityNone;
        bodyScroll.automaticallyAdjustsContentInsets = NO;

        bodyView = [[HoverDictPopupBodyView alloc] initWithFrame:NSMakeRect(0, 0, frame.size.width, frame.size.height - 56)];
        bodyView.ownerImpl = this;
        bodyView.clipsToBounds = YES;
        bodyView.wantsLayer = YES;
        bodyView.layerContentsRedrawPolicy = NSViewLayerContentsRedrawOnSetNeedsDisplay;
        bodyView.layerContentsPlacement = NSViewLayerContentsPlacementTopLeft;
        bodyView.autoresizesSubviews = NO;
        pendingOverlayView = [[HoverDictPopupPendingOverlayView alloc] initWithFrame:bodyView.bounds];
        pendingOverlayView.clipsToBounds = YES;
        [bodyView addSubview:pendingOverlayView];
        bodyScroll.documentView = bodyView;
        bodyScroll.contentView.postsBoundsChangedNotifications = YES;

        scrollObserver = [[HoverDictPopupScrollObserver alloc] init];
        scrollObserver.ownerImpl = this;
        [[NSNotificationCenter defaultCenter] addObserver:scrollObserver
                                                 selector:@selector(onScrollBoundsChanged:)
                                                     name:NSViewBoundsDidChangeNotification
                                                   object:bodyScroll.contentView];
        [[[NSWorkspace sharedWorkspace] notificationCenter] addObserver:scrollObserver
                                                               selector:@selector(onAccessibilityDisplayChanged:)
                                                                   name:NSWorkspaceAccessibilityDisplayOptionsDidChangeNotification
                                                                 object:nil];

        [rootView addSubview:bodyScroll];
        shimmerView = [[HoverDictPopupShimmerView alloc] initWithFrame:NSMakeRect(0, frame.size.height - 2.5, frame.size.width, 2.5)];
        shimmerView.ownerImpl = this;
        shimmerView.clipsToBounds = YES;
        shimmerView.hidden = YES;
        [rootView addSubview:shimmerView];

        rimView = [[HoverDictPopupRimView alloc] initWithFrame:bounds];
        rimView.clipsToBounds = YES;
        rimView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

        [backdropView addSubview:rootView];
        [backdropView addSubview:rimView];
        panel.contentView = backdropView;
    }

    void refreshLivePlacementBounds(PointI anchorPt, const CapturedImage& capInfo) {
        // Refresh NSScreen.visibleFrame live on the main thread so Dock size, edge (bottom/left/right),
        // and auto-hide changes are always reflected immediately when placing & sizing the popup.
        platform::refreshDisplayCache();
        const auto liveDisp = platform::getDisplayInfoAtPoint(anchorPt);
        monitorRect = !liveDisp.monitorRect.empty() ? liveDisp.monitorRect : capInfo.monitorRect;
        workRect = !liveDisp.workRect.empty() ? liveDisp.workRect : capInfo.workRect;
        isFullscreenApp = capInfo.isFullscreenApp;
        capDpi = (capInfo.dpi > 0) ? capInfo.dpi : liveDisp.dpi;
    }

    void syncChromeLayers() {
        if (!panel) return;
        const ui::PopupBackdropSpec spec = ui::getPopupBackdropSpec(dark, highContrast, reduceTransparency);
        const ui::ThemePalette pal = popupPalette();

        NSColor* veilColor = macui::toNsColor(spec.surfaceVeil);
        NSColor* outerColor = macui::toNsColor(spec.outerRim);
        NSColor* innerColor = macui::toNsColor(spec.innerRim);

        if (pinned) {
            NSAppearance* drawApp = panel.effectiveAppearance ?: [NSApp effectiveAppearance];
            __block NSColor* resolvedAccent = nil;
            if (drawApp) {
                [drawApp performAsCurrentDrawingAppearance:^{
                    resolvedAccent = [[NSColor controlAccentColor] colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
                }];
            }
            if (!resolvedAccent) resolvedAccent = macui::toNsColor(pal.accent);

            if (NSColor* tintedVeil = [veilColor blendedColorWithFraction:(dark ? 0.11 : 0.07) ofColor:resolvedAccent]) {
                veilColor = [tintedVeil colorWithAlphaComponent:std::min<CGFloat>(1.0, spec.surfaceVeil.a + 0.03)];
            }
            NSColor* brightAccent = [resolvedAccent blendedColorWithFraction:(dark ? 0.36 : 0.20)
                                                                     ofColor:[NSColor whiteColor]] ?: resolvedAccent;
            outerColor = [resolvedAccent colorWithAlphaComponent:(dark ? 0.66 : 0.50)];
            innerColor = [brightAccent colorWithAlphaComponent:(dark ? 0.42 : 0.36)];
        }

        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        if (rootView && rootView.layer) {
            rootView.layer.backgroundColor = veilColor.CGColor;
        }
        [CATransaction commit];

        if (rimView) {
            const CGFloat scale = (panel.backingScaleFactor > 0.5) ? panel.backingScaleFactor : 2.0;
            [rimView applyRimWithRadius:kCardRadius
                             outerColor:outerColor
                             innerColor:innerColor
                           backingScale:scale];
        }
        if (bodyScroll) {
            bodyScroll.scrollerKnobStyle = dark ? NSScrollerKnobStyleLight : NSScrollerKnobStyleDark;
        }
        if (shimmerView) {
            [shimmerView updateGradientWithAccent:pal.accent glow:pal.accentGlow];
        }
        syncPendingIndicators();
    }

    void syncGlassAppearance() {
        if (!panel) return;
        macui::applyWindowAppearanceForTheme(panel, lastCfg.theme);
        dark = resolveEffectiveDark();
        highContrast = resolveHighContrast();
        reduceTransparency = resolveReduceTransparency();
        syncChromeLayers();
    }

    void handleAppearanceOrAccessibilityChanged() {
        if (!panel || initializingShow) return;
        const bool nextDark = resolveEffectiveDark();
        const bool nextHiContrast = resolveHighContrast();
        const bool nextReduceTrans = resolveReduceTransparency();
        const bool paletteChanged = (nextDark != dark) || (nextHiContrast != highContrast);
        const bool backdropChanged = paletteChanged || (nextReduceTrans != reduceTransparency);
        if (!backdropChanged) return;

        dark = nextDark;
        highContrast = nextHiContrast;
        reduceTransparency = nextReduceTrans;
        syncChromeLayers();

        if (visible && paletteChanged) {
            if (paragraphMode) {
                buildParagraphLayouts();
            } else {
                buildOfflineLayouts();
                buildOnlineLayouts();
            }
            syncSubviewFrames(placement.cardWidthDip, currentCardH, /*preserveScroll=*/true);
            redrawAll();
        }
    }

    void syncSubviewFrames(CGFloat cardW, CGFloat cardH, bool preserveScroll) {
        CGFloat prevScroll = preserveScroll ? currentScrollY() : 0.0;
        CGFloat hdrH = std::min<CGFloat>(stickyHeaderH, cardH);
        CGFloat viewportH = std::max<CGFloat>(0.0, cardH - hdrH);
        CGFloat docH = std::max<CGFloat>(viewportH, std::ceil(bodyContentH));
        const CGFloat prevHdrH = headerView ? headerView.frame.size.height : 0.0;
        const CGFloat prevHdrW = headerView ? headerView.frame.size.width : 0.0;
        const CGFloat prevDocH = bodyView ? bodyView.frame.size.height : 0.0;
        const CGFloat prevDocW = bodyView ? bodyView.frame.size.width : 0.0;

        const NSRect rootRect = NSMakeRect(0, 0, cardW, cardH);
        const NSRect hdrRect = NSMakeRect(0, 0, cardW, hdrH);
        const NSRect scrollRect = NSMakeRect(0, hdrH, cardW, viewportH);
        const NSRect docRect = NSMakeRect(0, 0, cardW, docH);
        const NSRect shimmerRect = NSMakeRect(0, std::max<CGFloat>(0.0, cardH - 2.5), cardW, 2.5);

        if (rootView && !NSEqualRects(rootView.frame, rootRect)) rootView.frame = rootRect;
        if (rimView && !NSEqualRects(rimView.frame, rootRect)) rimView.frame = rootRect;
        if (headerView && !NSEqualRects(headerView.frame, hdrRect)) {
            headerView.frame = hdrRect;
            if (std::fabs(prevHdrW - cardW) > 0.01 || std::fabs(prevHdrH - hdrH) > 0.01) {
                [headerView setNeedsDisplay:YES];
            }
        }
        if (bodyScroll && !NSEqualRects(bodyScroll.frame, scrollRect)) bodyScroll.frame = scrollRect;
        if (bodyView && !NSEqualRects(bodyView.frame, docRect)) {
            bodyView.frame = docRect;
            if (std::fabs(prevDocW - cardW) > 0.01) {
                [bodyView setNeedsDisplay:YES];
            } else if (docH > prevDocH + 0.5 && prevDocH > 0.0) {
                [bodyView setNeedsDisplayInRect:NSMakeRect(0.0, prevDocH - 1.0, cardW, (docH - prevDocH) + 2.0)];
            }
        }
        if (pendingOverlayView && !NSEqualRects(pendingOverlayView.frame, docRect)) {
            pendingOverlayView.frame = docRect;
        }
        if (shimmerView && !NSEqualRects(shimmerView.frame, shimmerRect)) {
            shimmerView.frame = shimmerRect;
        }
        syncPendingIndicators();
        if (bodyScroll) {
            CGFloat maxY = std::max<CGFloat>(0.0, docH - viewportH);
            CGFloat clampedY = std::clamp<CGFloat>(prevScroll, 0.0, maxY);
            if (std::fabs(clampedY - currentScrollY()) > 0.01) {
                [bodyScroll.contentView scrollToPoint:NSMakePoint(0.0, clampedY)];
                [bodyScroll reflectScrolledClipView:bodyScroll.contentView];
            }
        }
    }

    void applyPanelFrame(CGFloat h, bool preserveScroll = true) {
        if (!panel) return;
        CGFloat w = placement.cardWidthDip;
        CGFloat clampedH = std::max<CGFloat>(68.0, std::ceil(h));
        CGFloat topQuartz = placement.placedBelow
            ? static_cast<CGFloat>(placement.cardTopPx)
            : (static_cast<CGFloat>(placement.anchorBottomPx) - clampedH);
        NSRect frame = macui::quartzRectToAppKitF(static_cast<CGFloat>(placement.cardLeftPx), topQuartz, w, clampedH);
        if (NSEqualRects(panel.frame, frame) && rootView &&
            std::fabs(rootView.frame.size.height - frame.size.height) < 0.01 &&
            std::fabs(rootView.frame.size.width - frame.size.width) < 0.01) {
            return;
        }
        [panel setFrame:frame display:NO];
        NSRect bounds = NSMakeRect(0, 0, frame.size.width, frame.size.height);
        if (backdropView) backdropView.frame = bounds;
        syncSubviewFrames(bounds.size.width, bounds.size.height, preserveScroll);
    }

    bool isAnyReelAnimating() const {
        for (const auto& bl : dictBlockLayouts) {
            if (bl.useReel && std::fabs(bl.targetReelScrollY - bl.reelScrollY) > 0.15) return true;
        }
        return false;
    }

    bool advanceReelScroll(float dt) {
        bool moving = false;
        const CGFloat factor = static_cast<CGFloat>(1.0f - std::exp(-13.5f * dt));
        for (auto& bl : dictBlockLayouts) {
            if (!bl.useReel) continue;
            if (std::fabs(bl.targetReelScrollY - bl.reelScrollY) > 0.15) {
                bl.reelScrollY += (bl.targetReelScrollY - bl.reelScrollY) * factor;
                if (std::fabs(bl.targetReelScrollY - bl.reelScrollY) <= 0.15) {
                    bl.reelScrollY = bl.targetReelScrollY;
                } else {
                    moving = true;
                }
            } else {
                bl.reelScrollY = bl.targetReelScrollY;
            }
        }
        return moving;
    }

    void applySenseMatchesToBlockLayouts(const ui::DictCardModel& model, bool snapImmediate) {
        for (auto& bl : dictBlockLayouts) {
            bl.matchedLineIdx = -1;
            bl.matchedReelIdx = -1;
            bl.targetReelScrollY = 0.0;
            for (const auto& vb : model.blocks) {
                if (vb.blockIndex != bl.blockIndex) continue;
                if (vb.matchedLineIdx >= 0 && static_cast<size_t>(vb.matchedLineIdx) < bl.lines.size()) {
                    bl.matchedLineIdx = vb.matchedLineIdx;
                }
                if (bl.useReel && vb.matchedReelIdx >= 0 &&
                    static_cast<size_t>(vb.matchedReelIdx) < bl.reelLines.size()) {
                    bl.matchedReelIdx = vb.matchedReelIdx;
                    const CGFloat vpH = std::max<CGFloat>(1.0, bl.reelViewportBottom - bl.reelViewportTop);
                    const size_t mIdx = static_cast<size_t>(vb.matchedReelIdx);
                    const auto& mr = bl.reelLines[mIdx];
                    if (mr.y + mr.rowH <= vpH + 0.5) {
                        bl.targetReelScrollY = 0.0;
                    } else {
                        size_t topIdx = mIdx;
                        while (topIdx > 0) {
                            const CGFloat spanH = (mr.y + mr.rowH) - bl.reelLines[topIdx - 1].y;
                            if (spanH <= vpH + 1.0) --topIdx;
                            else break;
                        }
                        bl.targetReelScrollY = bl.reelLines[topIdx].y;
                    }
                }
                break;
            }
            if (snapImmediate) {
                bl.reelScrollY = bl.targetReelScrollY;
            }
        }
    }

    bool syncOfflineSenseMatches(bool snapImmediate = false, bool force = true) {
        if (!hasOfflineContent || dictBlockLayouts.empty()) return false;
        const bool curHasAi = (hasAi && ai.ok);
        const std::string& curCtx = curHasAi ? ai.contextMeaning : std::string{};
        if (!force && curHasAi == lastSenseMatchHadAi && curCtx == lastSenseMatchCtxMeaning) {
            return false;
        }
        lastSenseMatchHadAi = curHasAi;
        lastSenseMatchCtxMeaning = curCtx;
        ui::DictCardModel model = ui::buildDictCardModel(
            dict, targetLang, uiLang, expandedBlocks, ui::DictCollapsePolicy::CompactPopup);
        if (curHasAi) {
            ui::applyAiSenseMatchesToCardModel(model, dict, ai, targetLang);
        }
        applySenseMatchesToBlockLayouts(model, snapImmediate);
        return true;
    }

    void beginShowFade() {
        fadePhase = FadePhase::FadingIn;
        fadeAlpha = fadeStartAlpha = 0.06f;
        fadeDurationSec = kFadeInDurationSec;
        fadeStartSec = CACurrentMediaTime();
        if (panel) {
            panel.ignoresMouseEvents = NO;
            panel.alphaValue = 0.06;
        }
    }

    void completeFadeOut() {
        fadePhase = FadePhase::Hidden;
        fadeAlpha = 0.0f;
        animPacer.stop();
        if (panel) {
            panel.ignoresMouseEvents = NO;
            panel.acceptsMouseMovedEvents = NO;
            [panel orderOut:nil];
            panel.alphaValue = 1.0;
        }
        releaseCachedLayouts();
    }

    void ensureAnimTimer() {
        // aiPending shimmer/dot/caret run on GPU CABasicAnimation layers and copiedToastActive uses
        // a single one-shot deadline timer (zero CADisplayLink CPU wakeups while static or awaiting TTFB).
        const bool needTimer = (fadePhase == FadePhase::FadingOut) ||
                               (visible && (fadePhase == FadePhase::FadingIn ||
                                            heightAnimating || streamingHeightLerp || paraLayoutDirty ||
                                            aiRevealProgress < 0.999f || isAnyReelAnimating() ||
                                            speaker.speaking));
        if (needTimer) {
            if (!animPacer.isRunning()) {
                lastTickSec = CACurrentMediaTime();
                animPacer.start(panel, [this]() { onAnimTick(); });
            } else {
                animPacer.updateWindow(panel);
            }
        } else if (animPacer.isRunning()) {
            animPacer.stop();
        }
    }

    void flushPendingParagraphLayout(bool& outBodyChanged) {
        if (!paraLayoutDirty || !paragraphMode || !visible) return;
        paraLayoutDirty = false;
        updateParagraphBodyLayout();
        const CGFloat desiredH = std::clamp<CGFloat>(totalContentH,
                                                     static_cast<CGFloat>(lastCfg.popupMinHeight),
                                                     static_cast<CGFloat>(placement.maxExpandHeightDip));
        syncSubviewFrames(placement.cardWidthDip, currentCardH, true);
        if (std::fabs(desiredH - currentCardH) > 0.45) {
            animTargetH = desiredH;
            heightAnimating = false;
            streamingHeightLerp = true;
        }
        outBodyChanged = true;
    }

    void onAnimTick() {
        const CFTimeInterval nowSec = CACurrentMediaTime();
        if (fadePhase == FadePhase::FadingOut) {
            const float t = std::clamp(static_cast<float>((nowSec - fadeStartSec) / std::max(0.01, fadeDurationSec)), 0.0f, 1.0f);
            const float inv = 1.0f - t;
            fadeAlpha = fadeStartAlpha * (inv * inv);
            if (t >= 1.0f || fadeAlpha <= 0.012f || !panel) {
                completeFadeOut();
            } else {
                panel.alphaValue = fadeAlpha;
            }
            return;
        }
        if (!visible) {
            ensureAnimTimer();
            return;
        }
        const float dt = std::clamp(static_cast<float>(nowSec - lastTickSec), 0.0005f, 0.1f);
        lastTickSec = nowSec;

        if (fadePhase == FadePhase::FadingIn) {
            const float t = std::clamp(static_cast<float>((nowSec - fadeStartSec) / kFadeInDurationSec), 0.0f, 1.0f);
            const float inv = 1.0f - t;
            fadeAlpha = std::max(0.06f, 1.0f - inv * inv);
            if (panel) panel.alphaValue = fadeAlpha;
            if (t >= 1.0f) {
                fadeAlpha = 1.0f;
                fadePhase = FadePhase::Steady;
            }
        }

        bool headerChanged = false;
        bool bodyChanged = false;
        bool pulseWordSpeakerOnly = false;
        bool pulseSentenceSpeakerOnly = false;

        flushPendingParagraphLayout(bodyChanged);

        if (speaker.speaking) {
            speakPulse = std::fmod(speakPulse + dt * 1.45f, 1.0f);
            if (speaker.isWordPulsing()) pulseWordSpeakerOnly = true;
            if (speaker.isSentencePulsing()) pulseSentenceSpeakerOnly = true;
        }
        if (aiRevealProgress < 1.0f) {
            float t = static_cast<float>((nowSec - aiRevealStartSec) / 0.220);
            aiRevealProgress = std::clamp(t, 0.0f, 1.0f);
            bodyChanged = true;
        }
        if (advanceReelScroll(dt)) {
            bodyChanged = true;
        }
        if (streamingHeightLerp) {
            if (std::fabs(animTargetH - currentCardH) > 0.45) {
                currentCardH += (animTargetH - currentCardH) * static_cast<CGFloat>(1.0f - std::exp(-18.0f * dt));
            } else {
                currentCardH = animTargetH;
                streamingHeightLerp = false;
            }
            applyPanelFrame(currentCardH, true);
            notifyState(false, paragraphMode);
        } else if (heightAnimating) {
            float t = static_cast<float>((nowSec - animStartSec) / kAnimDurationSec);
            float e = easeOutCubic(t);
            currentCardH = animStartH + (animTargetH - animStartH) * e;
            if (t >= 1.0f) {
                currentCardH = animTargetH;
                heightAnimating = false;
            }
            applyPanelFrame(currentCardH, true);
            notifyState(false, paragraphMode);
        }

        if (headerView) {
            if (headerChanged) {
                [headerView setNeedsDisplay:YES];
            } else if (pulseWordSpeakerOnly && !paragraphMode && !visionFallbackPending &&
                       !CGRectIsEmpty(wordSpeakerRect)) {
                [headerView setNeedsDisplayInRect:NSInsetRect(NSRectFromCGRect(wordSpeakerRect), -3.0, -3.0)];
            }
        }
        if (bodyView) {
            if (bodyChanged) {
                [bodyView setNeedsDisplay:YES];
            } else if (pulseSentenceSpeakerOnly && !paragraphMode && !CGRectIsEmpty(sentenceSpeakerRect)) {
                [bodyView setNeedsDisplayInRect:NSInsetRect(NSRectFromCGRect(sentenceSpeakerRect), -3.0, -3.0)];
            }
        }
        ensureAnimTimer();
    }

    void transitionHeightTo(CGFloat targetH, bool animate) {
        targetH = std::max<CGFloat>(static_cast<CGFloat>(lastCfg.popupMinHeight),
                                    std::min<CGFloat>(targetH, static_cast<CGFloat>(placement.maxExpandHeightDip)));
        streamingHeightLerp = false;
        if (!animate || std::fabs(targetH - currentCardH) < 1.5) {
            heightAnimating = false;
            currentCardH = targetH;
            applyPanelFrame(currentCardH, true);
            notifyState(false, paragraphMode);
            return;
        }
        animStartH = currentCardH;
        animTargetH = targetH;
        animStartSec = CACurrentMediaTime();
        heightAnimating = true;
        ensureAnimTimer();
    }

    // -----------------------------------------------------------------------
    // Word Mode Layout (Sticky Header + Universal Compact Multi-Dict Body)
    // -----------------------------------------------------------------------
    void buildOfflineLayouts() {
        const ui::ThemePalette pal = popupPalette();
        dictBlockLayouts.clear();
        layHeadword.clear();
        layPhonetic.clear();
        layLemma.clear();
        layTags.clear();
        layEmptyHint.clear();
        headwordRect = lemmaChipRect = wordSpeakerRect = pinBtnRect = CGRectZero;
        hasOfflineContent = false;

        const CGFloat cardW = placement.cardWidthDip;
        const CGFloat contentW = std::max<CGFloat>(160.0, cardW - kPadX * 2.0);
        const CGFloat pinRight = cardW - kPadX;
        const CGFloat rightPinW = kPinBtnSize + kPinGap;

        if (visionFallbackPending) {
            std::string title = trUtf8(uiLang, StrId::PopupFallbackTitle);
            layHeadword.build(title, macui::uiFont(kFontHeadword, NSFontWeightSemibold),
                              macui::toNsColor(pal.textSecondary), contentW - rightPinW, 0.0, true);
            headwordMidY = kPadTop + layHeadword.size.height * 0.5;
            pinBtnRect = CGRectMake(pinRight - kPinBtnSize, headwordMidY - kPinBtnSize * 0.5, kPinBtnSize, kPinBtnSize);
            stickyHeaderH = kPadTop + std::max<CGFloat>(24.0, layHeadword.size.height) + 8.0;

            emptyHintBodyY = 4.0;
            std::string msg = !aiPending && !aiErrorText.empty()
                ? trFmtUtf8(uiLang, StrId::PopupAiErrorFmt, aiErrorText)
                : trUtf8(uiLang, aiPending ? StrId::PopupFallbackLoading : StrId::PopupFallbackFailed);
            layEmptyHint.build(msg, macui::uiFont(kFontDef, NSFontWeightRegular),
                               macui::toNsColor(pal.textMuted), contentW - 18.0, 2.8, false);
            offlineBodyH = bodyContentH = emptyHintBodyY + std::max<CGFloat>(20.0, layEmptyHint.size.height) + kPadBottom;
            onlineStartBodyY = emptyHintBodyY + 2.0;
            totalContentH = stickyHeaderH + bodyContentH;
            return;
        }

        // Build universal cross-platform dictionary view model (shared identically with Windows!)
        ui::DictCardModel model = ui::buildDictCardModel(
            dict, targetLang, uiLang, expandedBlocks, ui::DictCollapsePolicy::CompactPopup);
        if (expandedBlocks.size() < model.blocks.size()) {
            expandedBlocks.resize(model.blocks.size(), false);
        }
        if (hasAi && ai.ok) {
            ui::applyAiSenseMatchesToCardModel(model, dict, ai, targetLang);
        }

        std::string hw = !model.headword.empty() ? model.headword : displayedHeadword();
        if (hw.empty()) hw = "...";

        // 1) Sticky Header Layout (headword + lemma + phonetic + speaker + tags + pin)
        CGFloat rightTagsW = 0.0;
        if (!model.tags.empty()) {
            layTags.build(model.tags, macui::uiFont(kFontBadge, NSFontWeightMedium),
                          macui::toNsColor(pal.textMuted), 136.0, 0.0, true);
            if (layTags.valid()) rightTagsW = layTags.size.width + 16.0;
        }

        const CGFloat rightReserveW = rightPinW + rightTagsW;
        const CGFloat maxHwW = std::max<CGFloat>(110.0, contentW - std::max<CGFloat>(36.0, rightReserveW + 8.0));
        layHeadword.build(hw, macui::uiFont(kFontHeadword, NSFontWeightSemibold),
                          macui::toNsColor(pal.textPrimary), maxHwW, 0.0, true);

        CGFloat hy = kPadTop;
        headwordRect = CGRectMake(kPadX, hy, layHeadword.size.width, layHeadword.size.height);
        headwordMidY = hy + layHeadword.size.height * 0.52;
        pinBtnRect = CGRectMake(pinRight - kPinBtnSize, headwordMidY - kPinBtnSize * 0.5, kPinBtnSize, kPinBtnSize);

        // Optional clickable lemma chip (or non-clickable spelling typo correction chip)
        lemmaChipWord.clear();
        lemmaChipClickable = false;
        lemmaChipIsTypo = false;
        CGFloat lemmaPillW = 0.0;
        bool lemmaPlacedInline = false;
        if (!viewingLemma && !dict.typoOriginal.empty() &&
            toLowerUtf8(dict.typoOriginal) != toLowerUtf8(displayedHeadword())) {
            lemmaChipIsTypo = true;
            lemmaChipWord = dict.typoOriginal;
            std::string chipLabel = "\xE2\x86\x90 " + trFmtUtf8(uiLang, StrId::PopupTypoChipFmt, dict.typoOriginal);
            layLemma.build(chipLabel, macui::uiFont(kFontBadge, NSFontWeightMedium),
                           macui::toNsColor(pal.warning), contentW - 40.0, 0.0, true);
            if (layLemma.valid()) lemmaPillW = layLemma.size.width + 14.0;
        } else {
            std::string chipWord = viewingLemma
                ? (preLemmaDict.headword.empty() ? preLemmaDict.queriedWord : preLemmaDict.headword)
                : ((!dict.lemma.empty() && toLowerUtf8(dict.lemma) != toLowerUtf8(dict.headword)) ? dict.lemma : "");
            if (!chipWord.empty()) {
                lemmaChipWord = chipWord;
                lemmaChipClickable = viewingLemma ||
                    (onContains ? onContains(chipWord) : (onLookup != nullptr && onLookup(chipWord).found));
                std::string chipLabel = (viewingLemma ? "\xE2\x86\xA9 " : "\xE2\x86\x90 ") + chipWord;
                layLemma.build(chipLabel, macui::uiFont(kFontBadge, NSFontWeightMedium),
                               macui::toNsColor(pal.lemmaText), contentW - 40.0, 0.0, true);
                if (layLemma.valid()) lemmaPillW = layLemma.size.width + 14.0;
            }
        }

        CGFloat afterHwX = CGRectGetMaxX(headwordRect) + 8.0;
        if (layLemma.valid() && afterHwX + lemmaPillW <= cardW - kPadX - rightReserveW - 6.0) {
            lemmaChipRect = CGRectMake(afterHwX, headwordMidY - ui::kBadgeH * 0.5, lemmaPillW, ui::kBadgeH);
            lemmaPlacedInline = true;
            afterHwX = CGRectGetMaxX(lemmaChipRect) + 8.0;
        }
        hy += std::max<CGFloat>(24.0, layHeadword.size.height);

        const std::string& dispPh = model.phonetic;
        if (!dispPh.empty()) {
            hy += 2.0;
            phoneticY = hy;
            layPhonetic.build(dispPh, macui::uiFont(kFontPhonetic, NSFontWeightRegular),
                              macui::toNsColor(pal.textMuted), contentW - 34.0, 0.0, true);
            CGFloat phMidY = phoneticY + layPhonetic.size.height * 0.5;
            CGFloat spkX = std::min<CGFloat>(kPadX + layPhonetic.size.width + 6.0, cardW - kPadX - 22.0);
            wordSpeakerRect = CGRectMake(spkX, phMidY - 11.0, 22.0, 22.0);
            hy += std::max<CGFloat>(19.0, layPhonetic.size.height);
            if (layLemma.valid() && !lemmaPlacedInline) {
                CGFloat lx = CGRectGetMaxX(wordSpeakerRect) + 8.0;
                if (lx + lemmaPillW <= cardW - kPadX) {
                    lemmaChipRect = CGRectMake(lx, phMidY - ui::kBadgeH * 0.5, lemmaPillW, ui::kBadgeH);
                } else {
                    hy += 4.0;
                    lemmaChipRect = CGRectMake(kPadX, hy, lemmaPillW, ui::kBadgeH);
                    hy += ui::kBadgeH;
                }
            }
        } else {
            if (afterHwX <= cardW - kPadX - rightReserveW - 26.0) {
                wordSpeakerRect = CGRectMake(afterHwX, headwordMidY - 11.0, 22.0, 22.0);
                if (layLemma.valid() && !lemmaPlacedInline) {
                    hy += 4.0;
                    lemmaChipRect = CGRectMake(kPadX, hy, lemmaPillW, ui::kBadgeH);
                    hy += ui::kBadgeH;
                }
            } else {
                hy += 4.0;
                wordSpeakerRect = CGRectMake(kPadX, hy, 22.0, 22.0);
                CGFloat rowMidY = hy + 11.0;
                hy += 22.0;
                if (layLemma.valid() && !lemmaPlacedInline) {
                    CGFloat lx = CGRectGetMaxX(wordSpeakerRect) + 8.0;
                    if (lx + lemmaPillW <= cardW - kPadX) {
                        lemmaChipRect = CGRectMake(lx, rowMidY - ui::kBadgeH * 0.5, lemmaPillW, ui::kBadgeH);
                    } else {
                        hy += 4.0;
                        lemmaChipRect = CGRectMake(kPadX, hy, lemmaPillW, ui::kBadgeH);
                        hy += ui::kBadgeH;
                    }
                }
            }
        }
        stickyHeaderH = hy + 8.0;

        // 2) Scrollable Body Layout (compact multi-dictionary cards, inline POS, inline source, "More" expand!)
        CGFloat by = 2.0;
        NSFont* posFont = macui::uiFont(kFontBadge, NSFontWeightSemibold);
        NSFont* defFont = macui::uiFont(kFontDef, NSFontWeightRegular);
        NSFont* subFont = macui::uiFont(kFontSub, NSFontWeightRegular);
        NSFont* appHdrFont = macui::uiFont(10.0, NSFontWeightSemibold);
        NSFont* metaFont = macui::uiFont(kFontMeta, NSFontWeightRegular);
        NSFont* toggleFont = macui::uiFont(kFontMeta, NSFontWeightMedium);
        NSColor* defCol = macui::toNsColor(pal.textPrimary);
        NSColor* subCol = macui::toNsColor(pal.textSecondary);
        NSColor* mutedCol = macui::toNsColor(pal.textMuted);

        auto measurePosPillW = [&](const std::string& pos) -> CGFloat {
            if (pos.empty()) return 0.0;
            NSSize sz = [macui::nsFromUtf8(pos) sizeWithAttributes:@{ NSFontAttributeName : posFont }];
            return std::clamp<CGFloat>(std::ceil(sz.width) + 11.0, 22.0, 50.0);
        };

        const bool multiCards = model.hasMultipleDicts;
        const CGFloat cardPadX = multiCards ? 10.0 : 0.0;
        const CGFloat cardPadY = multiCards ? 7.5 : 0.0;
        const CGFloat innerLeft = kPadX + cardPadX;
        const CGFloat innerW = std::max<CGFloat>(120.0, contentW - cardPadX * 2.0);

        for (size_t bi = 0; bi < model.blocks.size(); ++bi) {
            const auto& vb = model.blocks[bi];
            if (bi > 0) by += 6.0; // Clean breathing gap between soft tonal cards (no strange split lines!)

            PopupDictBlockLayout bl;
            bl.blockIndex = vb.blockIndex;
            bl.drawCardBg = multiCards;
            bl.canExpand = vb.canExpand;
            bl.expanded = vb.expanded;

            const CGFloat cardTop = by;
            by += cardPadY;

            // Measure uniform POS pill width within this block (including collapsed sense-reel rows)
            CGFloat blockPosW = 0.0;
            for (const auto& ln : vb.lines) {
                if (!ln.pos.empty()) blockPosW = std::max<CGFloat>(blockPosW, measurePosPillW(ln.pos));
            }
            for (const auto& ln : vb.reelLines) {
                if (!ln.pos.empty()) blockPosW = std::max<CGFloat>(blockPosW, measurePosPillW(ln.pos));
            }

            const std::string metaCaption = ui::formatDictBlockMeta(vb);
            const bool inlineSourceOnLastLine = !vb.canExpand && !metaCaption.empty();
            const bool singleLineCollapsed = vb.canExpand && !vb.expanded;
            constexpr CGFloat kSenseNumColW = 16.5;
            constexpr CGFloat kSenseNumGap  = 5.5;
            const CGFloat numColW = vb.hasSenseNumbers ? kSenseNumColW : 0.0;
            const CGFloat defBaseX = innerLeft + ((blockPosW > 0.0) ? (blockPosW + kPosGap) : 0.0);
            const CGFloat textColX = defBaseX + ((numColW > 0.0) ? (numColW + kSenseNumGap) : 0.0);
            bool inAppendix = false;

            NSFont* defMedFont = macui::uiFont(kFontDef, NSFontWeightMedium);
            NSFont* secDefFont = macui::uiFont(kFontSub + 0.3, NSFontWeightRegular);
            NSFont* exItalicFont = [[NSFontManager sharedFontManager] convertFont:macui::uiFont(kFontSub, NSFontWeightRegular)
                                                                      toHaveTrait:NSItalicFontMask];
            if (!exItalicFont) exItalicFont = subFont;
            NSFont* exTransFont = macui::uiFont(kFontSub - 0.3, NSFontWeightRegular);

            auto buildCollapsedAttrRow = [&](const ui::DictViewLine& ln, CGFloat rowY, PopupLineLayout& outPl) {
                outPl.kind = ln.kind;
                outPl.pos = ln.pos;
                outPl.senseNum = ln.senseNum;
                outPl.y = rowY;
                outPl.posX = innerLeft;
                outPl.numX = defBaseX;
                outPl.pillW = blockPosW;
                outPl.x = textColX;
                const CGFloat availW = std::max<CGFloat>(90.0, (innerLeft + innerW) - outPl.x);

                NSMutableParagraphStyle* ps = [[NSMutableParagraphStyle alloc] init];
                ps.lineBreakMode = NSLineBreakByTruncatingTail;
                NSMutableAttributedString* attr = [[NSMutableAttributedString alloc] init];
                NSFont* headF = !ln.secondaryText.empty() ? defMedFont : defFont;
                [attr appendAttributedString:[[NSAttributedString alloc]
                    initWithString:macui::nsFromUtf8(ln.text)
                        attributes:@{ NSFontAttributeName : headF,
                                      NSForegroundColorAttributeName : defCol,
                                      NSParagraphStyleAttributeName : ps }]];
                if (!ln.secondaryText.empty()) {
                    [attr appendAttributedString:[[NSAttributedString alloc]
                        initWithString:macui::nsFromUtf8("   " + ln.secondaryText)
                            attributes:@{ NSFontAttributeName : secDefFont,
                                          NSForegroundColorAttributeName : mutedCol,
                                          NSParagraphStyleAttributeName : ps }]];
                }
                outPl.textLayout.buildAttributed(attr, availW, /*singleLineTruncate=*/true);
                outPl.rowH = kPosPillH + 1.5;
            };

            auto isChildKind = [](ui::DictLineKind k) {
                return k == ui::DictLineKind::Example || k == ui::DictLineKind::SubSense;
            };

            for (size_t li = 0; li < vb.lines.size(); ++li) {
                const auto& ln = vb.lines[li];
                const bool isLastLine = (li + 1 == vb.lines.size());
                const bool nextIsChild = !isLastLine && isChildKind(vb.lines[li + 1].kind);
                PopupLineLayout pl;
                pl.kind = ln.kind;
                pl.pos = ln.pos;
                pl.senseNum = ln.senseNum;
                pl.posX = innerLeft;
                pl.numX = defBaseX;
                pl.pillW = blockPosW;

                if (ln.kind == ui::DictLineKind::AppendixHeading) {
                    if (!inAppendix && li > 0) {
                        by += 4.5;
                        pl.drawTopRule = true;
                        by += 5.5;
                    } else if (li > 0) {
                        by += 4.5;
                    }
                    inAppendix = true;
                    pl.y = by;
                    pl.x = innerLeft;
                    pl.textLayout.build(ln.text, appHdrFont, mutedCol, innerW, 0.0, true);
                    pl.rowH = std::max<CGFloat>(14.0, pl.textLayout.size.height);
                    by += pl.rowH + 3.0;
                    bl.lines.push_back(std::move(pl));
                    continue;
                }

                if (!ln.pos.empty()) inAppendix = false;

                if (singleLineCollapsed) {
                    buildCollapsedAttrRow(ln, by, pl);
                    by += pl.rowH + 3.5;
                    bl.lines.push_back(std::move(pl));
                    continue;
                }

                if (!ln.pos.empty() && li > 0 && !inAppendix) by += 3.0;
                pl.y = by;

                if (ln.kind == ui::DictLineKind::Example) {
                    const CGFloat baseX = inAppendix ? innerLeft : textColX;
                    pl.hasExampleBar = true;
                    pl.exBarX = baseX + 1.0;
                    pl.x = baseX + 9.5;
                    const CGFloat availW = std::max<CGFloat>(72.0, (innerLeft + innerW) - pl.x);

                    NSMutableParagraphStyle* ps = [[NSMutableParagraphStyle alloc] init];
                    ps.lineSpacing = 2.0;
                    ps.lineBreakMode = NSLineBreakByWordWrapping;
                    NSMutableAttributedString* attr = [[NSMutableAttributedString alloc] init];
                    NSString* ex1 = macui::nsFromUtf8(ln.text);
                    [attr appendAttributedString:[[NSAttributedString alloc]
                        initWithString:ex1
                            attributes:@{ NSFontAttributeName : exItalicFont,
                                          NSForegroundColorAttributeName : subCol,
                                          NSParagraphStyleAttributeName : ps }]];
                    if (!ln.secondaryText.empty()) {
                        NSString* ex2 = macui::nsFromUtf8(ln.secondaryText);
                        const CGFloat w1 = [ex1 sizeWithAttributes:@{ NSFontAttributeName : exItalicFont }].width;
                        const CGFloat w2 = [ex2 sizeWithAttributes:@{ NSFontAttributeName : exTransFont }].width;
                        NSString* sep = (w1 + 8.0 + w2 <= availW) ? @"  " : @"\n";
                        [attr appendAttributedString:[[NSAttributedString alloc]
                            initWithString:[sep stringByAppendingString:ex2]
                                attributes:@{ NSFontAttributeName : exTransFont,
                                              NSForegroundColorAttributeName : mutedCol,
                                              NSParagraphStyleAttributeName : ps }]];
                    }
                    pl.textLayout.buildAttributed(attr, availW);
                    pl.rowH = std::max<CGFloat>(15.0, pl.textLayout.size.height);
                    by += pl.rowH + ((nextIsChild && !inAppendix) ? 3.5 : 5.0);
                    bl.lines.push_back(std::move(pl));
                    continue;
                }

                if (ln.kind == ui::DictLineKind::SubSense) {
                    pl.x = inAppendix ? innerLeft : (textColX + 1.0);
                    const CGFloat availW = std::max<CGFloat>(72.0, (innerLeft + innerW) - pl.x);
                    NSMutableParagraphStyle* ps = [[NSMutableParagraphStyle alloc] init];
                    ps.lineSpacing = 2.2;
                    ps.lineBreakMode = NSLineBreakByWordWrapping;
                    NSMutableAttributedString* attr = [[NSMutableAttributedString alloc] init];
                    if (!ln.metaTag.empty()) {
                        [attr appendAttributedString:[[NSAttributedString alloc]
                            initWithString:macui::nsFromUtf8(ln.metaTag + "  ")
                                attributes:@{ NSFontAttributeName : appHdrFont,
                                              NSForegroundColorAttributeName : mutedCol,
                                              NSParagraphStyleAttributeName : ps }]];
                    }
                    NSFont* leadF = !ln.secondaryText.empty() ? macui::uiFont(kFontSub + 0.3, NSFontWeightMedium) : secDefFont;
                    [attr appendAttributedString:[[NSAttributedString alloc]
                        initWithString:macui::nsFromUtf8(ln.text)
                            attributes:@{ NSFontAttributeName : leadF,
                                          NSForegroundColorAttributeName : subCol,
                                          NSParagraphStyleAttributeName : ps }]];
                    if (!ln.secondaryText.empty()) {
                        [attr appendAttributedString:[[NSAttributedString alloc]
                            initWithString:macui::nsFromUtf8("  " + ln.secondaryText)
                                attributes:@{ NSFontAttributeName : exTransFont,
                                              NSForegroundColorAttributeName : mutedCol,
                                              NSParagraphStyleAttributeName : ps }]];
                    }
                    pl.textLayout.buildAttributed(attr, availW);
                    pl.rowH = std::max<CGFloat>(15.5, pl.textLayout.size.height);
                    by += pl.rowH + (inAppendix ? 3.5 : (nextIsChild ? 3.5 : 5.0));
                    bl.lines.push_back(std::move(pl));
                    continue;
                }

                // Definition or MetaNote (expanded / full view):
                pl.x = inAppendix ? innerLeft : textColX;
                const CGFloat availW = std::max<CGFloat>(80.0, (innerLeft + innerW) - pl.x);
                NSMutableParagraphStyle* ps1 = [[NSMutableParagraphStyle alloc] init];
                ps1.lineSpacing = 2.4;
                ps1.paragraphSpacing = !ln.secondaryText.empty() ? 1.5 : 0.0;
                ps1.lineBreakMode = NSLineBreakByWordWrapping;
                NSMutableAttributedString* attr = [[NSMutableAttributedString alloc] init];
                NSFont* headF = (!ln.secondaryText.empty() && ln.kind == ui::DictLineKind::Definition) ? defMedFont :
                                (ln.kind == ui::DictLineKind::MetaNote ? subFont : defFont);
                NSColor* headC = (ln.kind == ui::DictLineKind::MetaNote) ? mutedCol : defCol;
                [attr appendAttributedString:[[NSAttributedString alloc]
                    initWithString:macui::nsFromUtf8(ln.text)
                        attributes:@{ NSFontAttributeName : headF,
                                      NSForegroundColorAttributeName : headC,
                                      NSParagraphStyleAttributeName : ps1 }]];
                if (!ln.metaTag.empty()) {
                    [attr appendAttributedString:[[NSAttributedString alloc]
                        initWithString:macui::nsFromUtf8("  " + ln.metaTag)
                            attributes:@{ NSFontAttributeName : metaFont,
                                          NSForegroundColorAttributeName : mutedCol,
                                          NSParagraphStyleAttributeName : ps1 }]];
                }
                if (!ln.secondaryText.empty()) {
                    NSMutableParagraphStyle* ps2 = [[NSMutableParagraphStyle alloc] init];
                    ps2.lineSpacing = 2.0;
                    ps2.lineBreakMode = NSLineBreakByWordWrapping;
                    [attr appendAttributedString:[[NSAttributedString alloc]
                        initWithString:macui::nsFromUtf8("\n" + ln.secondaryText)
                            attributes:@{ NSFontAttributeName : secDefFont,
                                          NSForegroundColorAttributeName : subCol,
                                          NSParagraphStyleAttributeName : ps2 }]];
                }
                if (isLastLine && inlineSourceOnLastLine) {
                    [attr appendAttributedString:[[NSAttributedString alloc]
                        initWithString:macui::nsFromUtf8("  \xC2\xB7  " + metaCaption)
                            attributes:@{ NSFontAttributeName : metaFont,
                                          NSForegroundColorAttributeName : mutedCol,
                                          NSParagraphStyleAttributeName : ps1 }]];
                }
                pl.textLayout.buildAttributed(attr, availW);
                pl.rowH = std::max<CGFloat>(!ln.pos.empty() ? (kPosPillH + 1.5) : 16.0, pl.textLayout.size.height);
                by += pl.rowH + ((nextIsChild && !inAppendix) ? 3.2 : 5.0);
                bl.lines.push_back(std::move(pl));
            }

            // Pre-build uniform single-line collapsed sense-reel rows inside locked viewport [reelViewportTop, reelViewportBottom]
            if (!vb.expanded && vb.canExpand && vb.reelLines.size() > vb.lines.size() && !bl.lines.empty()) {
                bl.useReel = true;
                bl.reelViewportTop = bl.lines.front().y;
                bl.reelViewportBottom = bl.lines.back().y + bl.lines.back().rowH;
                CGFloat ry = 0.0;
                for (size_t ri = 0; ri < vb.reelLines.size(); ++ri) {
                    PopupLineLayout rl;
                    buildCollapsedAttrRow(vb.reelLines[ri], ry, rl);
                    ry += rl.rowH;
                    if (ri + 1 < vb.reelLines.size()) ry += 3.5;
                    bl.reelLines.push_back(std::move(rl));
                }
                bl.reelTotalH = ry;
            }

            // When expandable, render ONE compact inline footer row: source label (left) + "More ▾" / "Show less ▴" (right)
            if (vb.canExpand) {
                by += 1.5;
                bl.hasFooterBar = true;
                bl.footerY = by;
                bl.toggleText = vb.toggleLabel + (vb.expanded ? " \xE2\x96\xB4" : " \xE2\x96\xBE"); // ▴ / ▾
                NSSize tSz = [macui::nsFromUtf8(bl.toggleText) sizeWithAttributes:@{ NSFontAttributeName : toggleFont }];
                CGFloat btnW = std::ceil(tSz.width) + 12.0;
                constexpr CGFloat kToggleH = 18.0;
                bl.toggleBtnRect = CGRectMake(innerLeft + innerW - btnW, by - 1.0, btnW, kToggleH);

                if (!metaCaption.empty()) {
                    CGFloat srcMaxW = std::max<CGFloat>(60.0, innerW - btnW - 8.0);
                    bl.footerSourceLayout.build(metaCaption, metaFont, mutedCol, srcMaxW, 0.0, true);
                }
                by += kToggleH;
            } else if (!bl.lines.empty()) {
                by -= 3.0; // trim trailing row gap inside card
            }

            by += cardPadY;
            bl.cardRect = CGRectMake(kPadX, cardTop, contentW, by - cardTop);
            dictBlockLayouts.push_back(std::move(bl));
        }

        if (!dictBlockLayouts.empty()) {
            lastSenseMatchHadAi = (hasAi && ai.ok);
            lastSenseMatchCtxMeaning = lastSenseMatchHadAi ? ai.contextMeaning : std::string{};
            applySenseMatchesToBlockLayouts(model, /*snapImmediate=*/true);
            hasOfflineContent = true;
            offlineBodyH = by + kPadBottom;
            onlineStartBodyY = by + 10.0;
        } else {
            lastSenseMatchHadAi = false;
            lastSenseMatchCtxMeaning.clear();
            hasOfflineContent = false;
            emptyHintBodyY = 4.0;
            std::string msg;
            if (!aiPending && !aiErrorText.empty()) {
                msg = trFmtUtf8(uiLang, StrId::PopupAiErrorFmt, aiErrorText);
            } else {
                msg = trUtf8(uiLang, aiPending ? StrId::PopupNotFoundFetching : StrId::PopupNotFound);
            }
            layEmptyHint.build(msg, defFont, mutedCol, contentW - 18.0, 2.8, false);
            offlineBodyH = emptyHintBodyY + std::max<CGFloat>(20.0, layEmptyHint.size.height) + kPadBottom;
            onlineStartBodyY = emptyHintBodyY + 2.0;
        }
        bodyContentH = offlineBodyH;
        totalContentH = stickyHeaderH + bodyContentH;
    }

    void buildOnlineLayouts(bool reuseUnchanged = false) {
        const ui::ThemePalette pal = popupPalette();
        const CGFloat cardW = placement.cardWidthDip;
        const CGFloat contentW = std::max<CGFloat>(160.0, cardW - kPadX * 2.0);

        if (!hasAi || !ai.ok) {
            layAiHeader.clear();
            layAiProvider.clear();
            layContextMeaning.clear();
            laySentSrc.clear();
            laySentTr.clear();
            layAiLoading.clear();
            layAiError.clear();
            srcHlRanges.clear();
            trHlRanges.clear();
            cachedSrcHlSpans.clear();
            cachedTrHlSpans.clear();
            alignRanges.clear();
            sentenceBoxRect = sentenceSpeakerRect = CGRectZero;
            hoveredAlignIdx = -1;

            if (hasOfflineContent && aiPending) {
                aiLoadingBodyY = onlineStartBodyY + 8.0;
                std::string msg = trUtf8(uiLang, StrId::PopupAiLoading);
                layAiLoading.build(msg, macui::uiFont(kFontMeta, NSFontWeightMedium),
                                   macui::toNsColor(pal.textMuted), contentW - 18.0, 2.0, true);
                bodyContentH = aiLoadingBodyY + std::max<CGFloat>(16.0, layAiLoading.size.height) + kPadBottom;
            } else if (hasOfflineContent && !aiPending && !aiErrorText.empty()) {
                aiErrorBodyY = onlineStartBodyY + 8.0;
                std::string msg = trFmtUtf8(uiLang, StrId::PopupAiErrorFmt, aiErrorText);
                layAiError.build(msg, macui::uiFont(kFontMeta, NSFontWeightRegular),
                                 macui::toNsColor(pal.textMuted), contentW - 16.0, 2.5, false);
                bodyContentH = aiErrorBodyY + std::max<CGFloat>(16.0, layAiError.size.height) + kPadBottom;
            } else {
                bodyContentH = offlineBodyH;
            }
            totalContentH = stickyHeaderH + bodyContentH;
            return;
        }

        if (layAiLoading.valid()) layAiLoading.clear();
        if (layAiError.valid()) layAiError.clear();

        CGFloat y = onlineStartBodyY + 10.0;
        const bool hasSentenceBlock = !ai.sentence.text.empty() || !ai.translation.text.empty();
        const bool hasTranslation = !ai.translation.text.empty() || (ai.isPartial && !ai.sentence.text.empty());

        aiHeaderBodyY = y;
        std::string hdr = trUtf8(uiLang, hasTranslation ? StrId::PopupAiHeader : StrId::PopupAiContextHeader);
        if (!reuseUnchanged || !layAiHeader.matches(hdr, 210.0)) {
            layAiHeader.build(hdr, macui::uiFont(kFontSection, NSFontWeightSemibold),
                              macui::toNsColor(pal.accentText), 210.0, 0.0, true);
        }
        aiHeaderMidBodyY = aiHeaderBodyY + layAiHeader.size.height * 0.5;

        if (!ai.providerLabel.empty()) {
            if (!reuseUnchanged || !layAiProvider.matches(ai.providerLabel, 180.0)) {
                layAiProvider.build(ai.providerLabel, macui::uiFont(kFontMeta, NSFontWeightRegular),
                                    macui::toNsColor(pal.textMuted), 180.0, 0.0, true);
            }
        } else if (layAiProvider.valid()) {
            layAiProvider.clear();
        }
        y += std::max<CGFloat>(17.0, layAiHeader.size.height) + 7.0;

        CGFloat ctxBottomY = y;
        if (!ai.contextMeaning.empty()) {
            contextMeaningBodyY = y;
            if (!reuseUnchanged || !layContextMeaning.matches(ai.contextMeaning, contentW)) {
                layContextMeaning.build(ai.contextMeaning, macui::uiFont(kFontDef, NSFontWeightRegular),
                                        macui::toNsColor(pal.textPrimary), contentW, 3.0, false);
            }
            ctxBottomY = y + std::max<CGFloat>(20.0, layContextMeaning.size.height);
            y = ctxBottomY + (hasSentenceBlock ? 10.0 : 0.0);
        } else if (layContextMeaning.valid()) {
            layContextMeaning.clear();
        }

        if (!hasSentenceBlock) {
            if (laySentSrc.valid()) laySentSrc.clear();
            if (laySentTr.valid()) laySentTr.clear();
            srcHlRanges.clear();
            trHlRanges.clear();
            cachedSrcHlSpans.clear();
            cachedTrHlSpans.clear();
            alignRanges.clear();
            sentenceBoxRect = sentenceSpeakerRect = CGRectZero;
            hoveredAlignIdx = -1;
            bodyContentH = ctxBottomY + kPadBottom;
            totalContentH = stickyHeaderH + bodyContentH;
            return;
        }

        constexpr CGFloat kBoxPadX = 12.0;
        constexpr CGFloat kBoxPadY = 10.0;
        const CGFloat boxTop = y;
        CGFloat innerY = boxTop + kBoxPadY;
        const CGFloat spkReserve = !ai.sentence.text.empty() ? 26.0 : 0.0;

        if (!ai.sentence.text.empty()) {
            sentSrcBodyY = innerY;
            const CGFloat srcW = std::max<CGFloat>(100.0, contentW - kBoxPadX * 2.0 - spkReserve);
            const bool srcRebuilt = !reuseUnchanged || !laySentSrc.matches(ai.sentence.text, srcW);
            if (srcRebuilt) {
                laySentSrc.build(ai.sentence.text, macui::uiFont(kFontSent, NSFontWeightRegular),
                                 macui::toNsColor(pal.textPrimary), srcW, 3.4, false);
            }
            if (srcRebuilt || !textSpansEqual(cachedSrcHlSpans, ai.sentence.highlights)) {
                srcHlRanges = laySentSrc.rangesFromUtf8Spans(ai.sentence.highlights);
                cachedSrcHlSpans = ai.sentence.highlights;
            }
            sentenceSpeakerRect = CGRectMake(kPadX + contentW - kBoxPadX - 22.0,
                                             innerY - 1.0, 22.0, 22.0);
            innerY += std::max<CGFloat>(20.0, laySentSrc.size.height);
        } else {
            if (laySentSrc.valid()) laySentSrc.clear();
            srcHlRanges.clear();
            cachedSrcHlSpans.clear();
            sentenceSpeakerRect = CGRectZero;
        }

        if (!ai.translation.text.empty()) {
            if (!ai.sentence.text.empty()) innerY += 6.0;
            sentTrBodyY = innerY;
            const CGFloat trW = std::max<CGFloat>(100.0, contentW - kBoxPadX * 2.0);
            const bool trRebuilt = !reuseUnchanged || !laySentTr.matches(ai.translation.text, trW);
            if (trRebuilt) {
                laySentTr.build(ai.translation.text, macui::uiFont(kFontSent, NSFontWeightRegular),
                                macui::toNsColor(pal.textSecondary), trW, 3.8, false);
            }
            if (trRebuilt || !textSpansEqual(cachedTrHlSpans, ai.translation.highlights)) {
                trHlRanges = laySentTr.rangesFromUtf8Spans(ai.translation.highlights);
                cachedTrHlSpans = ai.translation.highlights;
            }
            innerY += std::max<CGFloat>(20.0, laySentTr.size.height);
        } else {
            if (laySentTr.valid()) laySentTr.clear();
            trHlRanges.clear();
            cachedTrHlSpans.clear();
        }

        if (!ai.alignments.empty() || !alignRanges.empty()) {
            rebuildAlignmentRanges();
        }

        CGFloat boxH = (innerY - boxTop) + kBoxPadY;
        sentenceBoxRect = CGRectMake(kPadX, boxTop, contentW, boxH);
        bodyContentH = CGRectGetMaxY(sentenceBoxRect) + kPadBottom;
        totalContentH = stickyHeaderH + bodyContentH;
    }

    void rebuildAlignmentRanges() {
        alignRanges.clear();
        hoveredAlignIdx = -1;
        if (!hasAi || !ai.ok || ai.sentence.text.empty()) return;
        for (const auto& al : ai.alignments) {
            ResolvedAlignmentRanges rar;
            rar.srcRanges = laySentSrc.rangesFromUtf8Spans(al.sourceSpans);
            rar.trRanges = laySentTr.rangesFromUtf8Spans(al.translationSpans);
            if (!al.sourceSpans.empty()) {
                const auto& sp = al.sourceSpans.front();
                if (sp.start < ai.sentence.text.size()) {
                    rar.srcSpeakText = ai.sentence.text.substr(sp.start, std::min(sp.length, ai.sentence.text.size() - sp.start));
                }
            }
            if (!al.translationSpans.empty()) {
                const auto& tp = al.translationSpans.front();
                if (tp.start < ai.translation.text.size()) {
                    rar.tgtSpeakText = ai.translation.text.substr(tp.start, std::min(tp.length, ai.translation.text.size() - tp.start));
                }
            }
            if (!rar.srcRanges.empty() || !rar.trRanges.empty()) {
                alignRanges.push_back(std::move(rar));
            }
        }
    }

    // -----------------------------------------------------------------------
    // Paragraph Mode Layout (Sticky Header + Scrollable Translation Body)
    // -----------------------------------------------------------------------
    void buildParagraphLayouts() {
        const ui::ThemePalette pal = popupPalette();
        layParaTitle.clear();
        layParaProvider.clear();
        layParaBody.clear();
        layParaStatus.clear();
        paraCopyBtnRect = pinBtnRect = paraBoxRect = CGRectZero;

        const CGFloat cardW = placement.cardWidthDip;
        CGFloat y = kPadTop - 2.0;

        layParaTitle.build(trUtf8(uiLang, StrId::PopupParagraphTitle),
                           macui::uiFont(kFontSection, NSFontWeightSemibold),
                           macui::toNsColor(pal.accentText), 170.0, 0.0, true);
        paraHeaderMidY = y + std::max<CGFloat>(16.0, layParaTitle.size.height) * 0.5;

        CGFloat rightEdge = cardW - kPadX;
        pinBtnRect = CGRectMake(rightEdge - kPinBtnSize, paraHeaderMidY - kPinBtnSize * 0.5, kPinBtnSize, kPinBtnSize);
        rightEdge = pinBtnRect.origin.x - kPinGap;

        if (!paraText.empty()) {
            NSString* cpStr = macui::nsFromUtf8(trUtf8(uiLang, copiedToastActive ? StrId::Copied : StrId::Copy));
            NSSize cpSz = [cpStr sizeWithAttributes:@{ NSFontAttributeName : macui::uiFont(kFontBadge, NSFontWeightMedium) }];
            CGFloat pillW = std::ceil(cpSz.width) + 14.0;
            constexpr CGFloat kCopyH = 19.0;
            paraCopyBtnRect = CGRectMake(rightEdge - pillW, paraHeaderMidY - kCopyH * 0.5, pillW, kCopyH);
            rightEdge = paraCopyBtnRect.origin.x - 8.0;
        }

        if (!paraProviderLabel.empty()) {
            CGFloat availW = rightEdge - (kPadX + layParaTitle.size.width + 10.0);
            if (availW >= 54.0) {
                layParaProvider.build(paraProviderLabel, macui::uiFont(kFontMeta, NSFontWeightRegular),
                                      macui::toNsColor(pal.textMuted), availW, 0.0, true);
            }
        }
        stickyHeaderH = y + std::max<CGFloat>(22.0, layParaTitle.size.height) + 8.0;
        updateParagraphBodyLayout();
    }

    void updateParagraphBodyLayout() {
        if (!layParaTitle.valid()) {
            buildParagraphLayouts();
            return;
        }
        const ui::ThemePalette pal = popupPalette();
        layParaBody.clear();
        layParaStatus.clear();
        paraBoxRect = CGRectZero;

        const CGFloat contentW = std::max<CGFloat>(160.0, placement.cardWidthDip - kPadX * 2.0);
        constexpr CGFloat kBoxPadX = 12.0;
        constexpr CGFloat kBoxPadY = 10.0;
        const CGFloat boxTop = 2.0;
        CGFloat innerY = boxTop + kBoxPadY;

        if (!paraText.empty()) {
            paraBodyY = innerY;
            layParaBody.build(paraText, macui::uiFont(kFontSent, NSFontWeightRegular),
                              macui::toNsColor(pal.textPrimary),
                              std::max<CGFloat>(100.0, contentW - kBoxPadX * 2.0), 4.0, false);
            innerY += std::max<CGFloat>(20.0, layParaBody.size.height);
        }

        std::string statusMsg;
        if (aiPending && paraText.empty()) statusMsg = trUtf8(uiLang, StrId::PopupParagraphLoading);
        else if (!aiPending && paraError && !paraStatusText.empty()) statusMsg = paraStatusText;
        else if (!aiPending && paraText.empty()) statusMsg = trUtf8(uiLang, StrId::PopupParagraphEmpty);

        if (!statusMsg.empty()) {
            if (!paraText.empty()) innerY += 7.0;
            paraStatusY = innerY;
            layParaStatus.build(statusMsg, macui::uiFont(paraText.empty() ? kFontDef : kFontMeta, NSFontWeightRegular),
                                macui::toNsColor(paraError ? pal.warning : pal.textMuted),
                                std::max<CGFloat>(100.0, contentW - kBoxPadX * 2.0 - 14.0), 3.0, false);
            innerY += std::max<CGFloat>(18.0, layParaStatus.size.height);
        }

        CGFloat boxH = std::max<CGFloat>(42.0, (innerY - boxTop) + kBoxPadY);
        paraBoxRect = CGRectMake(kPadX, boxTop, contentW, boxH);
        bodyContentH = CGRectGetMaxY(paraBoxRect) + kPadBottom;
        totalContentH = stickyHeaderH + bodyContentH;
    }

    // -----------------------------------------------------------------------
    // Drawing Helpers
    // -----------------------------------------------------------------------
    void drawRightPill(CGContextRef ctx, const std::string& text, CGFloat rightX, CGFloat midY,
                       const ui::RgbaColor& bg, const ui::RgbaColor& bd, const ui::RgbaColor& fg) const {
        if (text.empty()) return;
        NSFont* f = macui::uiFont(kFontBadge, NSFontWeightMedium);
        NSString* ns = macui::nsFromUtf8(text);
        NSSize sz = [ns sizeWithAttributes:@{ NSFontAttributeName : f }];
        CGFloat pillW = std::min<CGFloat>(148.0, std::ceil(sz.width) + 12.0);
        constexpr CGFloat pillH = 19.0;
        CGRect r = CGRectMake(rightX - pillW, midY - pillH * 0.5, pillW, pillH);
        macui::fillRoundedRect(ctx, r, ui::kRadiusPill, bg);
        macui::strokeRoundedRect(ctx, CGRectInset(r, 0.4, 0.4), ui::kRadiusPill, 0.75, bd);
        [ns drawAtPoint:NSMakePoint(r.origin.x + 6.0, r.origin.y + (pillH - sz.height) * 0.5)
         withAttributes:@{ NSFontAttributeName : f, NSForegroundColorAttributeName : macui::toNsColor(fg) }];
    }

    void drawStatusDot(CGContextRef ctx, CGFloat x, CGFloat midY, CGFloat r, const ui::RgbaColor& col) const {
        CGContextSetRGBFillColor(ctx, col.r, col.g, col.b, col.a);
        CGContextFillEllipseInRect(ctx, CGRectMake(x, midY - r, r * 2.0, r * 2.0));
    }

    // Sticky top header drawing (headerView coordinates)
    void drawHeader(CGContextRef ctx, NSRect bounds) {
        if (!visible) return;
        const ui::ThemePalette pal = popupPalette();
        const CGFloat cardW = bounds.size.width;

        if (paragraphMode) {
            if (layParaTitle.valid()) {
                layParaTitle.drawAt(NSMakePoint(kPadX, kPadTop - 2.0));
            }
            if (!CGRectIsEmpty(pinBtnRect)) {
                macui::drawPinIcon(ctx, pinBtnRect, pinned, hoverPin, pal);
            }
            const CGFloat copyRight = !CGRectIsEmpty(pinBtnRect) ? (pinBtnRect.origin.x - kPinGap) : (cardW - kPadX);
            if (!CGRectIsEmpty(paraCopyBtnRect)) {
                if (copiedToastActive) {
                    drawRightPill(ctx, trUtf8(uiLang, StrId::Copied), copyRight, paraHeaderMidY,
                                  pal.accentSoft, pal.accentBorder, pal.accentText);
                } else {
                    drawRightPill(ctx, trUtf8(uiLang, StrId::Copy), copyRight, paraHeaderMidY,
                                  hoverParaCopy ? pal.accentSoft : pal.tagBg,
                                  hoverParaCopy ? pal.accentBorder : pal.tagBorder,
                                  hoverParaCopy ? pal.accentText : pal.textMuted);
                }
            }
            if (layParaProvider.valid()) {
                CGFloat provRight = !CGRectIsEmpty(paraCopyBtnRect) ? (paraCopyBtnRect.origin.x - 8.0) : copyRight;
                layParaProvider.drawAt(NSMakePoint(provRight - layParaProvider.size.width,
                                                   paraHeaderMidY - layParaProvider.size.height * 0.5));
            }
        } else {
            if (layHeadword.valid()) {
                NSColor* hwCol = visionFallbackPending
                    ? macui::toNsColor(pal.textSecondary)
                    : (hoverHeadword ? macui::toNsColor(pal.accent) : macui::toNsColor(pal.textPrimary));
                layHeadword.setColor(hwCol);
                layHeadword.drawAt(NSMakePoint(kPadX, kPadTop));
            }
            if (layLemma.valid() && !CGRectIsEmpty(lemmaChipRect)) {
                const bool hovLem = hoverLemma && lemmaChipClickable;
                const ui::RgbaColor chipBg = lemmaChipIsTypo
                    ? pal.warningSoft
                    : (hovLem ? pal.lemmaBg.withAlpha(1.45f) : pal.lemmaBg);
                const ui::RgbaColor chipBd = lemmaChipIsTypo
                    ? pal.warningBorder
                    : (hovLem ? pal.accentBorder : pal.lemmaBorder);
                macui::fillRoundedRect(ctx, lemmaChipRect, ui::kRadiusPill, chipBg);
                macui::strokeRoundedRect(ctx, CGRectInset(lemmaChipRect, 0.4, 0.4), ui::kRadiusPill, 0.8, chipBd);
                layLemma.drawAt(NSMakePoint(lemmaChipRect.origin.x + 7.0,
                                            lemmaChipRect.origin.y + (lemmaChipRect.size.height - layLemma.size.height) * 0.5));
            }

            const CGFloat tagRight = !CGRectIsEmpty(pinBtnRect) ? (pinBtnRect.origin.x - kPinGap) : (cardW - kPadX);
            if (copiedToastActive) {
                drawRightPill(ctx, trUtf8(uiLang, StrId::Copied), tagRight, headwordMidY,
                              pal.accentSoft, pal.accentBorder, pal.accentText);
            } else if (layTags.valid()) {
                drawRightPill(ctx, layTags.utf8Text, tagRight, headwordMidY,
                              pal.tagBg, pal.tagBorder, pal.textMuted);
            }
            if (!CGRectIsEmpty(pinBtnRect)) {
                macui::drawPinIcon(ctx, pinBtnRect, pinned, hoverPin, pal);
            }
            if (layPhonetic.valid()) {
                layPhonetic.drawAt(NSMakePoint(kPadX, phoneticY));
            }
            if (!visionFallbackPending && !CGRectIsEmpty(wordSpeakerRect)) {
                macui::drawSpeakerIcon(ctx, wordSpeakerRect, hoverWordSpeaker,
                                       speaker.isWordPulsing(), speakPulse, pal);
            }
        }

        // Subtle translucent glass hairline ONLY while body content is scrolled beneath the sticky header
        const float alpha = computeHeaderScrollHairlineAlpha();
        lastHeaderScrollHairlineAlpha = alpha;
        if (alpha > 0.0f) {
            const ui::RgbaColor sheen = pal.divider.withAlpha(alpha);
            CGContextSetRGBStrokeColor(ctx, sheen.r, sheen.g, sheen.b, sheen.a);
            CGContextSetLineWidth(ctx, 0.5);
            CGContextMoveToPoint(ctx, kPadX, bounds.size.height - 0.5);
            CGContextAddLineToPoint(ctx, cardW - kPadX, bounds.size.height - 0.5);
            CGContextStrokePath(ctx);
        }
    }

    // Scrollable body drawing (bodyView coordinates, natively clipped by NSScrollView)
    void drawBody(CGContextRef ctx, NSRect dirtyRect) {
        if (!visible) return;
        const ui::ThemePalette pal = popupPalette();
        const CGFloat cardW = placement.cardWidthDip;
        const CGFloat visTop = NSMinY(dirtyRect) - 24.0;
        const CGFloat visBot = NSMaxY(dirtyRect) + 24.0;

        if (paragraphMode) {
            if (!CGRectIsEmpty(paraBoxRect)) {
                macui::fillRoundedRect(ctx, paraBoxRect, kInsetRadius, pal.insetBg);
                macui::strokeRoundedRect(ctx, CGRectInset(paraBoxRect, 0.375, 0.375), kInsetRadius, 0.75, pal.insetBorder);
                const CGFloat tx = kPadX + 12.0;
                if (layParaBody.valid()) {
                    layParaBody.drawAt(NSMakePoint(tx, paraBodyY));
                }
                if (layParaStatus.valid()) {
                    if (!aiPending) {
                        ui::RgbaColor dotCol = paraError ? pal.warning.withAlpha(0.90f) : pal.textMuted.withAlpha(0.72f);
                        drawStatusDot(ctx, tx, paraStatusY + 8.5, 3.4, dotCol);
                    }
                    layParaStatus.drawAt(NSMakePoint(tx + 13.0, paraStatusY));
                }
            }
            return;
        }

        // 1) Compact multi-dictionary blocks (soft tonal surfaces instead of harsh split lines!)
        if (hasOfflineContent) {
            NSFont* posFont = macui::uiFont(kFontBadge, NSFontWeightSemibold);
            NSFont* toggleFont = macui::uiFont(kFontMeta, NSFontWeightMedium);
            const ui::RgbaColor softCardBg = pal.insetBg.withAlpha(0.88f);
            const ui::RgbaColor softCardBd = pal.insetBorder.withAlpha(0.80f);

            auto drawPosPill = [&](const std::string& pos, CGFloat x, CGFloat pillTop, CGFloat pillW, float alphaMul = 1.0f) {
                if (alphaMul <= 0.02f) return;
                const ui::PosBadgeColors st = ui::translucentPopupPosBadgeColors(pos, dark, highContrast);
                CGRect pill = CGRectMake(x, pillTop, pillW, kPosPillH);
                macui::fillRoundedRect(ctx, pill, ui::kRadiusPill, st.bg, alphaMul);
                macui::strokeRoundedRect(ctx, CGRectInset(pill, 0.4, 0.4), ui::kRadiusPill, 0.7, st.border.withAlpha(alphaMul));
                NSString* ps = macui::nsFromUtf8(pos);
                NSSize pSz = [ps sizeWithAttributes:@{ NSFontAttributeName : posFont }];
                [ps drawAtPoint:NSMakePoint(pill.origin.x + (pill.size.width - pSz.width) * 0.5,
                                            pill.origin.y + (pill.size.height - pSz.height) * 0.5)
                 withAttributes:@{ NSFontAttributeName : posFont,
                                   NSForegroundColorAttributeName : [macui::toNsColor(st.fg) colorWithAlphaComponent:(st.fg.a * alphaMul)] }];
            };

            const float matchAlpha = (hasAi && ai.ok) ? easeOutCubic(aiRevealProgress) : 0.0f;
            const float reelDimMul = 1.0f - (dark ? 0.42f : 0.40f) * matchAlpha;
            const float expDimMul  = 1.0f - (dark ? 0.26f : 0.24f) * matchAlpha;

            auto isInMatchedSenseGroup = [](const std::vector<PopupLineLayout>& list, size_t idx, int matchedIdx) -> bool {
                if (matchedIdx < 0 || static_cast<size_t>(matchedIdx) >= list.size()) return false;
                const size_t m = static_cast<size_t>(matchedIdx);
                if (idx == m) return true;
                if (idx < m) return false;
                for (size_t k = m + 1; k <= idx; ++k) {
                    if (list[k].kind != ui::DictLineKind::Example && list[k].kind != ui::DictLineKind::SubSense) {
                        return false;
                    }
                }
                return true;
            };

            NSFont* numFont = macui::uiFont(kFontBadge, NSFontWeightSemibold);
            NSFont* numActiveFont = macui::uiFont(kFontBadge, NSFontWeightBold);
            auto drawPopupSenseRow = [&](const PopupDictBlockLayout& bl, const PopupLineLayout& ln,
                                         CGFloat rowY, float posAlpha, float textAlpha,
                                         bool keepPosBright, bool isExactMatch, bool isMatchedGroup) {
                if (ln.drawTopRule) {
                    const CGFloat padX = bl.drawCardBg ? 10.0 : 0.0;
                    const CGFloat ruleY = std::round((rowY - 5.5) * 2.0) * 0.5;
                    CGContextSetRGBStrokeColor(ctx, pal.divider.r, pal.divider.g, pal.divider.b, pal.divider.a);
                    CGContextSetLineWidth(ctx, 0.75);
                    CGContextMoveToPoint(ctx, bl.cardRect.origin.x + padX, ruleY);
                    CGContextAddLineToPoint(ctx, CGRectGetMaxX(bl.cardRect) - padX, ruleY);
                    CGContextStrokePath(ctx);
                }

                const float pillAlpha = (textAlpha < 0.99f && !keepPosBright) ? (posAlpha * textAlpha) : posAlpha;
                if (!ln.pos.empty() && ln.pillW > 0.0) {
                    drawPosPill(ln.pos, ln.posX, rowY + 0.5, ln.pillW, pillAlpha);
                    if (isExactMatch && ln.senseNum.empty() && matchAlpha > 0.01f) {
                        CGRect pill = CGRectMake(ln.posX, rowY + 0.5, ln.pillW, kPosPillH);
                        macui::strokeRoundedRect(ctx, CGRectInset(pill, 0.3, 0.3), ui::kRadiusPill, 1.1,
                                                 pal.senseMatchBar.withAlpha(matchAlpha));
                    }
                } else if (isExactMatch && ln.senseNum.empty() && ln.pillW > 0.0 && matchAlpha > 0.01f) {
                    const ui::RgbaColor dotCol = pal.senseMatchBar.withAlpha(matchAlpha);
                    CGContextSetRGBFillColor(ctx, dotCol.r, dotCol.g, dotCol.b, dotCol.a);
                    CGContextFillEllipseInRect(ctx, CGRectMake(ln.posX + ln.pillW * 0.5 - 2.2,
                                                               rowY + 0.5 + kPosPillH * 0.5 - 2.2, 4.4, 4.4));
                }

                if (!ln.senseNum.empty()) {
                    constexpr CGFloat kNumBox = 16.0;
                    const CGFloat bx = ln.numX;
                    const CGFloat by = rowY + 1.0;
                    NSString* nsNum = macui::nsFromUtf8(ln.senseNum);
                    if (isExactMatch && matchAlpha > 0.01f) {
                        CGRect nbox = CGRectMake(bx, by, kNumBox, kNumBox);
                        macui::fillRoundedRect(ctx, nbox, 4.5, pal.accentSoft.withAlpha(std::min(1.0f, pal.accentSoft.a * 1.25f * matchAlpha)));
                        macui::strokeRoundedRect(ctx, CGRectInset(nbox, 0.3, 0.3), 4.5, 0.85,
                                                 pal.senseMatchBar.withAlpha(0.55f * matchAlpha));
                        NSSize nsz = [nsNum sizeWithAttributes:@{ NSFontAttributeName : numActiveFont }];
                        [nsNum drawAtPoint:NSMakePoint(bx + (kNumBox - nsz.width) * 0.5, by + (kNumBox - nsz.height) * 0.5 - 0.2)
                            withAttributes:@{ NSFontAttributeName : numActiveFont,
                                              NSForegroundColorAttributeName : macui::toNsColor(pal.accentText) }];
                    } else {
                        NSSize nsz = [nsNum sizeWithAttributes:@{ NSFontAttributeName : numFont }];
                        NSColor* nc = [macui::toNsColor(pal.textMuted) colorWithAlphaComponent:(pal.textMuted.a * textAlpha)];
                        [nsNum drawAtPoint:NSMakePoint(bx + (kNumBox - nsz.width) * 0.5, by + (kNumBox - nsz.height) * 0.5 - 0.2)
                            withAttributes:@{ NSFontAttributeName : numFont,
                                              NSForegroundColorAttributeName : nc }];
                    }
                }

                if (ln.hasExampleBar) {
                    const CGFloat bt = rowY + 2.0;
                    const CGFloat bh = std::max<CGFloat>(8.0, ln.rowH - 4.0);
                    ui::RgbaColor barCol = (isMatchedGroup && matchAlpha > 0.01f)
                        ? pal.senseMatchBar.withAlpha(0.72f * matchAlpha)
                        : (dark ? ui::RgbaColor(0.62f, 0.70f, 0.82f, 0.28f * textAlpha)
                                : ui::RgbaColor(0.35f, 0.44f, 0.56f, 0.24f * textAlpha));
                    macui::fillRoundedRect(ctx, CGRectMake(ln.exBarX, bt, 1.6, bh), 0.8, barCol);
                }

                if (textAlpha < 0.99f) {
                    CGContextSaveGState(ctx);
                    CGContextSetAlpha(ctx, textAlpha);
                    ln.textLayout.drawAt(NSMakePoint(ln.x, rowY));
                    CGContextRestoreGState(ctx);
                } else {
                    ln.textLayout.drawAt(NSMakePoint(ln.x, rowY));
                }
            };

            for (const auto& bl : dictBlockLayouts) {
                if (CGRectGetMaxY(bl.cardRect) < visTop || CGRectGetMinY(bl.cardRect) > visBot) continue;
                if (bl.drawCardBg) {
                    macui::fillRoundedRect(ctx, bl.cardRect, kInsetRadius, softCardBg);
                    macui::strokeRoundedRect(ctx, CGRectInset(bl.cardRect, 0.375, 0.375), kInsetRadius, 0.75, softCardBd);
                }
                if (bl.useReel && !bl.reelLines.empty() && (bl.reelScrollY > 0.05 || bl.matchedReelIdx >= 0)) {
                    CGContextSaveGState(ctx);
                    CGContextClipToRect(ctx, CGRectMake(bl.cardRect.origin.x - 2.0,
                                                        bl.reelViewportTop - 2.0,
                                                        bl.cardRect.size.width + 6.0,
                                                        (bl.reelViewportBottom - bl.reelViewportTop) + 4.0));
                    const bool hasReelMatch = (bl.matchedReelIdx >= 0 && matchAlpha > 0.01f);
                    const std::string matchedPos = (hasReelMatch && static_cast<size_t>(bl.matchedReelIdx) < bl.reelLines.size())
                        ? bl.reelLines[static_cast<size_t>(bl.matchedReelIdx)].pos : std::string{};
                    for (size_t ri = 0; ri < bl.reelLines.size(); ++ri) {
                        const auto& ln = bl.reelLines[ri];
                        const CGFloat y = bl.reelViewportTop + ln.y - bl.reelScrollY;
                        if (y + ln.rowH < bl.reelViewportTop - 3.0 || y > bl.reelViewportBottom + 3.0) continue;
                        float posAlpha = 1.0f;
                        if (ri > 0 && !ln.pos.empty() && ln.pos == bl.reelLines[ri - 1].pos) {
                            posAlpha = static_cast<float>(std::clamp<CGFloat>((bl.reelScrollY - bl.reelLines[ri - 1].y) / 10.0, 0.0, 1.0));
                        }
                        const bool isMatch = hasReelMatch && (static_cast<int>(ri) == bl.matchedReelIdx);
                        const bool isHeaderForMatch = hasReelMatch && !isMatch && !ln.pos.empty() && ln.pos == matchedPos &&
                                                      static_cast<int>(ri) < bl.matchedReelIdx;
                        const float textAlpha = (hasReelMatch && !isMatch) ? reelDimMul : 1.0f;
                        drawPopupSenseRow(bl, ln, y, posAlpha, textAlpha, isHeaderForMatch, isMatch, isMatch);
                    }
                    CGContextRestoreGState(ctx);
                } else {
                    const bool hasLineMatch = (bl.matchedLineIdx >= 0 && matchAlpha > 0.01f);
                    int owningPosIdx = -1;
                    if (hasLineMatch && static_cast<size_t>(bl.matchedLineIdx) < bl.lines.size()) {
                        for (int k = bl.matchedLineIdx; k >= 0; --k) {
                            if (bl.lines[static_cast<size_t>(k)].kind == ui::DictLineKind::AppendixHeading) break;
                            if (!bl.lines[static_cast<size_t>(k)].pos.empty()) { owningPosIdx = k; break; }
                        }
                    }
                    for (size_t li = 0; li < bl.lines.size(); ++li) {
                        const auto& ln = bl.lines[li];
                        if (ln.y + ln.rowH < visTop - 8.0 || ln.y > visBot) continue;
                        const bool isExact = hasLineMatch && (static_cast<int>(li) == bl.matchedLineIdx);
                        const bool inGroup = hasLineMatch && isInMatchedSenseGroup(bl.lines, li, bl.matchedLineIdx);
                        const bool inFocus = !hasLineMatch || inGroup;
                        const bool keepPosBright = (static_cast<int>(li) == owningPosIdx);
                        drawPopupSenseRow(bl, ln, ln.y, 1.0f, inFocus ? 1.0f : expDimMul, keepPosBright, isExact, inGroup);
                    }
                }
                if (bl.hasFooterBar) {
                    if (bl.footerSourceLayout.valid()) {
                        CGFloat sy = bl.footerY + (18.0 - bl.footerSourceLayout.size.height) * 0.5 - 1.0;
                        bl.footerSourceLayout.drawAt(NSMakePoint(bl.cardRect.origin.x + (bl.drawCardBg ? 10.0 : 0.0), sy));
                    }
                    if (!CGRectIsEmpty(bl.toggleBtnRect)) {
                        const bool hov = (hoveredToggleBlockIdx == static_cast<int>(bl.blockIndex));
                        if (hov) {
                            macui::fillRoundedRect(ctx, bl.toggleBtnRect, ui::kRadiusPill, pal.accentSoft);
                        }
                        NSString* ts = macui::nsFromUtf8(bl.toggleText);
                        NSSize tSz = [ts sizeWithAttributes:@{ NSFontAttributeName : toggleFont }];
                        [ts drawAtPoint:NSMakePoint(bl.toggleBtnRect.origin.x + (bl.toggleBtnRect.size.width - tSz.width) * 0.5,
                                                    bl.toggleBtnRect.origin.y + (bl.toggleBtnRect.size.height - tSz.height) * 0.5)
                         withAttributes:@{ NSFontAttributeName : toggleFont,
                                           NSForegroundColorAttributeName : macui::toNsColor(pal.accentText) }];
                    }
                }
            }
        } else if (layEmptyHint.valid() && (!hasAi || !ai.ok)) {
            if (!aiPending) {
                ui::RgbaColor dotCol = !aiErrorText.empty()
                    ? pal.warning.withAlpha(0.90f)
                    : pal.textMuted.withAlpha(0.65f);
                drawStatusDot(ctx, kPadX, emptyHintBodyY + 9.0, 3.6, dotCol);
            }
            layEmptyHint.drawAt(NSMakePoint(kPadX + 14.0, emptyHintBodyY));
        }

        // 2) AI section (soft translucent separation, zero harsh divider line over glass)
        if (hasAi && ai.ok) {
            float eased = easeOutCubic(aiRevealProgress);
            CGFloat slideY = 4.0 * (1.0 - eased);
            CGContextSaveGState(ctx);
            CGContextTranslateCTM(ctx, 0.0, slideY);
            CGContextSetAlpha(ctx, eased);

            const ui::RgbaColor softSep = pal.divider;
            CGContextSetRGBStrokeColor(ctx, softSep.r, softSep.g, softSep.b, softSep.a);
            CGContextSetLineWidth(ctx, 0.5);
            CGContextMoveToPoint(ctx, kPadX, onlineStartBodyY);
            CGContextAddLineToPoint(ctx, cardW - kPadX, onlineStartBodyY);
            CGContextStrokePath(ctx);

            if (layAiHeader.valid()) {
                layAiHeader.drawAt(NSMakePoint(kPadX, aiHeaderBodyY));
            }
            if (layAiProvider.valid()) {
                layAiProvider.drawAt(NSMakePoint(cardW - kPadX - layAiProvider.size.width,
                                                 aiHeaderMidBodyY - layAiProvider.size.height * 0.5));
            }
            if (layContextMeaning.valid()) {
                layContextMeaning.drawAt(NSMakePoint(kPadX, contextMeaningBodyY));
            }
            if (!CGRectIsEmpty(sentenceBoxRect)) {
                macui::fillRoundedRect(ctx, sentenceBoxRect, kInsetRadius, pal.insetBg, 1.0f);
                macui::strokeRoundedRect(ctx, CGRectInset(sentenceBoxRect, 0.375, 0.375), kInsetRadius, 0.75, pal.insetBorder, 1.0f);

                const CGFloat tx = kPadX + 12.0;
                const bool hasHover = (hoveredAlignIdx >= 0 && hoveredAlignIdx < static_cast<int>(alignRanges.size()));
                if (laySentSrc.valid()) {
                    bool srcCjk = isCjkDominantUtf8(laySentSrc.utf8Text);
                    const auto baseSrc = hasHover
                        ? subtractNsRanges(srcHlRanges, alignRanges[static_cast<size_t>(hoveredAlignIdx)].srcRanges)
                        : srcHlRanges;
                    laySentSrc.drawHighlights(ctx, NSMakePoint(tx, sentSrcBodyY), baseSrc, pal.hlBg, pal.hlUnderline, srcCjk, 1.0f);
                    if (hasHover) {
                        laySentSrc.drawHighlights(ctx, NSMakePoint(tx, sentSrcBodyY),
                                                  alignRanges[static_cast<size_t>(hoveredAlignIdx)].srcRanges,
                                                  pal.hlHoverBg, pal.hlHoverUnderline, srcCjk, 1.0f);
                    }
                    laySentSrc.drawAt(NSMakePoint(tx, sentSrcBodyY));
                }
                if (laySentTr.valid()) {
                    bool trCjk = isCjkDominantUtf8(laySentTr.utf8Text);
                    const auto baseTr = hasHover
                        ? subtractNsRanges(trHlRanges, alignRanges[static_cast<size_t>(hoveredAlignIdx)].trRanges)
                        : trHlRanges;
                    laySentTr.drawHighlights(ctx, NSMakePoint(tx, sentTrBodyY), baseTr, pal.hlBg, pal.hlUnderline, trCjk, 1.0f);
                    if (hasHover) {
                        laySentTr.drawHighlights(ctx, NSMakePoint(tx, sentTrBodyY),
                                                 alignRanges[static_cast<size_t>(hoveredAlignIdx)].trRanges,
                                                 pal.hlHoverBg, pal.hlHoverUnderline, trCjk, 1.0f);
                    }
                    laySentTr.drawAt(NSMakePoint(tx, sentTrBodyY));
                }
                if (!CGRectIsEmpty(sentenceSpeakerRect)) {
                    macui::drawSpeakerIcon(ctx, sentenceSpeakerRect, hoverSentenceSpeaker,
                                           speaker.isSentencePulsing(), speakPulse, pal, 1.0f);
                }
            }
            CGContextRestoreGState(ctx);
        } else if (hasOfflineContent && aiPending && layAiLoading.valid()) {
            const ui::RgbaColor softSep = pal.divider.withAlpha(0.85f);
            CGContextSetRGBStrokeColor(ctx, softSep.r, softSep.g, softSep.b, softSep.a);
            CGContextSetLineWidth(ctx, 0.5);
            CGContextMoveToPoint(ctx, kPadX, onlineStartBodyY);
            CGContextAddLineToPoint(ctx, cardW - kPadX, onlineStartBodyY);
            CGContextStrokePath(ctx);

            layAiLoading.drawAt(NSMakePoint(kPadX + 12.0, aiLoadingBodyY));
        } else if (hasOfflineContent && !aiPending && layAiError.valid()) {
            drawStatusDot(ctx, kPadX, aiErrorBodyY + 7.5, 3.2, pal.warning.withAlpha(0.88f));
            layAiError.drawAt(NSMakePoint(kPadX + 12.0, aiErrorBodyY));
        }
    }

    // -----------------------------------------------------------------------
    // Hit Testing & Interactions (Header & Body Separated Cleanly)
    // -----------------------------------------------------------------------
    int findAlignmentAtBodyPoint(NSPoint pt) const {
        if (alignRanges.empty()) return -1;
        const CGFloat tx = kPadX + 12.0;
        auto pickTightest = [&](int charIdx, bool isSrc) -> int {
            if (charIdx < 0) return -1;
            int bestIdx = -1;
            NSUInteger bestLen = NSUIntegerMax;
            for (size_t i = 0; i < alignRanges.size(); ++i) {
                const auto& ranges = isSrc ? alignRanges[i].srcRanges : alignRanges[i].trRanges;
                for (const NSRange& r : ranges) {
                    if (static_cast<NSUInteger>(charIdx) >= r.location &&
                        static_cast<NSUInteger>(charIdx) < NSMaxRange(r) &&
                        r.length < bestLen) {
                        bestLen = r.length;
                        bestIdx = static_cast<int>(i);
                    }
                }
            }
            return bestIdx;
        };
        int hit = pickTightest(laySentSrc.hitTestCharIndex(pt, NSMakePoint(tx, sentSrcBodyY)), true);
        if (hit >= 0) return hit;
        return pickTightest(laySentTr.hitTestCharIndex(pt, NSMakePoint(tx, sentTrBodyY)), false);
    }

    int findToggleBlockAtBodyPoint(NSPoint pt) const {
        for (const auto& bl : dictBlockLayouts) {
            if (bl.canExpand && !CGRectIsEmpty(bl.toggleBtnRect) && CGRectContainsPoint(bl.toggleBtnRect, pt)) {
                return static_cast<int>(bl.blockIndex);
            }
        }
        return -1;
    }

    void updateHeaderHoverAt(NSPoint pt) {
        bool nHw = !paragraphMode && !visionFallbackPending && CGRectContainsPoint(headwordRect, pt);
        bool nLem = !paragraphMode && lemmaChipClickable && CGRectContainsPoint(lemmaChipRect, pt);
        bool nWSpk = !paragraphMode && !visionFallbackPending && CGRectContainsPoint(wordSpeakerRect, pt);
        bool nPin = CGRectContainsPoint(pinBtnRect, pt);
        bool nCopy = paragraphMode && CGRectContainsPoint(paraCopyBtnRect, pt);

        if (nHw != hoverHeadword || nLem != hoverLemma || nWSpk != hoverWordSpeaker ||
            nPin != hoverPin || nCopy != hoverParaCopy) {
            hoverHeadword = nHw;
            hoverLemma = nLem;
            hoverWordSpeaker = nWSpk;
            hoverPin = nPin;
            hoverParaCopy = nCopy;
            if (nHw || nLem || nWSpk || nPin || nCopy) [[NSCursor pointingHandCursor] set];
            else [[NSCursor arrowCursor] set];
            if (headerView) [headerView setNeedsDisplay:YES];
        }
    }

    CGRect toggleRectForBlockIndex(int blockIdx) const {
        if (blockIdx < 0) return CGRectZero;
        for (const auto& bl : dictBlockLayouts) {
            if (static_cast<int>(bl.blockIndex) == blockIdx && !CGRectIsEmpty(bl.toggleBtnRect)) {
                return bl.toggleBtnRect;
            }
        }
        return CGRectZero;
    }

    void invalidateBodyHoverRect(int toggleIdx, bool spkHover, int alignIdx) {
        if (!bodyView) return;
        auto mark = [&](CGRect r, CGFloat pad) {
            if (!CGRectIsEmpty(r)) {
                [bodyView setNeedsDisplayInRect:NSInsetRect(NSRectFromCGRect(r), -pad, -pad)];
            }
        };
        if (toggleIdx >= 0) mark(toggleRectForBlockIndex(toggleIdx), 2.5);
        if (spkHover) mark(sentenceSpeakerRect, 3.0);
        if (alignIdx >= 0) mark(sentenceBoxRect, 2.5);
    }

    void updateBodyHoverAt(NSPoint pt) {
        int nToggle = !paragraphMode ? findToggleBlockAtBodyPoint(pt) : -1;
        bool nSSpk = !paragraphMode && CGRectContainsPoint(sentenceSpeakerRect, pt);
        int nAl = (!paragraphMode && hasAi && ai.ok && !nSSpk && nToggle < 0) ? findAlignmentAtBodyPoint(pt) : -1;

        if (nToggle != hoveredToggleBlockIdx || nSSpk != hoverSentenceSpeaker || nAl != hoveredAlignIdx) {
            const int prevToggle = hoveredToggleBlockIdx;
            const bool prevSSpk = hoverSentenceSpeaker;
            const int prevAl = hoveredAlignIdx;
            hoveredToggleBlockIdx = nToggle;
            hoverSentenceSpeaker = nSSpk;
            hoveredAlignIdx = nAl;
            if (nToggle >= 0 || nSSpk || nAl >= 0) [[NSCursor pointingHandCursor] set];
            else [[NSCursor arrowCursor] set];
            if (prevToggle != nToggle) {
                invalidateBodyHoverRect(prevToggle, false, -1);
                invalidateBodyHoverRect(nToggle, false, -1);
            }
            if (prevSSpk != nSSpk) invalidateBodyHoverRect(-1, true, -1);
            if (prevAl != nAl) invalidateBodyHoverRect(-1, false, 0);
        }
    }

    void clearHover() {
        bool hadHeader = hoverHeadword || hoverLemma || hoverWordSpeaker || hoverPin || hoverParaCopy;
        bool hadBody = hoverSentenceSpeaker || hoveredToggleBlockIdx >= 0 || hoveredAlignIdx >= 0;
        if (hadHeader || hadBody) {
            const int prevToggle = hoveredToggleBlockIdx;
            const bool prevSSpk = hoverSentenceSpeaker;
            const int prevAl = hoveredAlignIdx;
            hoverHeadword = hoverLemma = hoverWordSpeaker = hoverPin = hoverParaCopy = false;
            hoverSentenceSpeaker = false;
            hoveredToggleBlockIdx = -1;
            hoveredAlignIdx = -1;
            [[NSCursor arrowCursor] set];
            if (hadHeader && headerView) [headerView setNeedsDisplay:YES];
            if (hadBody) invalidateBodyHoverRect(prevToggle, prevSSpk, prevAl);
        }
    }

    void copyToPasteboard(const std::string& text) {
        if (text.empty()) return;
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        [pb setString:macui::nsFromUtf8(text) forType:NSPasteboardTypeString];
        copiedToastActive = true;
        const uint64_t gen = ++copiedToastGen;
        auto alive = aliveToken;
        Impl* raw = this;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(1.4 * NSEC_PER_SEC)),
                       dispatch_get_main_queue(), ^{
            if (!alive->load(std::memory_order_acquire) || raw->copiedToastGen != gen) return;
            raw->copiedToastActive = false;
            if (raw->visible && raw->headerView) [raw->headerView setNeedsDisplay:YES];
        });
        if (headerView) [headerView setNeedsDisplay:YES];
    }

    void handleHeaderClickAt(NSPoint pt) {
        if (CGRectContainsPoint(pinBtnRect, pt)) {
            pinned = !pinned;
            syncGlassAppearance();
            notifyState(false, paragraphMode);
            if (headerView) [headerView setNeedsDisplay:YES];
            return;
        }
        if (paragraphMode) {
            if (CGRectContainsPoint(paraCopyBtnRect, pt) && !paraText.empty()) {
                copyToPasteboard(paraText);
            }
            return;
        }
        if (!visionFallbackPending && CGRectContainsPoint(headwordRect, pt)) {
            copyToPasteboard(displayedHeadword());
            return;
        }
        if (lemmaChipClickable && CGRectContainsPoint(lemmaChipRect, pt)) {
            if (viewingLemma) {
                dict = preLemmaDict;
                viewingLemma = false;
            } else if (onLookup && !lemmaChipWord.empty()) {
                DictEntry le = onLookup(lemmaChipWord);
                if (le.found) {
                    preLemmaDict = dict;
                    dict = std::move(le);
                    viewingLemma = true;
                }
            }
            expandedBlocks.clear();
            buildOfflineLayouts();
            buildOnlineLayouts();
            resetScrollToTop();
            CGFloat desiredH = std::clamp<CGFloat>(totalContentH,
                                                   static_cast<CGFloat>(lastCfg.popupMinHeight),
                                                   static_cast<CGFloat>(placement.maxExpandHeightDip));
            syncSubviewFrames(placement.cardWidthDip, currentCardH, false);
            transitionHeightTo(desiredH, true);
            redrawAll();
            return;
        }
        if (!visionFallbackPending && CGRectContainsPoint(wordSpeakerRect, pt)) {
            if (onSpeak) {
                const bool wasSentenceActive = speaker.isSentenceActive();
                speaker.clickWord(displayedHeadword(), onSpeak, activeSourceLang());
                if (wasSentenceActive != speaker.isSentenceActive()) notifyState(false, paragraphMode);
                ensureAnimTimer();
                if (headerView) [headerView setNeedsDisplay:YES];
            }
        }
    }

    void handleBodyClickAt(NSPoint pt) {
        if (paragraphMode) return;

        int toggleIdx = findToggleBlockAtBodyPoint(pt);
        if (toggleIdx >= 0) {
            size_t idx = static_cast<size_t>(toggleIdx);
            if (idx >= expandedBlocks.size()) expandedBlocks.resize(idx + 1, false);
            expandedBlocks[idx] = !expandedBlocks[idx];
            buildOfflineLayouts();
            buildOnlineLayouts();
            // Smoothly resize popup to fit newly expanded/collapsed content (up to maxExpandHeightDip)
            CGFloat desiredH = std::clamp<CGFloat>(totalContentH,
                                                   static_cast<CGFloat>(lastCfg.popupMinHeight),
                                                   static_cast<CGFloat>(placement.maxExpandHeightDip));
            syncSubviewFrames(placement.cardWidthDip, currentCardH, true);
            transitionHeightTo(desiredH, true);
            redrawAll();
            return;
        }

        if (CGRectContainsPoint(sentenceSpeakerRect, pt) && !ai.sentence.text.empty()) {
            if (onSpeak) {
                const bool wasSentenceActive = speaker.isSentenceActive();
                auto stopFn = [this]() { if (onStopSpeak) onStopSpeak(); };
                speaker.clickSentence(ai.sentence.text, onSpeak, stopFn, activeSourceLang());
                if (wasSentenceActive != speaker.isSentenceActive()) notifyState(false, paragraphMode);
                ensureAnimTimer();
                if (bodyView) [bodyView setNeedsDisplay:YES];
            }
            return;
        }
        int alIdx = findAlignmentAtBodyPoint(pt);
        if (alIdx >= 0 && alIdx < static_cast<int>(alignRanges.size()) && onSpeak) {
            const CGFloat tx = kPadX + 12.0;
            const bool hitTr = laySentTr.valid() &&
                               laySentTr.hitTestCharIndex(pt, NSMakePoint(tx, sentTrBodyY)) >= 0;
            const auto& ar = alignRanges[static_cast<size_t>(alIdx)];
            const std::string& w = (hitTr && !ar.tgtSpeakText.empty()) ? ar.tgtSpeakText : ar.srcSpeakText;
            const std::string lang = (hitTr && !ar.tgtSpeakText.empty()) ? lastCfg.targetLanguage : activeSourceLang();
            if (!w.empty()) {
                const bool wasSentenceActive = speaker.isSentenceActive();
                speaker.clickInlineWord(w, onSpeak, lang);
                if (wasSentenceActive != speaker.isSentenceActive()) notifyState(false, paragraphMode);
                ensureAnimTimer();
                if (bodyView) [bodyView setNeedsDisplay:YES];
            }
        }
    }

    void handleWheelDeltaFallback(CGFloat deltaPts) {
        if (!visible || !bodyScroll || !bodyView) return;
        CGFloat viewportH = bodyScroll.contentView.bounds.size.height;
        CGFloat maxY = std::max<CGFloat>(0.0, bodyView.frame.size.height - viewportH);
        if (maxY <= 0.5) return;
        CGFloat next = std::clamp<CGFloat>(currentScrollY() - deltaPts, 0.0, maxY);
        [bodyScroll.contentView scrollToPoint:NSMakePoint(0.0, next)];
        [bodyScroll reflectScrolledClipView:bodyScroll.contentView];
        syncHeaderScrollHairline();
    }
};

} // namespace hoverdict

@implementation HoverDictPopupRootView
- (BOOL)isFlipped { return YES; }
- (BOOL)wantsUpdateLayer { return YES; }
- (void)updateLayer {}
- (void)viewDidChangeEffectiveAppearance {
    [super viewDidChangeEffectiveAppearance];
    auto* impl = static_cast<hoverdict::MacPopupPresenter::Impl*>(self.ownerImpl);
    if (impl) impl->handleAppearanceOrAccessibilityChanged();
}
- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    auto* impl = static_cast<hoverdict::MacPopupPresenter::Impl*>(self.ownerImpl);
    if (impl) impl->syncChromeLayers();
}
@end

@implementation HoverDictPopupRimView {
    CALayer* _outerRimLayer;
    CALayer* _innerRimLayer;
    CGFloat _radius;
    CGFloat _backingScale;
}
- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        self.wantsLayer = YES;
        _radius = 15.0;
        _backingScale = 2.0;
        _outerRimLayer = [CALayer layer];
        _innerRimLayer = [CALayer layer];
        _outerRimLayer.cornerCurve = kCACornerCurveContinuous;
        _innerRimLayer.cornerCurve = kCACornerCurveContinuous;
        [self.layer addSublayer:_outerRimLayer];
        [self.layer addSublayer:_innerRimLayer];
    }
    return self;
}
- (BOOL)isFlipped { return YES; }
- (BOOL)wantsUpdateLayer { return YES; }
- (void)updateLayer {}
- (NSView*)hitTest:(NSPoint)point { (void)point; return nil; }
- (void)syncRimGeometry {
    if (!self.layer || !_outerRimLayer || !_innerRimLayer) return;
    const CGFloat px = 1.0 / std::max<CGFloat>(1.0, _backingScale);
    const CGRect b = NSRectToCGRect(self.bounds);
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _outerRimLayer.frame = b;
    _outerRimLayer.cornerRadius = _radius;
    _outerRimLayer.borderWidth = px;

    const CGRect innerRect = (b.size.width > px * 2.0 && b.size.height > px * 2.0)
        ? CGRectInset(b, px, px)
        : b;
    _innerRimLayer.frame = innerRect;
    _innerRimLayer.cornerRadius = std::max<CGFloat>(0.0, _radius - px);
    _innerRimLayer.borderWidth = px;
    [CATransaction commit];
}
- (void)setFrameSize:(NSSize)newSize {
    [super setFrameSize:newSize];
    [self syncRimGeometry];
}
- (void)applyRimWithRadius:(CGFloat)radius
                outerColor:(NSColor*)outerColor
                innerColor:(NSColor*)innerColor
              backingScale:(CGFloat)scale {
    if (!self.layer || !_outerRimLayer || !_innerRimLayer) return;
    _radius = radius;
    _backingScale = std::max<CGFloat>(1.0, scale);
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _outerRimLayer.borderColor = outerColor ? outerColor.CGColor : nil;
    _innerRimLayer.borderColor = innerColor ? innerColor.CGColor : nil;
    [CATransaction commit];
    [self syncRimGeometry];
}
@end

@implementation HoverDictPopupScrollObserver
- (void)onScrollBoundsChanged:(NSNotification*)note {
    (void)note;
    auto* impl = static_cast<hoverdict::MacPopupPresenter::Impl*>(self.ownerImpl);
    if (impl) {
        impl->syncHeaderScrollHairline();
    }
}
- (void)onAccessibilityDisplayChanged:(NSNotification*)note {
    (void)note;
    auto* impl = static_cast<hoverdict::MacPopupPresenter::Impl*>(self.ownerImpl);
    if (impl) {
        impl->handleAppearanceOrAccessibilityChanged();
    }
}
@end

@implementation HoverDictPopupHeaderView {
    NSTrackingArea* _trackingArea;
}
- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)event { (void)event; return YES; }
- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_trackingArea) [self removeTrackingArea:_trackingArea];
    NSTrackingAreaOptions opts = NSTrackingMouseMoved | NSTrackingMouseEnteredAndExited |
                                 NSTrackingActiveAlways | NSTrackingInVisibleRect;
    _trackingArea = [[NSTrackingArea alloc] initWithRect:self.bounds options:opts owner:self userInfo:nil];
    [self addTrackingArea:_trackingArea];
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    auto* impl = static_cast<hoverdict::MacPopupPresenter::Impl*>(self.ownerImpl);
    if (!impl || !impl->visible) return;
    CGContextRef ctx = [[NSGraphicsContext currentContext] CGContext];
    if (!ctx) return;
    impl->drawHeader(ctx, self.bounds);
}
- (void)mouseMoved:(NSEvent*)event {
    auto* impl = static_cast<hoverdict::MacPopupPresenter::Impl*>(self.ownerImpl);
    if (!impl) return;
    impl->updateHeaderHoverAt([self convertPoint:event.locationInWindow fromView:nil]);
}
- (void)mouseExited:(NSEvent*)event {
    (void)event;
    auto* impl = static_cast<hoverdict::MacPopupPresenter::Impl*>(self.ownerImpl);
    if (impl) impl->clearHover();
}
- (void)mouseDown:(NSEvent*)event {
    auto* impl = static_cast<hoverdict::MacPopupPresenter::Impl*>(self.ownerImpl);
    if (!impl) return;
    impl->handleHeaderClickAt([self convertPoint:event.locationInWindow fromView:nil]);
}
@end

@implementation HoverDictPopupBodyView {
    NSTrackingArea* _trackingArea;
}
- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)event { (void)event; return YES; }
- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_trackingArea) [self removeTrackingArea:_trackingArea];
    NSTrackingAreaOptions opts = NSTrackingMouseMoved | NSTrackingMouseEnteredAndExited |
                                 NSTrackingActiveAlways | NSTrackingInVisibleRect;
    _trackingArea = [[NSTrackingArea alloc] initWithRect:self.bounds options:opts owner:self userInfo:nil];
    [self addTrackingArea:_trackingArea];
}
- (void)drawRect:(NSRect)dirtyRect {
    auto* impl = static_cast<hoverdict::MacPopupPresenter::Impl*>(self.ownerImpl);
    if (!impl || !impl->visible) return;
    CGContextRef ctx = [[NSGraphicsContext currentContext] CGContext];
    if (!ctx) return;
    impl->drawBody(ctx, dirtyRect);
}
- (void)mouseMoved:(NSEvent*)event {
    auto* impl = static_cast<hoverdict::MacPopupPresenter::Impl*>(self.ownerImpl);
    if (!impl) return;
    impl->updateBodyHoverAt([self convertPoint:event.locationInWindow fromView:nil]);
}
- (void)mouseExited:(NSEvent*)event {
    (void)event;
    auto* impl = static_cast<hoverdict::MacPopupPresenter::Impl*>(self.ownerImpl);
    if (impl) impl->clearHover();
}
- (void)mouseDown:(NSEvent*)event {
    auto* impl = static_cast<hoverdict::MacPopupPresenter::Impl*>(self.ownerImpl);
    if (!impl) return;
    impl->handleBodyClickAt([self convertPoint:event.locationInWindow fromView:nil]);
}
@end

@implementation HoverDictPopupShimmerView {
    CAGradientLayer* _barLayer;
    BOOL _animating;
    CGFloat _lastAnimW;
}
- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        self.wantsLayer = YES;
        self.layer.masksToBounds = YES;
        _barLayer = [CAGradientLayer layer];
        _barLayer.startPoint = CGPointMake(0.0, 0.5);
        _barLayer.endPoint = CGPointMake(1.0, 0.5);
        _barLayer.locations = @[ @0.0, @0.5, @1.0 ];
        [self.layer addSublayer:_barLayer];
        _animating = NO;
        _lastAnimW = 0.0;
    }
    return self;
}
- (BOOL)isFlipped { return YES; }
- (BOOL)wantsUpdateLayer { return YES; }
- (void)updateLayer {}
- (NSView*)hitTest:(NSPoint)point { (void)point; return nil; }
- (void)updateGradientWithAccent:(const hoverdict::ui::RgbaColor&)accent
                            glow:(const hoverdict::ui::RgbaColor&)glow {
    if (!_barLayer) return;
    NSColor* c0 = hoverdict::macui::toNsColor(accent, 0.0f);
    NSColor* c1 = hoverdict::macui::toNsColor(glow, 0.92f);
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _barLayer.colors = @[ (id)c0.CGColor, (id)c1.CGColor, (id)c0.CGColor ];
    [CATransaction commit];
}
- (void)syncBarAnimationForce:(BOOL)force {
    if (!_barLayer) return;
    const CGFloat w = self.bounds.size.width;
    const CGFloat h = self.bounds.size.height;
    if (!_animating || w <= 1.0 || h <= 0.1) {
        [_barLayer removeAnimationForKey:@"shimmerSweep"];
        _lastAnimW = 0.0;
        return;
    }
    if (!force && std::fabs(_lastAnimW - w) < 0.5 && [_barLayer animationForKey:@"shimmerSweep"] != nil) {
        return;
    }
    _lastAnimW = w;
    const CGFloat barW = w * 0.36;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _barLayer.bounds = CGRectMake(0.0, 0.0, barW, h);
    _barLayer.position = CGPointMake(-barW * 0.5, h * 0.5);
    [CATransaction commit];

    CABasicAnimation* anim = [CABasicAnimation animationWithKeyPath:@"position.x"];
    anim.fromValue = @(-barW * 0.5);
    anim.toValue = @(w + barW * 0.5);
    anim.duration = 0.87;
    anim.repeatCount = HUGE_VALF;
    anim.removedOnCompletion = NO;
    [_barLayer addAnimation:anim forKey:@"shimmerSweep"];
}
- (void)setFrameSize:(NSSize)newSize {
    [super setFrameSize:newSize];
    if (_animating) [self syncBarAnimationForce:NO];
}
- (void)setAnimating:(BOOL)animating {
    if (_animating == animating && (!animating || [_barLayer animationForKey:@"shimmerSweep"] != nil)) {
        return;
    }
    _animating = animating;
    [self syncBarAnimationForce:YES];
}
@end

@implementation HoverDictPopupPendingOverlayView {
    CALayer* _dotLayer;
    CALayer* _caretLayer;
}
- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        self.wantsLayer = YES;
        self.layer.masksToBounds = NO;
        _dotLayer = [CALayer layer];
        _dotLayer.hidden = YES;
        _caretLayer = [CALayer layer];
        _caretLayer.cornerRadius = 1.1;
        _caretLayer.hidden = YES;
        [self.layer addSublayer:_dotLayer];
        [self.layer addSublayer:_caretLayer];
    }
    return self;
}
- (BOOL)isFlipped { return YES; }
- (BOOL)wantsUpdateLayer { return YES; }
- (void)updateLayer {}
- (NSView*)hitTest:(NSPoint)point { (void)point; return nil; }
- (void)updateDotVisible:(BOOL)dotVis
                dotFrame:(CGRect)dotFrame
               dotRadius:(CGFloat)dotRadius
           dotMinOpacity:(float)dotMinOpacity
            caretVisible:(BOOL)caretVis
              caretFrame:(CGRect)caretFrame
             accentColor:(NSColor*)accentColor {
    CGColorRef cgAccent = accentColor ? accentColor.CGColor : nil;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (dotVis) {
        if (!CGRectEqualToRect(_dotLayer.frame, dotFrame)) _dotLayer.frame = dotFrame;
        _dotLayer.cornerRadius = dotRadius;
        _dotLayer.backgroundColor = cgAccent;
        _dotLayer.hidden = NO;
        if (![_dotLayer animationForKey:@"pulseOpacity"]) {
            CABasicAnimation* pulse = [CABasicAnimation animationWithKeyPath:@"opacity"];
            pulse.fromValue = @(1.0);
            pulse.toValue = @(dotMinOpacity);
            pulse.duration = 0.44;
            pulse.autoreverses = YES;
            pulse.repeatCount = HUGE_VALF;
            pulse.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut];
            pulse.removedOnCompletion = NO;
            [_dotLayer addAnimation:pulse forKey:@"pulseOpacity"];
        }
    } else if (!_dotLayer.hidden || [_dotLayer animationForKey:@"pulseOpacity"] != nil) {
        [_dotLayer removeAnimationForKey:@"pulseOpacity"];
        _dotLayer.hidden = YES;
    }

    if (caretVis) {
        if (!CGRectEqualToRect(_caretLayer.frame, caretFrame)) _caretLayer.frame = caretFrame;
        _caretLayer.backgroundColor = cgAccent;
        _caretLayer.hidden = NO;
        if (![_caretLayer animationForKey:@"caretPulse"]) {
            CABasicAnimation* pulse = [CABasicAnimation animationWithKeyPath:@"opacity"];
            pulse.fromValue = @(1.0);
            pulse.toValue = @(0.45);
            pulse.duration = 0.31;
            pulse.autoreverses = YES;
            pulse.repeatCount = HUGE_VALF;
            pulse.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut];
            pulse.removedOnCompletion = NO;
            [_caretLayer addAnimation:pulse forKey:@"caretPulse"];
        }
    } else if (!_caretLayer.hidden || [_caretLayer animationForKey:@"caretPulse"] != nil) {
        [_caretLayer removeAnimationForKey:@"caretPulse"];
        _caretLayer.hidden = YES;
    }
    [CATransaction commit];
}
@end

namespace hoverdict {

MacPopupPresenter::MacPopupPresenter() : impl_(std::make_unique<Impl>()) {}
MacPopupPresenter::~MacPopupPresenter() {
    if (impl_) impl_->aliveToken->store(false, std::memory_order_release);
    if (impl_ && impl_->scrollObserver) {
        [[NSNotificationCenter defaultCenter] removeObserver:impl_->scrollObserver];
        [[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver:impl_->scrollObserver];
    }
    hide();
}

void MacPopupPresenter::setSpeakCallback(SpeakCallback cb) { impl_->onSpeak = std::move(cb); }
void MacPopupPresenter::setStopSpeakCallback(StopSpeakCallback cb) { impl_->onStopSpeak = std::move(cb); }
void MacPopupPresenter::setLookupCallback(LookupCallback cb) { impl_->onLookup = std::move(cb); }
void MacPopupPresenter::setContainsCallback(ContainsCallback cb) { impl_->onContains = std::move(cb); }
void MacPopupPresenter::setStateCallback(StateCallback cb) { impl_->onState = std::move(cb); }

void MacPopupPresenter::onTtsStateChanged(uint64_t generation, bool speaking) {
    const bool wasSentenceActive = impl_->speaker.isSentenceActive();
    if (impl_->speaker.onTtsState(generation, speaking)) {
        if (wasSentenceActive != impl_->speaker.isSentenceActive()) {
            impl_->notifyState(false, impl_->paragraphMode);
        }
        impl_->ensureAnimTimer();
        impl_->redrawAll();
    }
}

void MacPopupPresenter::handleScrollWheelDelta(int wheelDelta) {
    impl_->handleWheelDeltaFallback(static_cast<CGFloat>(wheelDelta) * 0.35);
}

void MacPopupPresenter::showOffline(uint64_t requestId, const DictEntry& entry, const OcrHit& ocrHit,
                                    const CapturedImage& capInfo, const AppConfig& cfg, bool aiPending) {
    @autoreleasepool {
        impl_->initializingShow = true;
        impl_->ensurePanel();
        impl_->activeReqId = requestId;
        impl_->visible = true;
        impl_->paragraphMode = false;
        impl_->visionFallbackPending = false;
        impl_->pinned = false;
        impl_->viewingLemma = false;
        impl_->expandedBlocks.clear();
        impl_->copiedToastActive = false;
        ++impl_->copiedToastGen;
        impl_->paraLayoutDirty = false;
        impl_->uiLang = resolveUiLanguage(cfg.uiLanguage);
        impl_->targetLang = cfg.targetLanguage;
        impl_->lastCfg = cfg;
        impl_->syncGlassAppearance();
        impl_->dict = entry;
        impl_->preLemmaDict = {};
        impl_->ocrHit = ocrHit;
        impl_->ai = {};
        impl_->aiErrorText.clear();
        impl_->hasAi = false;
        impl_->aiPending = aiPending;
        impl_->aiRevealProgress = 1.0f;
        impl_->wordRect = ocrHit.wordRect;
        const PointI anchorPt{
            !ocrHit.wordRect.empty() ? (ocrHit.wordRect.left + ocrHit.wordRect.right) / 2 : capInfo.cursorX,
            !ocrHit.wordRect.empty() ? (ocrHit.wordRect.top + ocrHit.wordRect.bottom) / 2 : capInfo.cursorY
        };
        impl_->refreshLivePlacementBounds(anchorPt, capInfo);
        impl_->speaker.reset();
        impl_->clearHover();

        impl_->placement = computePopupPlacement(
            ocrHit.wordRect, impl_->monitorRect, impl_->workRect, impl_->isFullscreenApp,
            impl_->capDpi, static_cast<float>(cfg.popupWidth), static_cast<float>(cfg.popupMinHeight),
            static_cast<float>(cfg.popupMaxHeight), 150.0f);
        impl_->buildOfflineLayouts();
        impl_->buildOnlineLayouts();
        impl_->placement = computePopupPlacement(
            ocrHit.wordRect, impl_->monitorRect, impl_->workRect, impl_->isFullscreenApp,
            impl_->capDpi, static_cast<float>(cfg.popupWidth), static_cast<float>(cfg.popupMinHeight),
            static_cast<float>(cfg.popupMaxHeight), static_cast<float>(impl_->totalContentH));

        impl_->heightAnimating = false;
        impl_->streamingHeightLerp = false;
        impl_->currentCardH = impl_->placement.initialHeightDip;
        impl_->applyPanelFrame(impl_->currentCardH, /*preserveScroll=*/false);
        impl_->resetScrollToTop();
        impl_->panel.acceptsMouseMovedEvents = YES;
        impl_->beginShowFade();
        [impl_->panel orderFrontRegardless];
        impl_->initializingShow = false;
        impl_->syncChromeLayers();
        impl_->redrawAll();
        impl_->ensureAnimTimer();
        impl_->notifyState(true, false);
    }
}

void MacPopupPresenter::showVisionFallbackPending(uint64_t requestId, const CapturedImage& capInfo, const AppConfig& cfg) {
    @autoreleasepool {
        impl_->initializingShow = true;
        impl_->ensurePanel();
        impl_->activeReqId = requestId;
        impl_->visible = true;
        impl_->paragraphMode = false;
        impl_->visionFallbackPending = true;
        impl_->pinned = false;
        impl_->viewingLemma = false;
        impl_->expandedBlocks.clear();
        impl_->copiedToastActive = false;
        ++impl_->copiedToastGen;
        impl_->paraLayoutDirty = false;
        impl_->uiLang = resolveUiLanguage(cfg.uiLanguage);
        impl_->targetLang = cfg.targetLanguage;
        impl_->lastCfg = cfg;
        impl_->syncGlassAppearance();
        impl_->dict = {};
        impl_->ocrHit = {};
        impl_->ocrHit.wordRect = { capInfo.cursorX - 24, capInfo.cursorY - 12, capInfo.cursorX + 24, capInfo.cursorY + 12 };
        impl_->wordRect = impl_->ocrHit.wordRect;
        impl_->refreshLivePlacementBounds({ capInfo.cursorX, capInfo.cursorY }, capInfo);
        impl_->ai = {};
        impl_->aiErrorText.clear();
        impl_->hasAi = false;
        impl_->aiPending = true;
        impl_->speaker.reset();
        impl_->clearHover();

        impl_->placement = computePopupPlacement(
            impl_->wordRect, impl_->monitorRect, impl_->workRect, impl_->isFullscreenApp,
            impl_->capDpi, static_cast<float>(cfg.popupWidth), static_cast<float>(cfg.popupMinHeight),
            static_cast<float>(cfg.popupMaxHeight), 110.0f);
        impl_->buildOfflineLayouts();
        impl_->buildOnlineLayouts();
        impl_->placement = computePopupPlacement(
            impl_->wordRect, impl_->monitorRect, impl_->workRect, impl_->isFullscreenApp,
            impl_->capDpi, static_cast<float>(cfg.popupWidth), static_cast<float>(cfg.popupMinHeight),
            static_cast<float>(cfg.popupMaxHeight), static_cast<float>(impl_->totalContentH));

        impl_->heightAnimating = false;
        impl_->streamingHeightLerp = false;
        impl_->currentCardH = impl_->placement.initialHeightDip;
        impl_->applyPanelFrame(impl_->currentCardH, /*preserveScroll=*/false);
        impl_->resetScrollToTop();
        impl_->panel.acceptsMouseMovedEvents = YES;
        impl_->beginShowFade();
        [impl_->panel orderFrontRegardless];
        impl_->initializingShow = false;
        impl_->syncChromeLayers();
        impl_->redrawAll();
        impl_->ensureAnimTimer();
        impl_->notifyState(true, false);
    }
}

void MacPopupPresenter::applyAiResult(uint64_t requestId, const AiExplainResult& ai, const DictEntry* correctedDict) {
    if (requestId != impl_->activeReqId || !impl_->visible || impl_->paragraphMode) return;
    @autoreleasepool {
        const bool upgradingFromPartial = (impl_->hasAi && impl_->ai.ok && impl_->ai.isPartial);
        const bool wasVisionFallback = impl_->visionFallbackPending;
        const std::string prevHw = impl_->displayedHeadword();

        impl_->aiPending = ai.ok && ai.isPartial;
        impl_->visionFallbackPending = false;
        impl_->aiErrorText.clear();
        impl_->ai = ai;
        impl_->hasAi = ai.ok;

        bool dictChanged = wasVisionFallback || !ai.ok;
        if (ai.ok) {
            if (correctedDict) {
                impl_->dict = *correctedDict;
                applyAiDictionaryGaps(impl_->dict, ai, impl_->targetLang, impl_->onLookup);
                const bool hwChanged = !prevHw.empty() && toLowerUtf8(impl_->displayedHeadword()) != toLowerUtf8(prevHw);
                if (!ai.word.empty() && (hwChanged || wasVisionFallback)) impl_->ocrHit.word = ai.word;
                impl_->preLemmaDict = {};
                impl_->viewingLemma = false;
                impl_->expandedBlocks.clear();
                dictChanged = true;
                if (hwChanged || wasVisionFallback) impl_->resetScrollToTop();
            } else {
                if (!ai.word.empty() && !impl_->hasOfflineContent) {
                    if (impl_->displayedHeadword() != ai.word) {
                        if (impl_->onLookup) {
                            DictEntry resolved = impl_->onLookup(ai.word);
                            if (!resolved.found) resolved.headword = resolved.queriedWord = ai.word;
                            impl_->dict = std::move(resolved);
                        } else {
                            impl_->dict.headword = impl_->dict.queriedWord = ai.word;
                        }
                        impl_->ocrHit.word = ai.word;
                        dictChanged = true;
                    }
                }
                if (applyAiDictionaryGaps(impl_->dict, ai, impl_->targetLang, impl_->onLookup)) {
                    dictChanged = true;
                }
                if (dictChanged) {
                    impl_->preLemmaDict = {};
                    impl_->viewingLemma = false;
                    impl_->expandedBlocks.clear();
                }
            }
        }

        if (!upgradingFromPartial && ai.ok) {
            impl_->aiRevealProgress = 0.0f;
            impl_->aiRevealStartSec = CACurrentMediaTime();
        }

        bool senseMatchChanged = false;
        if (dictChanged) impl_->buildOfflineLayouts();
        else senseMatchChanged = impl_->syncOfflineSenseMatches(/*snapImmediate=*/false, /*force=*/!upgradingFromPartial);
        impl_->buildOnlineLayouts(/*reuseUnchanged=*/upgradingFromPartial && !dictChanged);
        impl_->syncSubviewFrames(impl_->placement.cardWidthDip, impl_->currentCardH, true);

        auto tr = decideOnlineTransition(impl_->placement, static_cast<float>(impl_->currentCardH),
                                         static_cast<float>(impl_->totalContentH));
        if (dictChanged && !tr.shouldAnimateExpand) {
            CGFloat desiredH = std::clamp<CGFloat>(impl_->totalContentH,
                                                   static_cast<CGFloat>(impl_->lastCfg.popupMinHeight),
                                                   static_cast<CGFloat>(impl_->placement.maxExpandHeightDip));
            if (std::fabs(desiredH - impl_->currentCardH) > 0.5) {
                tr.shouldAnimateExpand = true;
                tr.targetHeightDip = static_cast<float>(desiredH);
            }
        }

        if (upgradingFromPartial) {
            if (tr.shouldAnimateExpand || impl_->streamingHeightLerp) {
                impl_->animTargetH = std::clamp<CGFloat>(tr.targetHeightDip,
                                                         static_cast<CGFloat>(impl_->lastCfg.popupMinHeight),
                                                         static_cast<CGFloat>(impl_->placement.maxExpandHeightDip));
                impl_->heightAnimating = false;
                impl_->streamingHeightLerp = (std::fabs(impl_->animTargetH - impl_->currentCardH) > 0.45);
            }
        } else {
            impl_->transitionHeightTo(tr.targetHeightDip, tr.shouldAnimateExpand);
        }
        impl_->ensureAnimTimer();
        if (!upgradingFromPartial || dictChanged) {
            impl_->redrawAll();
        } else {
            impl_->syncPendingIndicators();
            if (impl_->bodyView) {
                if (senseMatchChanged || impl_->aiRevealProgress < 0.999f || impl_->isAnyReelAnimating() ||
                    !impl_->hasOfflineContent) {
                    [impl_->bodyView setNeedsDisplay:YES];
                } else {
                    const CGFloat dirtyY = std::max<CGFloat>(0.0, impl_->onlineStartBodyY - 4.0);
                    const CGFloat dirtyH = std::max<CGFloat>(16.0, impl_->bodyView.frame.size.height - dirtyY + 4.0);
                    [impl_->bodyView setNeedsDisplayInRect:NSMakeRect(0.0, dirtyY, impl_->placement.cardWidthDip, dirtyH)];
                }
            }
        }
    }
}

void MacPopupPresenter::updateAiAlignments(uint64_t requestId, const std::vector<WordAlignment>& alignments) {
    if (requestId != impl_->activeReqId || !impl_->visible || impl_->paragraphMode || !impl_->hasAi || !impl_->ai.ok) {
        return;
    }
    @autoreleasepool {
        impl_->ai.alignments = alignments;
        const bool hadCtx = !impl_->ai.contextMeaning.empty();
        if (backfillTranslationHighlightFromAlignments(impl_->ai.sentence, impl_->ai.translation,
                                                       impl_->ai.alignments, &impl_->ai.contextMeaning)) {
            impl_->trHlRanges = impl_->laySentTr.rangesFromUtf8Spans(impl_->ai.translation.highlights);
        }
        if (!hadCtx && !impl_->ai.contextMeaning.empty()) {
            impl_->syncOfflineSenseMatches(/*snapImmediate=*/false);
            impl_->buildOnlineLayouts();
            impl_->ensureAnimTimer();
        }
        impl_->rebuildAlignmentRanges();
        if (impl_->bodyView && impl_->panel) {
            NSPoint winPt = [impl_->panel mouseLocationOutsideOfEventStream];
            NSPoint bodyPt = [impl_->bodyView convertPoint:winPt fromView:nil];
            if (NSPointInRect(bodyPt, impl_->bodyView.visibleRect)) {
                impl_->hoveredAlignIdx = impl_->findAlignmentAtBodyPoint(bodyPt);
            }
            [impl_->bodyView setNeedsDisplay:YES];
        }
    }
}

void MacPopupPresenter::updateAnchorWordRect(uint64_t requestId, const RectI& wordRect) {
    if (requestId != impl_->activeReqId || !impl_->visible || impl_->paragraphMode || wordRect.empty()) return;
    impl_->wordRect = wordRect;
    impl_->ocrHit.wordRect = wordRect;
    if (!impl_->pinned && !impl_->monitorRect.empty()) {
        const RectI cardR = impl_->currentCardScreenRect();
        const bool overlaps = !cardR.empty() &&
            wordRect.right > cardR.left - 2 && wordRect.left < cardR.right + 2 &&
            wordRect.bottom > cardR.top - 2 && wordRect.top < cardR.bottom + 2;
        if (overlaps) {
            @autoreleasepool {
                platform::refreshDisplayCache();
                const auto liveDisp = platform::getDisplayInfoAtPoint({
                    (wordRect.left + wordRect.right) / 2,
                    (wordRect.top + wordRect.bottom) / 2
                });
                if (!liveDisp.monitorRect.empty()) impl_->monitorRect = liveDisp.monitorRect;
                if (!liveDisp.workRect.empty()) impl_->workRect = liveDisp.workRect;
                impl_->placement = computePopupPlacement(
                    impl_->wordRect, impl_->monitorRect, impl_->workRect, impl_->isFullscreenApp,
                    impl_->capDpi, static_cast<float>(impl_->lastCfg.popupWidth),
                    static_cast<float>(impl_->lastCfg.popupMinHeight),
                    static_cast<float>(impl_->lastCfg.popupMaxHeight),
                    static_cast<float>(impl_->currentCardH));
                impl_->currentCardH = std::min<CGFloat>(impl_->currentCardH, impl_->placement.maxExpandHeightDip);
                impl_->animTargetH = std::min<CGFloat>(impl_->animTargetH, impl_->placement.maxExpandHeightDip);
                impl_->applyPanelFrame(impl_->currentCardH, /*preserveScroll=*/true);
                impl_->redrawAll();
            }
        }
    }
    impl_->notifyState(false, false);
}

void MacPopupPresenter::finishAiPending(uint64_t requestId, bool hideIfBlank, const std::string& errorMessage) {
    if (requestId != impl_->activeReqId || !impl_->visible) return;
    @autoreleasepool {
        impl_->aiPending = false;
        if (hideIfBlank && !impl_->hasOfflineContent && !impl_->hasAi && errorMessage.empty()) {
            hide();
            return;
        }
        impl_->aiErrorText = errorMessage;
        impl_->buildOfflineLayouts();
        impl_->buildOnlineLayouts();
        impl_->syncSubviewFrames(impl_->placement.cardWidthDip, impl_->currentCardH, true);
        CGFloat desiredH = std::clamp<CGFloat>(impl_->totalContentH,
                                               static_cast<CGFloat>(impl_->lastCfg.popupMinHeight),
                                               static_cast<CGFloat>(impl_->placement.maxExpandHeightDip));
        impl_->transitionHeightTo(desiredH, true);
        impl_->ensureAnimTimer();
        impl_->redrawAll();
    }
}

void MacPopupPresenter::showParagraphPending(uint64_t requestId, const RectI& regionRect,
                                             const CapturedImage& capInfo, const AppConfig& cfg,
                                             const std::string& providerLabel) {
    @autoreleasepool {
        impl_->initializingShow = true;
        impl_->ensurePanel();
        impl_->activeReqId = requestId;
        impl_->visible = true;
        impl_->paragraphMode = true;
        impl_->visionFallbackPending = false;
        impl_->pinned = false;
        impl_->copiedToastActive = false;
        ++impl_->copiedToastGen;
        impl_->paraLayoutDirty = false;
        impl_->uiLang = resolveUiLanguage(cfg.uiLanguage);
        impl_->targetLang = cfg.targetLanguage;
        impl_->lastCfg = cfg;
        impl_->syncGlassAppearance();
        impl_->wordRect = regionRect;
        const PointI regionCenter{
            (regionRect.left + regionRect.right) / 2,
            (regionRect.top + regionRect.bottom) / 2
        };
        impl_->refreshLivePlacementBounds(regionCenter, capInfo);
        impl_->paraProviderLabel = providerLabel;
        impl_->paraText.clear();
        impl_->paraStatusText.clear();
        impl_->paraError = false;
        impl_->aiPending = true;
        impl_->speaker.reset();
        impl_->clearHover();

        impl_->placement = computeSidePopupPlacement(
            regionRect, impl_->monitorRect, impl_->workRect, impl_->isFullscreenApp,
            impl_->capDpi, static_cast<float>(cfg.popupWidth), static_cast<float>(cfg.popupMinHeight),
            static_cast<float>(cfg.popupMaxHeight), 140.0f);
        impl_->buildParagraphLayouts();
        impl_->placement = computeSidePopupPlacement(
            regionRect, impl_->monitorRect, impl_->workRect, impl_->isFullscreenApp,
            impl_->capDpi, static_cast<float>(cfg.popupWidth), static_cast<float>(cfg.popupMinHeight),
            static_cast<float>(cfg.popupMaxHeight), static_cast<float>(impl_->totalContentH));

        impl_->heightAnimating = false;
        impl_->streamingHeightLerp = false;
        impl_->currentCardH = impl_->placement.initialHeightDip;
        impl_->applyPanelFrame(impl_->currentCardH, /*preserveScroll=*/false);
        impl_->resetScrollToTop();
        impl_->panel.acceptsMouseMovedEvents = YES;
        impl_->beginShowFade();
        [impl_->panel orderFrontRegardless];
        impl_->initializingShow = false;
        impl_->syncChromeLayers();
        impl_->redrawAll();
        impl_->ensureAnimTimer();
        impl_->notifyState(true, true);
    }
}

void MacPopupPresenter::appendParagraphStreamChunk(uint64_t requestId, const std::string& deltaUtf8) {
    if (requestId != impl_->activeReqId || !impl_->visible || !impl_->paragraphMode || deltaUtf8.empty()) return;
    @autoreleasepool {
        const bool wasEmpty = impl_->paraText.empty();
        impl_->paraText += deltaUtf8;
        if (wasEmpty) {
            impl_->paraLayoutDirty = false;
            impl_->buildParagraphLayouts();
            CGFloat desiredH = std::clamp<CGFloat>(impl_->totalContentH,
                                                   static_cast<CGFloat>(impl_->lastCfg.popupMinHeight),
                                                   static_cast<CGFloat>(impl_->placement.maxExpandHeightDip));
            impl_->syncSubviewFrames(impl_->placement.cardWidthDip, impl_->currentCardH, true);
            if (std::fabs(desiredH - impl_->currentCardH) > 0.45) {
                impl_->animTargetH = desiredH;
                impl_->heightAnimating = false;
                impl_->streamingHeightLerp = true;
            }
            impl_->ensureAnimTimer();
            impl_->redrawAll();
        } else {
            // Coalesce bursty SSE tokens to at most one NSTextStorage/NSLayoutManager rebuild per VBlank tick.
            impl_->paraLayoutDirty = true;
            impl_->ensureAnimTimer();
        }
    }
}

void MacPopupPresenter::finishParagraphStream(uint64_t requestId, bool ok,
                                              const std::string& finalProviderLabel,
                                              const std::string& errorMessage) {
    if (requestId != impl_->activeReqId || !impl_->visible || !impl_->paragraphMode) return;
    @autoreleasepool {
        impl_->aiPending = false;
        impl_->paraLayoutDirty = false;
        if (!finalProviderLabel.empty()) impl_->paraProviderLabel = finalProviderLabel;
        impl_->paraError = !ok;
        impl_->paraStatusText = errorMessage;
        impl_->buildParagraphLayouts();
        impl_->syncSubviewFrames(impl_->placement.cardWidthDip, impl_->currentCardH, true);
        CGFloat desiredH = std::clamp<CGFloat>(impl_->totalContentH,
                                               static_cast<CGFloat>(impl_->lastCfg.popupMinHeight),
                                               static_cast<CGFloat>(impl_->placement.maxExpandHeightDip));
        impl_->transitionHeightTo(desiredH, true);
        impl_->ensureAnimTimer();
        impl_->redrawAll();
    }
}

void MacPopupPresenter::speakWord() {
    if (impl_->onSpeak && !impl_->displayedHeadword().empty()) {
        const bool wasSentenceActive = impl_->speaker.isSentenceActive();
        impl_->speaker.clickWord(impl_->displayedHeadword(), impl_->onSpeak, impl_->activeSourceLang());
        if (wasSentenceActive != impl_->speaker.isSentenceActive()) {
            impl_->notifyState(false, impl_->paragraphMode);
        }
        impl_->ensureAnimTimer();
        if (impl_->headerView) [impl_->headerView setNeedsDisplay:YES];
    }
}

void MacPopupPresenter::hide() {
    if (!impl_->visible) return;
    @autoreleasepool {
        impl_->visible = false;
        impl_->initializingShow = false;
        impl_->pinned = false;
        impl_->copiedToastActive = false;
        ++impl_->copiedToastGen;
        impl_->aiPending = false;
        impl_->paraLayoutDirty = false;
        impl_->heightAnimating = false;
        impl_->streamingHeightLerp = false;
        impl_->speaker.reset();
        impl_->clearHover();
        impl_->syncPendingIndicators();
        if (!impl_->panel || !impl_->panel.isVisible || impl_->fadeAlpha <= 0.04f) {
            impl_->completeFadeOut();
        } else {
            impl_->panel.acceptsMouseMovedEvents = NO;
            impl_->panel.ignoresMouseEvents = YES;
            impl_->fadeStartAlpha = std::clamp(impl_->fadeAlpha, 0.04f, 1.0f);
            impl_->fadeDurationSec = std::max(0.045, Impl::kFadeOutDurationSec * impl_->fadeStartAlpha);
            impl_->fadePhase = Impl::FadePhase::FadingOut;
            impl_->fadeStartSec = CACurrentMediaTime();
            impl_->ensureAnimTimer();
        }
    }
    impl_->notifyState(false, false);
}

void MacPopupPresenter::hideImmediate() {
    @autoreleasepool {
        const bool wasVisible = impl_->visible;
        impl_->visible = false;
        impl_->initializingShow = false;
        impl_->pinned = false;
        impl_->copiedToastActive = false;
        ++impl_->copiedToastGen;
        impl_->aiPending = false;
        impl_->paraLayoutDirty = false;
        impl_->heightAnimating = false;
        impl_->streamingHeightLerp = false;
        impl_->speaker.reset();
        impl_->clearHover();
        impl_->syncPendingIndicators();
        impl_->completeFadeOut();
        if (wasVisible) impl_->notifyState(false, false);
    }
}

void MacPopupPresenter::finishDismissIfFading() {
    if (!impl_->visible && impl_->fadePhase == Impl::FadePhase::FadingOut) {
        @autoreleasepool {
            impl_->completeFadeOut();
        }
    }
}

bool MacPopupPresenter::isPinned() const {
    return impl_ && impl_->visible && impl_->pinned;
}

uint32_t MacPopupPresenter::windowNumber() const {
    if (!impl_ || !impl_->visible || !impl_->panel || !impl_->panel.isVisible) return 0;
    NSInteger num = impl_->panel.windowNumber;
    return (num > 0) ? static_cast<uint32_t>(num) : 0;
}

} // namespace hoverdict
