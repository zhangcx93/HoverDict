#include "ui/macos/macos_caption_panel.h"
#include "ui/macos/macos_ui_common.h"
#include "ui/caption_animator.h"

#include "common/i18n.h"
#include "common/utf8.h"
#include "platform/platform.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

namespace hoverdict {

namespace {

struct MacCaptionLineLayout {
    uint64_t segmentId = 0;
    bool isTranslation = false;
    bool dimmedSlot = false;
    std::string utf8;
    std::u16string u16;
    std::vector<size_t> u16ToU8;
    NSTextStorage* storage = nil;
    NSLayoutManager* layoutManager = nil;
    NSTextContainer* container = nil;
    RectF rectDip{};
};

struct MacCaptionVisualBlock {
    uint64_t segmentId = 0;
    bool dimmedPassingSlot = false;
    float feedTopDip = 0.0f;
    float topDip = 0.0f;
    float heightDip = 0.0f;
    int origLineIdx = -1;
    int transLineIdx = -1;
};

enum class MacDragKind : uint8_t {
    None = 0,
    MoveWindow,
    ResizeL, ResizeR, ResizeT, ResizeB,
    ResizeTL, ResizeTR, ResizeBL, ResizeBR
};

} // namespace

} // namespace hoverdict

@interface HoverDictCaptionPanelWindow : NSPanel
@end

@implementation HoverDictCaptionPanelWindow
- (BOOL)canBecomeKeyWindow { return NO; }
- (BOOL)canBecomeMainWindow { return NO; }
@end

@interface HoverDictCaptionContentView : NSView
@property(nonatomic, assign) hoverdict::MacCaptionPanel::Impl* owner;
@end

namespace hoverdict {

struct MacCaptionPanel::Impl {
    Callbacks cbs;
    HoverDictCaptionPanelWindow* panel = nil;
    NSView* glassView = nil;
    HoverDictCaptionContentView* contentView = nil;
    NSTrackingArea* trackingArea = nil;
    NSTimer* animTimer = nil;
    NSTimer* meterTimer = nil;
    NSTimer* lockHoverTimer = nil;

    bool visible = false;
    bool dark = true;
    std::string theme = "dark";
    UiLang uiLang = UiLang::En;
    int fontSizePt = ui::kCaptionDefaultFontSizePt;

    int winLeftPts = 120;
    int winTopPts = 120;
    int winWPts = static_cast<int>(ui::kCaptionDefaultWidthDip);
    int winHPts = static_cast<int>(ui::kCaptionDefaultHeightDip);

    CaptionViewSnapshot liveSnapshot;
    CaptionViewSnapshot displayedSnapshot;
    bool hoverFrozen = false;
    bool hasPendingFrozenSnapshot = false;
    ui::CaptionTextAnimator textAnim;

    bool transparentMode = false;
    ui::CaptionTransStyle transStyle{};
    float backdropMix = 1.0f;
    float glassMix = 0.0f;

    bool locked = false;
    bool unlockZoneHovered = false;
    bool unlockPillHovered = false;
    float unlockReveal = 0.0f;
    bool mouseInside = false;
    uint64_t toolbarHoldUntilMs = 0;
    float toolbarReveal = 0.0f;
    float liveMeterSmoothed = 0.0f;
    float lastRenderedMeter = 0.0f;
    std::chrono::steady_clock::time_point lastAnimTick;

    bool pinnedToLive = true;
    float scrollY = 0.0f;
    float targetScrollY = 0.0f;
    float minScrollY = 0.0f;
    float maxScrollY = 0.0f;
    float totalFeedHeightDip = 0.0f;

    ui::CaptionControlHit hoveredControl = ui::CaptionControlHit::None;
    ui::CaptionControlHit pressedControl = ui::CaptionControlHit::None;
    MacDragKind activeDrag = MacDragKind::None;
    MacDragKind hoverResize = MacDragKind::None;
    PointI dragStartQuartz{};
    RectI dragStartRect{};
    bool dragMoved = false;

    ui::CaptionToolbarLabels labels;
    ui::CaptionToolbarMeasure measure;
    ui::CaptionChromeLayout chrome;
    std::vector<MacCaptionLineLayout> renderedLines;
    std::vector<MacCaptionVisualBlock> visualBlocks;

    void ensurePanelCreated() {
        if (panel) return;
        NSRect initRect = NSMakeRect(120, 120, winWPts, winHPts);
        panel = [[HoverDictCaptionPanelWindow alloc]
            initWithContentRect:initRect
                      styleMask:(NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel)
                        backing:NSBackingStoreBuffered
                          defer:NO];
        panel.opaque = NO;
        panel.backgroundColor = [NSColor clearColor];
        panel.hasShadow = YES;
        panel.hidesOnDeactivate = NO;
        panel.floatingPanel = YES;
        panel.becomesKeyOnlyIfNeeded = YES;
        panel.level = NSStatusWindowLevel + 1;
        panel.sharingType = NSWindowSharingReadOnly;
        panel.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                   NSWindowCollectionBehaviorFullScreenAuxiliary |
                                   NSWindowCollectionBehaviorStationary |
                                   NSWindowCollectionBehaviorIgnoresCycle;

        glassView = macui::makeGlassSurface(panel.contentView.bounds, 13.0, false, nil, NSVisualEffectMaterialHUDWindow);
        glassView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [panel.contentView addSubview:glassView];

        contentView = [[HoverDictCaptionContentView alloc] initWithFrame:panel.contentView.bounds];
        contentView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        contentView.owner = this;
        [panel.contentView addSubview:contentView];
    }

    void queryScreenBoundsAtCursor(RectI& outWork, RectI& outMon) const {
        NSPoint mouseLoc = [NSEvent mouseLocation];
        NSScreen* target = nil;
        for (NSScreen* sc in [NSScreen screens]) {
            if (NSPointInRect(mouseLoc, sc.frame)) { target = sc; break; }
        }
        if (!target) target = [NSScreen mainScreen] ?: ([NSScreen screens].firstObject);
        if (!target) {
            outWork = outMon = { 0, 0, 1440, 900 };
            return;
        }
        const CGFloat pH = macui::primaryDisplayHeightPts();
        NSRect mf = target.frame;
        NSRect vf = target.visibleFrame;
        outMon = {
            static_cast<int>(std::lround(mf.origin.x)),
            static_cast<int>(std::lround(pH - (mf.origin.y + mf.size.height))),
            static_cast<int>(std::lround(mf.origin.x + mf.size.width)),
            static_cast<int>(std::lround(pH - mf.origin.y))
        };
        outWork = {
            static_cast<int>(std::lround(vf.origin.x)),
            static_cast<int>(std::lround(pH - (vf.origin.y + vf.size.height))),
            static_cast<int>(std::lround(vf.origin.x + vf.size.width)),
            static_cast<int>(std::lround(pH - vf.origin.y))
        };
    }

    void applyPanelQuartzRect(bool redraw = true) {
        if (!panel) return;
        RectI q{ winLeftPts, winTopPts, winLeftPts + winWPts, winTopPts + winHPts };
        [panel setFrame:macui::quartzRectToAppKit(q) display:(redraw ? YES : NO)];
    }

    void rebuildLayouts() {
        labels = ui::buildCaptionToolbarLabels(uiLang, displayedSnapshot.paused, displayedSnapshot.source);
        measure = ui::estimateCaptionToolbarMeasure(labels);
        NSFont* tbFont = macui::uiFont(11.5, NSFontWeightMedium);
        auto measW = [&](const std::string& s, float minW) -> float {
            if (s.empty()) return minW;
            NSSize sz = [macui::nsFromUtf8(s) sizeWithAttributes:@{ NSFontAttributeName : tbFont }];
            return std::max(minW, static_cast<float>(std::ceil(sz.width)));
        };
        measure.pausedTextW    = measW(labels.pausedBadge, 32.0f);
        measure.sourceSystemW  = measW(labels.sourceSystem, 30.0f);
        measure.sourceMicW     = measW(labels.sourceMic, 22.0f);
        measure.modeOrigW      = measW(labels.modeOrig, 36.0f);
        measure.modeTransW     = measW(labels.modeTrans, 34.0f);
        measure.modeBilingualW = measW(labels.modeBilingual, 40.0f);
        measure.unlockTextW    = measW(labels.unlockTip, 36.0f);
        measure.jumpLiveTextW  = measW(labels.jumpLive, 36.0f);

        const bool showJump = !pinnedToLive && (maxScrollY - minScrollY) > 4.0f;
        chrome = ui::computeCaptionChromeLayout(
            static_cast<float>(winWPts), static_cast<float>(winHPts),
            fontSizePt, locked, showJump, measure);

        const bool hadBlocksBefore = !visualBlocks.empty();
        uint64_t anchorSegId = 0;
        float anchorRelY = 0.0f;
        if (hadBlocksBefore) {
            for (const auto& blk : visualBlocks) {
                if (blk.feedTopDip + blk.heightDip >= scrollY) {
                    anchorSegId = blk.segmentId;
                    anchorRelY = scrollY - blk.feedTopDip;
                    break;
                }
            }
        }

        renderedLines.clear();
        visualBlocks.clear();
        const auto& segs = displayedSnapshot.segments;
        if (segs.empty()) {
            totalFeedHeightDip = minScrollY = maxScrollY = scrollY = targetScrollY = 0.0f;
            pinnedToLive = true;
            return;
        }

        const ui::ThemePalette pal = ui::getThemePalette(dark);
        const CaptionDisplayMode mode = displayedSnapshot.displayMode;
        const float textMaxW = std::max(120.0f, chrome.bodyViewportDip.width());
        const float bodyH = std::max(32.0f, chrome.bodyViewportDip.height());
        const CGFloat transSz = static_cast<CGFloat>(ui::clampCaptionFontSizePt(fontSizePt));
        const CGFloat origSz  = std::max<CGFloat>(12.0, std::round(transSz * 0.88 * 2.0) * 0.5);
        const float transMix = std::clamp(1.0f - backdropMix, 0.0f, 1.0f);

        auto buildLine = [&](uint64_t segId, const std::string& raw, bool isTrans,
                             bool passingSlot, bool singlePrimary) -> int {
            std::string txt = trimAscii(raw);
            if (txt.empty()) return -1;

            MacCaptionLineLayout item;
            item.segmentId = segId;
            item.isTranslation = isTrans;
            item.dimmedSlot = passingSlot;
            item.utf8 = std::move(txt);
            item.u16 = ui::utf8ToUtf16WithOffsets(item.utf8, &item.u16ToU8);
            if (item.u16.empty()) return -1;

            NSString* ns = [NSString stringWithCharacters:reinterpret_cast<const unichar*>(item.u16.data())
                                                   length:item.u16.size()];
            if (!ns || ns.length == 0) return -1;

            NSFont* font = (isTrans || singlePrimary) ? macui::uiFont(transSz, NSFontWeightSemibold)
                                                      : macui::uiFont(origSz, NSFontWeightRegular);
            const bool primary = (isTrans || singlePrimary);
            NSColor* cardCol = passingSlot
                ? macui::toNsColor(pal.textSecondary, 0.72f)
                : (primary ? macui::toNsColor(pal.textPrimary)
                           : macui::toNsColor(pal.textSecondary, 0.88f));
            NSColor* cinemaCol = [NSColor colorWithSRGBRed:transStyle.textColor.r
                                                     green:transStyle.textColor.g
                                                      blue:transStyle.textColor.b
                                                     alpha:1.0];
            NSColor* col = (transMix > 0.02f)
                ? ([cardCol blendedColorWithFraction:transMix ofColor:cinemaCol] ?: cinemaCol)
                : cardCol;

            NSMutableParagraphStyle* ps = [[NSMutableParagraphStyle alloc] init];
            ps.lineSpacing = 2.2;
            ps.lineBreakMode = NSLineBreakByWordWrapping;

            NSMutableDictionary* attrs = [@{
                NSFontAttributeName : font,
                NSForegroundColorAttributeName : col,
                NSParagraphStyleAttributeName : ps
            } mutableCopy];
            if (transMix > 0.02f) {
                if (transStyle.drawOutline) {
                    attrs[NSStrokeColorAttributeName] = [NSColor colorWithSRGBRed:0.0 green:0.0 blue:0.0 alpha:(0.95 * transMix)];
                    attrs[NSStrokeWidthAttributeName] = @(-3.0 * transMix);
                }
                if (transStyle.drawShadow) {
                    NSShadow* sh = [[NSShadow alloc] init];
                    sh.shadowColor = [NSColor colorWithSRGBRed:0.0 green:0.0 blue:0.0 alpha:((transStyle.drawOutline ? 0.70 : 0.88) * transMix)];
                    sh.shadowOffset = NSMakeSize(0.0, -1.6);
                    sh.shadowBlurRadius = transStyle.drawOutline ? 2.0 : 2.6;
                    attrs[NSShadowAttributeName] = sh;
                }
            }

            item.storage = [[NSTextStorage alloc] initWithString:ns attributes:attrs];
            item.layoutManager = [[NSLayoutManager alloc] init];
            item.container = [[NSTextContainer alloc] initWithContainerSize:NSMakeSize(textMaxW, 2000.0)];
            item.container.lineFragmentPadding = 0.0;
            [item.layoutManager addTextContainer:item.container];
            [item.storage addLayoutManager:item.layoutManager];
            (void)[item.layoutManager glyphRangeForTextContainer:item.container];
            NSRect used = [item.layoutManager usedRectForTextContainer:item.container];
            const float h = std::max(14.0f, static_cast<float>(std::ceil(used.size.height)));
            item.rectDip = { chrome.bodyViewportDip.left, 0.0f, chrome.bodyViewportDip.left + textMaxW, h };

            const int idx = static_cast<int>(renderedLines.size());
            renderedLines.push_back(std::move(item));
            return idx;
        };

        auto appendBlock = [&](const CaptionSegment& seg, bool passingSlot, float yTop) -> float {
            const bool wantOrig  = (mode == CaptionDisplayMode::OriginalOnly || mode == CaptionDisplayMode::Bilingual);
            const bool wantTrans = (mode == CaptionDisplayMode::TranslationOnly || mode == CaptionDisplayMode::Bilingual);
            const std::string& effOrig = textAnim.displayedOriginal(seg);
            const std::string& effTrans = textAnim.displayedTranslation(seg);
            std::string origStr = wantOrig ? effOrig : std::string();
            std::string transStr = wantTrans ? effTrans : std::string();
            // In TranslationOnly mode, never flash foreign original text while waiting for translation;
            // only fall back when confirmed already in target language (`seg.sameLanguage`).
            if (mode == CaptionDisplayMode::TranslationOnly && transStr.empty() &&
                seg.sameLanguage && !effOrig.empty()) {
                transStr = effOrig;
            }
            const bool singlePrimary = (mode != CaptionDisplayMode::Bilingual) ||
                                       origStr.empty() ||
                                       (transStr.empty() && !seg.streaming);

            MacCaptionVisualBlock blk;
            blk.segmentId = seg.id;
            blk.dimmedPassingSlot = passingSlot;
            blk.feedTopDip = yTop;
            blk.topDip = yTop;
            float cy = yTop;
            if (!origStr.empty()) {
                blk.origLineIdx = buildLine(seg.id, origStr, false, passingSlot, singlePrimary);
                if (blk.origLineIdx >= 0) {
                    auto& rl = renderedLines[static_cast<size_t>(blk.origLineIdx)];
                    const float h = rl.rectDip.height();
                    rl.rectDip.top = cy; rl.rectDip.bottom = cy + h;
                    cy += h;
                }
            }
            if (!transStr.empty()) {
                if (blk.origLineIdx >= 0) cy += (passingSlot ? 1.5f : 2.5f);
                blk.transLineIdx = buildLine(seg.id, transStr, true, passingSlot, true);
                if (blk.transLineIdx >= 0) {
                    auto& rl = renderedLines[static_cast<size_t>(blk.transLineIdx)];
                    const float h = rl.rectDip.height();
                    rl.rectDip.top = cy; rl.rectDip.bottom = cy + h;
                    cy += h;
                }
            }
            if (blk.origLineIdx < 0 && blk.transLineIdx < 0) return yTop;
            blk.heightDip = cy - yTop;
            visualBlocks.push_back(blk);
            return cy;
        };

        const size_t startIdx = (segs.size() > 80) ? (segs.size() - 80) : 0;
        float y = 2.0f;
        for (size_t i = startIdx; i < segs.size(); ++i) {
            const bool isTail = (i + 1 == segs.size());
            const bool dimmedCtx = !isTail && !chrome.tallFeedMode;
            const float ny = appendBlock(segs[i], dimmedCtx, y);
            if (ny > y) {
                y = ny + 9.0f;
            }
        }
        totalFeedHeightDip = (y > 2.0f) ? (y - 5.0f) : 0.0f;
        const float bottomScrollY = totalFeedHeightDip - bodyH;
        minScrollY = std::min(0.0f, bottomScrollY);
        maxScrollY = bottomScrollY;
        const float liveMinClamp = std::min(minScrollY, -bodyH);
        if (anchorSegId != 0) {
            for (const auto& blk : visualBlocks) {
                if (blk.segmentId == anchorSegId) {
                    const float lo = pinnedToLive ? liveMinClamp : minScrollY;
                    const float anchored = std::clamp(blk.feedTopDip + anchorRelY, lo, maxScrollY);
                    scrollY = anchored;
                    if (!pinnedToLive) targetScrollY = anchored;
                    break;
                }
            }
        }
        if (!hadBlocksBefore && pinnedToLive) {
            scrollY = targetScrollY = maxScrollY;
        } else if (pinnedToLive) {
            scrollY = std::clamp(scrollY, liveMinClamp, maxScrollY);
            targetScrollY = maxScrollY;
        } else {
            targetScrollY = std::clamp(targetScrollY, minScrollY, maxScrollY);
            scrollY = std::clamp(scrollY, minScrollY, maxScrollY);
        }
    }

    MacDragKind hitTestResizeDip(float xDip, float yDip) const {
        if (locked) return MacDragKind::None;
        const float wDip = static_cast<float>(winWPts);
        const float hDip = static_cast<float>(winHPts);
        const float g = ui::kCaptionResizeGripDip;
        const float c = 13.0f;
        const bool l = (xDip >= 0.0f && xDip < g), r = (xDip <= wDip && xDip > wDip - g);
        const bool t = (yDip >= 0.0f && yDip < g), b = (yDip <= hDip && yDip > hDip - g);
        const bool cl = (xDip >= 0.0f && xDip < c), cr = (xDip <= wDip && xDip > wDip - c);
        const bool ct = (yDip >= 0.0f && yDip < c), cb = (yDip <= hDip && yDip > hDip - c);
        if ((l && ct) || (t && cl)) return MacDragKind::ResizeTL;
        if ((r && ct) || (t && cr)) return MacDragKind::ResizeTR;
        if ((l && cb) || (b && cl)) return MacDragKind::ResizeBL;
        if ((r && cb) || (b && cr)) return MacDragKind::ResizeBR;
        if (l) return MacDragKind::ResizeL;
        if (r) return MacDragKind::ResizeR;
        if (t) return MacDragKind::ResizeT;
        if (b) return MacDragKind::ResizeB;
        return MacDragKind::None;
    }

    void handleControlClick(ui::CaptionControlHit ctrl) {
        auto repaintImmediate = [&]() {
            rebuildLayouts();
            [contentView setNeedsDisplay:YES];
        };
        switch (ctrl) {
            case ui::CaptionControlHit::CloseButton:
                if (cbs.onCloseRequested) cbs.onCloseRequested();
                break;
            case ui::CaptionControlHit::TransparentToggle: {
                toolbarHoldUntilMs = 0;
                transparentMode = !transparentMode;
                if (transparentMode && !locked && mouseInside) glassMix = 1.0f;
                rebuildLayouts();
                ensureAnimTimer();
                [contentView setNeedsDisplay:YES];
                if (cbs.onToggleTransparent) cbs.onToggleTransparent(transparentMode);
                break;
            }
            case ui::CaptionControlHit::LockToggle:
                toolbarHoldUntilMs = 0;
                setLocked(!locked);
                break;
            case ui::CaptionControlHit::LivePauseToggle: {
                const bool nextP = !displayedSnapshot.paused;
                displayedSnapshot.paused = nextP;
                liveSnapshot.paused = nextP;
                repaintImmediate();
                if (cbs.onTogglePause) cbs.onTogglePause(nextP);
                break;
            }
            case ui::CaptionControlHit::SourceSystemToggle:
            case ui::CaptionControlHit::SourceMicToggle: {
                const bool toggleMic = (ctrl == ui::CaptionControlHit::SourceMicToggle);
                const auto nextSrc = ui::toggleCaptionAudioSource(displayedSnapshot.source, toggleMic);
                displayedSnapshot.source = nextSrc;
                liveSnapshot.source = nextSrc;
                repaintImmediate();
                if (cbs.onChangeSource) cbs.onChangeSource(nextSrc);
                break;
            }
            case ui::CaptionControlHit::ModeOrig:
                displayedSnapshot.displayMode = CaptionDisplayMode::OriginalOnly;
                liveSnapshot.displayMode = CaptionDisplayMode::OriginalOnly;
                repaintImmediate();
                if (cbs.onChangeDisplayMode) cbs.onChangeDisplayMode(CaptionDisplayMode::OriginalOnly);
                break;
            case ui::CaptionControlHit::ModeTrans:
                displayedSnapshot.displayMode = CaptionDisplayMode::TranslationOnly;
                liveSnapshot.displayMode = CaptionDisplayMode::TranslationOnly;
                repaintImmediate();
                if (cbs.onChangeDisplayMode) cbs.onChangeDisplayMode(CaptionDisplayMode::TranslationOnly);
                break;
            case ui::CaptionControlHit::ModeBilingual:
                displayedSnapshot.displayMode = CaptionDisplayMode::Bilingual;
                liveSnapshot.displayMode = CaptionDisplayMode::Bilingual;
                repaintImmediate();
                if (cbs.onChangeDisplayMode) cbs.onChangeDisplayMode(CaptionDisplayMode::Bilingual);
                break;
            case ui::CaptionControlHit::JumpLivePill:
                pinnedToLive = true;
                scrollY = targetScrollY = maxScrollY;
                rebuildLayouts();
                [contentView setNeedsDisplay:YES];
                break;
            default:
                break;
        }
    }

    void setLocked(bool newLocked) {
        if (locked == newLocked) return;
        locked = newLocked;
        unlockZoneHovered = false;
        unlockPillHovered = false;
        unlockReveal = 0.0f;
        if (panel) panel.ignoresMouseEvents = locked ? YES : NO;
        [lockHoverTimer invalidate];
        lockHoverTimer = nil;
        if (locked && visible) {
            Impl* raw = this;
            lockHoverTimer = [NSTimer scheduledTimerWithTimeInterval:0.055 repeats:YES block:^(NSTimer*) {
                if (!raw->visible || !raw->locked || !raw->panel) return;
                PointI q = macui::appKitPointToQuartz([NSEvent mouseLocation]);
                float lx = static_cast<float>(q.x - raw->winLeftPts);
                float ly = static_cast<float>(q.y - raw->winTopPts);
                bool overZone = raw->chrome.unlockRevealZoneDip.contains(lx, ly);
                bool overPill = raw->chrome.unlockPillDip.contains(lx, ly);
                bool changed = false;
                if (overPill != raw->unlockPillHovered) {
                    raw->unlockPillHovered = overPill;
                    raw->panel.ignoresMouseEvents = overPill ? NO : YES;
                    raw->hoveredControl = overPill ? ui::CaptionControlHit::LockToggle : ui::CaptionControlHit::None;
                    changed = true;
                }
                if (overZone != raw->unlockZoneHovered) {
                    raw->unlockZoneHovered = overZone;
                    changed = true;
                }
                if (changed) {
                    raw->ensureAnimTimer();
                    [raw->contentView setNeedsDisplay:YES];
                }
            }];
        }
        rebuildLayouts();
        ensureAnimTimer();
        [contentView setNeedsDisplay:YES];
    }

    void ensureMeterTimer() {
        if (meterTimer || !visible) return;
        Impl* raw = this;
        meterTimer = [NSTimer scheduledTimerWithTimeInterval:0.09 repeats:YES block:^(NSTimer*) {
            if (!raw->visible) {
                [raw->meterTimer invalidate];
                raw->meterTimer = nil;
                return;
            }
            const uint64_t nowMs = platform::monotonicMs();
            if (raw->toolbarHoldUntilMs != 0 && nowMs >= raw->toolbarHoldUntilMs) {
                raw->toolbarHoldUntilMs = 0;
                if (!raw->mouseInside) raw->ensureAnimTimer();
            }
            if (raw->animTimer) return;
            float rawMeter = raw->cbs.queryLiveMeter ? raw->cbs.queryLiveMeter() : raw->displayedSnapshot.meterLevel;
            bool needPaint = false;
            if (!raw->displayedSnapshot.paused && raw->displayedSnapshot.active) {
                raw->liveMeterSmoothed += (rawMeter - raw->liveMeterSmoothed) * 0.5f;
                if (raw->displayedSnapshot.hearingSpeech || raw->displayedSnapshot.transcribing ||
                    std::fabs(raw->liveMeterSmoothed - raw->lastRenderedMeter) >= 0.045f) {
                    needPaint = true;
                }
            } else if (raw->liveMeterSmoothed > 0.01f) {
                raw->liveMeterSmoothed = 0.0f;
                needPaint = true;
            }
            if (needPaint) {
                raw->lastRenderedMeter = raw->liveMeterSmoothed;
                [raw->contentView setNeedsDisplay:YES];
            }
        }];
    }

    void ensureAnimTimer() {
        if (animTimer || !visible) return;
        lastAnimTick = std::chrono::steady_clock::now();
        Impl* raw = this;
        animTimer = [NSTimer scheduledTimerWithTimeInterval:(1.0 / 60.0) repeats:YES block:^(NSTimer*) {
            if (!raw->visible) {
                [raw->animTimer invalidate];
                raw->animTimer = nil;
                return;
            }
            const auto now = std::chrono::steady_clock::now();
            float dt = std::chrono::duration<float>(now - raw->lastAnimTick).count();
            raw->lastAnimTick = now;
            dt = std::clamp(dt, 0.001f, 0.05f);

            bool keep = false;
            bool needRebuild = false;
            const bool holdTb = (raw->toolbarHoldUntilMs != 0 && platform::monotonicMs() < raw->toolbarHoldUntilMs);
            const bool keepGlassUnderCard = (!raw->transparentMode && raw->backdropMix < 0.99f && raw->glassMix > 0.01f);
            const bool wantGlass = !raw->locked && ((raw->transparentMode && (raw->mouseInside || holdTb)) || keepGlassUnderCard);
            const float targetTb = raw->locked ? 0.0f : ((!raw->transparentMode || raw->mouseInside || holdTb) ? 1.0f : 0.0f);
            if (std::fabs(targetTb - raw->toolbarReveal) > 0.008f) {
                raw->toolbarReveal += (targetTb - raw->toolbarReveal) * (1.0f - std::exp(-18.0f * dt));
                keep = true;
            } else {
                raw->toolbarReveal = targetTb;
            }
            const float targetGlass = wantGlass ? 1.0f : 0.0f;
            if (!raw->transparentMode && raw->backdropMix >= 0.99f) {
                raw->glassMix = 0.0f;
            } else if (std::fabs(targetGlass - raw->glassMix) > 0.006f) {
                raw->glassMix += (targetGlass - raw->glassMix) * (1.0f - std::exp(-(wantGlass ? 22.0f : 16.0f) * dt));
                keep = true;
            } else {
                raw->glassMix = targetGlass;
            }
            const float targetUnl = (raw->locked && (raw->unlockZoneHovered || raw->unlockPillHovered)) ? 1.0f : 0.0f;
            if (std::fabs(targetUnl - raw->unlockReveal) > 0.008f) {
                raw->unlockReveal += (targetUnl - raw->unlockReveal) * (1.0f - std::exp(-18.0f * dt));
                keep = true;
            } else {
                raw->unlockReveal = targetUnl;
            }

            const float targetBm = raw->transparentMode ? 0.0f : 1.0f;
            if (std::fabs(targetBm - raw->backdropMix) > 0.006f) {
                raw->backdropMix += (targetBm - raw->backdropMix) * (1.0f - std::exp(-12.5f * dt));
                needRebuild = true;
                keep = true;
            } else if (raw->backdropMix != targetBm) {
                raw->backdropMix = targetBm;
                needRebuild = true;
            }

            const bool liveUnpaused = raw->displayedSnapshot.active && !raw->displayedSnapshot.paused;
            if (raw->textAnim.tick(dt, liveUnpaused)) {
                needRebuild = true;
            }
            if (raw->textAnim.hasActiveMotion(liveUnpaused)) {
                keep = true;
            }

            if (needRebuild) {
                raw->rebuildLayouts();
                if (raw->pinnedToLive) raw->targetScrollY = raw->maxScrollY;
            }

            if (std::fabs(raw->targetScrollY - raw->scrollY) > 0.35f) {
                raw->scrollY += (raw->targetScrollY - raw->scrollY) * (1.0f - std::exp(-13.5f * dt));
                keep = true;
            } else {
                raw->scrollY = raw->targetScrollY;
            }
            float rawMeter = raw->cbs.queryLiveMeter ? raw->cbs.queryLiveMeter() : raw->displayedSnapshot.meterLevel;
            if (!raw->displayedSnapshot.paused && raw->displayedSnapshot.active) {
                raw->liveMeterSmoothed += (rawMeter - raw->liveMeterSmoothed) * 0.25f;
            } else {
                raw->liveMeterSmoothed = 0.0f;
            }
            raw->lastRenderedMeter = raw->liveMeterSmoothed;
            const float glassHover = raw->locked ? 0.0f : std::clamp(raw->glassMix, 0.0f, 1.0f);
            if (raw->glassView) raw->glassView.alphaValue = std::max(raw->backdropMix, 0.72f * glassHover);
            if (raw->panel) raw->panel.hasShadow = (raw->backdropMix > 0.15f || glassHover > 0.15f) ? YES : NO;
            [raw->contentView setNeedsDisplay:YES];
            if (!keep) {
                [raw->animTimer invalidate];
                raw->animTimer = nil;
            }
        }];
    }
};

} // namespace hoverdict

@implementation HoverDictCaptionContentView

- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)event { (void)event; return YES; }

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (!_owner) return;
    if (_owner->trackingArea) [self removeTrackingArea:_owner->trackingArea];
    _owner->trackingArea = [[NSTrackingArea alloc]
        initWithRect:self.bounds
             options:(NSTrackingMouseEnteredAndExited | NSTrackingMouseMoved | NSTrackingActiveAlways | NSTrackingInVisibleRect)
               owner:self
            userInfo:nil];
    [self addTrackingArea:_owner->trackingArea];
}

- (void)mouseEntered:(NSEvent*)event {
    (void)event;
    if (!_owner) return;
    _owner->mouseInside = true;
    _owner->ensureAnimTimer();
}

- (void)mouseExited:(NSEvent*)event {
    (void)event;
    if (!_owner) return;
    _owner->mouseInside = false;
    _owner->toolbarHoldUntilMs = 0;
    _owner->hoveredControl = hoverdict::ui::CaptionControlHit::None;
    _owner->hoverResize = hoverdict::MacDragKind::None;
    _owner->ensureAnimTimer();
}

- (void)mouseMoved:(NSEvent*)event {
    if (!_owner) return;
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    bool tbVis = _owner->locked || !_owner->transparentMode || _owner->mouseInside || _owner->toolbarReveal > 0.25f;
    auto ctrl = hoverdict::ui::hitTestCaptionControls(_owner->chrome, static_cast<float>(pt.x), static_cast<float>(pt.y), _owner->locked, tbVis);
    auto rsz = (ctrl == hoverdict::ui::CaptionControlHit::None) ? _owner->hitTestResizeDip(static_cast<float>(pt.x), static_cast<float>(pt.y)) : hoverdict::MacDragKind::None;
    if (ctrl != _owner->hoveredControl || rsz != _owner->hoverResize) {
        _owner->hoveredControl = ctrl;
        _owner->hoverResize = rsz;
        [self setNeedsDisplay:YES];
    }
}

- (void)mouseDown:(NSEvent*)event {
    if (!_owner) return;
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    bool tbVis = _owner->locked || !_owner->transparentMode || _owner->mouseInside || _owner->toolbarReveal > 0.25f;
    auto ctrl = hoverdict::ui::hitTestCaptionControls(_owner->chrome, static_cast<float>(pt.x), static_cast<float>(pt.y), _owner->locked, tbVis);
    if (ctrl != hoverdict::ui::CaptionControlHit::None) {
        _owner->pressedControl = ctrl;
        return;
    }
    if (!_owner->locked) {
        auto rsz = _owner->hitTestResizeDip(static_cast<float>(pt.x), static_cast<float>(pt.y));
        _owner->activeDrag = (rsz != hoverdict::MacDragKind::None) ? rsz : hoverdict::MacDragKind::MoveWindow;
        _owner->dragStartQuartz = hoverdict::macui::appKitPointToQuartz([NSEvent mouseLocation]);
        _owner->dragStartRect = { _owner->winLeftPts, _owner->winTopPts,
                                  _owner->winLeftPts + _owner->winWPts, _owner->winTopPts + _owner->winHPts };
        _owner->dragMoved = false;
    }
}

- (void)mouseDragged:(NSEvent*)event {
    (void)event;
    if (!_owner || _owner->activeDrag == hoverdict::MacDragKind::None) return;
    hoverdict::PointI cur = hoverdict::macui::appKitPointToQuartz([NSEvent mouseLocation]);
    const int dx = cur.x - _owner->dragStartQuartz.x;
    const int dy = cur.y - _owner->dragStartQuartz.y;
    if (std::abs(dx) >= 2 || std::abs(dy) >= 2) _owner->dragMoved = true;

    const int minW = static_cast<int>(hoverdict::ui::kCaptionMinWidthDip);
    const int maxW = static_cast<int>(hoverdict::ui::kCaptionMaxWidthDip);
    const int minH = static_cast<int>(hoverdict::ui::kCaptionMinHeightDip);
    const int maxH = static_cast<int>(hoverdict::ui::kCaptionMaxHeightDip);
    hoverdict::RectI r = _owner->dragStartRect;
    using hoverdict::MacDragKind;
    if (_owner->activeDrag == MacDragKind::MoveWindow) {
        r.left += dx; r.right += dx; r.top += dy; r.bottom += dy;
    } else {
        if (_owner->activeDrag == MacDragKind::ResizeL || _owner->activeDrag == MacDragKind::ResizeTL || _owner->activeDrag == MacDragKind::ResizeBL)
            r.left = std::clamp(r.left + dx, r.right - maxW, r.right - minW);
        if (_owner->activeDrag == MacDragKind::ResizeR || _owner->activeDrag == MacDragKind::ResizeTR || _owner->activeDrag == MacDragKind::ResizeBR)
            r.right = std::clamp(r.right + dx, r.left + minW, r.left + maxW);
        if (_owner->activeDrag == MacDragKind::ResizeT || _owner->activeDrag == MacDragKind::ResizeTL || _owner->activeDrag == MacDragKind::ResizeTR)
            r.top = std::clamp(r.top + dy, r.bottom - maxH, r.bottom - minH);
        if (_owner->activeDrag == MacDragKind::ResizeB || _owner->activeDrag == MacDragKind::ResizeBL || _owner->activeDrag == MacDragKind::ResizeBR)
            r.bottom = std::clamp(r.bottom + dy, r.top + minH, r.top + maxH);
    }
    const bool szChanged = (r.width() != _owner->winWPts || r.height() != _owner->winHPts);
    const bool posChanged = (r.left != _owner->winLeftPts || r.top != _owner->winTopPts);
    if (szChanged || posChanged) {
        _owner->winLeftPts = r.left; _owner->winTopPts = r.top;
        _owner->winWPts = r.width(); _owner->winHPts = r.height();
        _owner->applyPanelQuartzRect(szChanged);
        if (szChanged) {
            _owner->rebuildLayouts();
            [self setNeedsDisplay:YES];
        }
    }
}

- (void)mouseUp:(NSEvent*)event {
    if (!_owner) return;
    if (_owner->pressedControl != hoverdict::ui::CaptionControlHit::None) {
        auto fire = _owner->pressedControl;
        _owner->pressedControl = hoverdict::ui::CaptionControlHit::None;
        NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
        bool tbVis = _owner->locked || !_owner->transparentMode || _owner->mouseInside || _owner->toolbarReveal > 0.25f;
        auto cur = hoverdict::ui::hitTestCaptionControls(_owner->chrome, static_cast<float>(pt.x), static_cast<float>(pt.y), _owner->locked, tbVis);
        if (cur == fire) _owner->handleControlClick(fire);
        return;
    }
    if (_owner->activeDrag != hoverdict::MacDragKind::None) {
        const bool moved = _owner->dragMoved;
        _owner->activeDrag = hoverdict::MacDragKind::None;
        _owner->dragMoved = false;
        if (moved && _owner->cbs.onGeometryChanged) {
            _owner->cbs.onGeometryChanged(_owner->winLeftPts, _owner->winTopPts, _owner->winWPts, _owner->winHPts);
        }
    }
}

- (void)scrollWheel:(NSEvent*)event {
    if (!_owner || _owner->locked) return;
    if (event.modifierFlags & NSEventModifierFlagControl) {
        int step = (event.scrollingDeltaY > 0) ? 1 : ((event.scrollingDeltaY < 0) ? -1 : 0);
        if (step != 0) {
            int nextPt = hoverdict::ui::clampCaptionFontSizePt(_owner->fontSizePt + step);
            if (nextPt != _owner->fontSizePt) {
                _owner->fontSizePt = nextPt;
                _owner->rebuildLayouts();
                [self setNeedsDisplay:YES];
                if (_owner->cbs.onChangeFontSize) _owner->cbs.onChangeFontSize(nextPt);
            }
        }
        return;
    }
    const float scrollRange = std::max(0.0f, _owner->maxScrollY - _owner->minScrollY);
    if (scrollRange <= 1.0f) return;
    const float dy = static_cast<float>(event.hasPreciseScrollingDeltas ? event.scrollingDeltaY : event.scrollingDeltaY * 14.0);
    _owner->targetScrollY = std::clamp(_owner->targetScrollY - dy, _owner->minScrollY, _owner->maxScrollY);
    _owner->pinnedToLive = (_owner->targetScrollY >= _owner->maxScrollY - 8.0f);
    if (_owner->pinnedToLive) _owner->targetScrollY = _owner->maxScrollY;
    _owner->rebuildLayouts();
    _owner->ensureAnimTimer();
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    if (!_owner) return;
    CGContextRef ctx = [[NSGraphicsContext currentContext] CGContext];
    if (!ctx) return;

    const float bm = std::clamp(_owner->backdropMix, 0.0f, 1.0f);
    const float transMix = std::clamp(1.0f - bm, 0.0f, 1.0f);
    const auto pal = hoverdict::ui::getThemePalette((_owner->transparentMode && transMix > 0.2f) ? true : _owner->dark);

    const float paneGlass = _owner->locked ? 0.0f : std::clamp(_owner->glassMix, 0.0f, 1.0f);
    if (paneGlass > 0.01f) {
        // Draw frosted glass underneath dissolving card so Card -> Glass never dips transparent!
        hoverdict::macui::fillRoundedRect(ctx, self.bounds, 13.0,
            hoverdict::ui::RgbaColor{ 0.82f, 0.90f, 1.0f, 0.18f }, paneGlass);
        CGRect topCrown = CGRectMake(1.0, 1.0, self.bounds.size.width - 2.0, std::min<CGFloat>(self.bounds.size.height - 2.0, 34.0));
        hoverdict::macui::fillRoundedRect(ctx, topCrown, 11.5,
            hoverdict::ui::RgbaColor{ 1.0f, 1.0f, 1.0f, 0.16f }, paneGlass);
    }
    if (bm > 0.01f) {
        hoverdict::macui::fillRoundedRect(ctx, self.bounds, 13.0,
            _owner->dark ? hoverdict::ui::RgbaColor{ 0.06f, 0.07f, 0.10f, 0.88f }
                         : hoverdict::ui::RgbaColor{ 0.96f, 0.97f, 0.99f, 0.94f },
            bm);
        hoverdict::macui::strokeRoundedRect(ctx, CGRectInset(self.bounds, 0.5, 0.5), 12.5, 1.0, pal.surfaceBorder, bm);
    }

    auto toCg = [](const hoverdict::RectF& r) { return CGRectMake(r.left, r.top, r.width(), r.height()); };
    NSFont* tbFont = hoverdict::macui::uiFont(11.5, NSFontWeightMedium);
    auto drawCenteredText = [&](const hoverdict::RectF& r, const std::string& s, NSColor* col) {
        if (s.empty()) return;
        NSString* ns = hoverdict::macui::nsFromUtf8(s);
        NSDictionary* attrs = @{ NSFontAttributeName : tbFont, NSForegroundColorAttributeName : col };
        NSSize sz = [ns sizeWithAttributes:attrs];
        [ns drawAtPoint:NSMakePoint(r.left + (r.width() - sz.width) * 0.5, r.top + (r.height() - sz.height) * 0.5)
         withAttributes:attrs];
    };

    const hoverdict::ui::RgbaColor liveCol = _owner->displayedSnapshot.paused
        ? pal.warning
        : hoverdict::ui::RgbaColor{ 0.95f, 0.30f, 0.32f, 1.0f };

    if (_owner->locked) {
        if (_owner->unlockReveal > 0.01f) {
            const float ua = std::clamp(_owner->unlockReveal, 0.0f, 1.0f);
            const bool darkPill = _owner->transparentMode || _owner->dark;
            const hoverdict::ui::RgbaColor bgCol = darkPill
                ? hoverdict::ui::RgbaColor{ 0.07f, 0.09f, 0.13f, _owner->unlockPillHovered ? 0.96f : 0.90f }
                : (_owner->unlockPillHovered ? pal.controlHover : pal.controlBg);
            const hoverdict::ui::RgbaColor bdCol = darkPill
                ? (_owner->unlockPillHovered ? hoverdict::ui::RgbaColor{ 0.38f, 0.68f, 1.0f, 0.96f }
                                             : hoverdict::ui::RgbaColor{ 1.0f, 1.0f, 1.0f, 0.32f })
                : (_owner->unlockPillHovered ? pal.accentBorder : pal.surfaceBorder);
            const hoverdict::ui::RgbaColor fgCol = darkPill
                ? hoverdict::ui::RgbaColor{ 1.0f, 1.0f, 1.0f, 1.0f }
                : pal.textPrimary;
            hoverdict::macui::fillRoundedRect(ctx, toCg(_owner->chrome.unlockPillDip), 6.0, bgCol, ua);
            hoverdict::macui::strokeRoundedRect(ctx, toCg(_owner->chrome.unlockPillDip), 6.0, 1.0, bdCol, ua);
            drawCenteredText(_owner->chrome.unlockPillDip, _owner->labels.unlockTip, hoverdict::macui::toNsColor(fgCol, ua));
        }
    } else if (_owner->toolbarReveal > 0.02f) {
        const float ta = _owner->toolbarReveal;
        const float glassHover = paneGlass * transMix;
        if (glassHover > 0.02f) {
            hoverdict::macui::strokeRoundedRect(ctx, CGRectInset(self.bounds, 0.5, 0.5), 12.5, 1.4,
                hoverdict::ui::RgbaColor{ 0.05f, 0.09f, 0.16f, 0.28f }, glassHover);
            hoverdict::macui::strokeRoundedRect(ctx, CGRectInset(self.bounds, 1.2, 1.2), 11.8, 1.2,
                hoverdict::ui::RgbaColor{ 1.0f, 1.0f, 1.0f, 0.72f }, glassHover);
            hoverdict::macui::strokeRoundedRect(ctx, CGRectInset(self.bounds, 2.2, 2.2), 10.8, 0.8,
                hoverdict::ui::RgbaColor{ 0.85f, 0.94f, 1.0f, 0.34f }, glassHover);
            auto drawGlassCap = [&](CGFloat x0, CGFloat x1) {
                CGRect r = CGRectMake(x0, 3.0, std::max<CGFloat>(16.0, x1 - x0), 28.0);
                hoverdict::macui::fillRoundedRect(ctx, r, 9.5,
                    hoverdict::ui::RgbaColor{ 0.08f, 0.13f, 0.21f, 0.44f }, glassHover);
                hoverdict::macui::fillRoundedRect(ctx, CGRectMake(x0 + 1.0, 3.6, std::max<CGFloat>(14.0, x1 - x0 - 2.0), 12.5), 8.5,
                    hoverdict::ui::RgbaColor{ 1.0f, 1.0f, 1.0f, 0.18f }, glassHover);
                hoverdict::macui::strokeRoundedRect(ctx, r, 9.5, 0.95,
                    hoverdict::ui::RgbaColor{ 1.0f, 1.0f, 1.0f, 0.48f }, glassHover);
            };
            drawGlassCap(std::max<CGFloat>(4.0, _owner->chrome.lockBtnDip.left - 4.5), _owner->chrome.meterSlotDip.right + 4.5);
            drawGlassCap(_owner->chrome.sourceSystemDip.left - 4.5,
                         std::min<CGFloat>(self.bounds.size.width - 4.0, _owner->chrome.closeBtnDip.right + 4.5));
        }
        auto drawBtn = [&](const hoverdict::RectF& r, hoverdict::ui::CaptionControlHit id, const std::string& lbl, bool active = false, bool warn = false) {
            bool hov = (_owner->hoveredControl == id);
            auto bg = warn ? pal.warning : (active ? pal.segActiveBg : (hov ? pal.controlHover : pal.controlBg));
            float bgAlpha = warn ? (0.24f * ta) : ta;
            auto bd = warn ? pal.warning : (active ? pal.segActiveBorder : pal.surfaceBorder);
            hoverdict::macui::fillRoundedRect(ctx, toCg(r), 6.0, bg, bgAlpha);
            hoverdict::macui::strokeRoundedRect(ctx, toCg(r), 6.0, 0.85, bd, ta);
            if (!lbl.empty()) {
                auto fg = warn ? pal.warning : ((active || hov) ? pal.textPrimary : pal.textSecondary);
                drawCenteredText(r, lbl, hoverdict::macui::toNsColor(fg, ta));
            }
        };
        drawBtn(_owner->chrome.pauseBtnDip, hoverdict::ui::CaptionControlHit::LivePauseToggle,
                _owner->displayedSnapshot.paused ? "\xE2\x96\xB6" : "\xE2\x9D\x9A\xE2\x9D\x9A",
                false, _owner->displayedSnapshot.paused);
        const bool sysOn = (_owner->displayedSnapshot.source == hoverdict::AudioCaptureSource::System ||
                            _owner->displayedSnapshot.source == hoverdict::AudioCaptureSource::Both);
        const bool micOn = (_owner->displayedSnapshot.source == hoverdict::AudioCaptureSource::Microphone ||
                            _owner->displayedSnapshot.source == hoverdict::AudioCaptureSource::Both);
        drawBtn(_owner->chrome.sourceSystemDip, hoverdict::ui::CaptionControlHit::SourceSystemToggle,
                _owner->chrome.compactSourceIcons ? "S" : _owner->labels.sourceSystem, sysOn);
        drawBtn(_owner->chrome.sourceMicDip, hoverdict::ui::CaptionControlHit::SourceMicToggle,
                _owner->chrome.compactSourceIcons ? "M" : _owner->labels.sourceMic, micOn);

        hoverdict::macui::fillRoundedRect(ctx, toCg(_owner->chrome.modeTrackDip), 6.0, pal.controlBg, ta);
        auto drawMode = [&](const hoverdict::RectF& r, hoverdict::CaptionDisplayMode m, hoverdict::ui::CaptionControlHit id, const std::string& lbl) {
            bool act = (_owner->displayedSnapshot.displayMode == m);
            if (act || _owner->hoveredControl == id) {
                hoverdict::macui::fillRoundedRect(ctx, toCg(r), 4.6, act ? pal.segActiveBg : pal.controlHover, ta);
            }
            drawCenteredText(r, lbl, hoverdict::macui::toNsColor(act ? pal.textPrimary : pal.textSecondary, ta));
        };
        drawMode(_owner->chrome.modeOrigDip, hoverdict::CaptionDisplayMode::OriginalOnly, hoverdict::ui::CaptionControlHit::ModeOrig, _owner->labels.modeOrig);
        drawMode(_owner->chrome.modeTransDip, hoverdict::CaptionDisplayMode::TranslationOnly, hoverdict::ui::CaptionControlHit::ModeTrans, _owner->labels.modeTrans);
        drawMode(_owner->chrome.modeBilingualDip, hoverdict::CaptionDisplayMode::Bilingual, hoverdict::ui::CaptionControlHit::ModeBilingual, _owner->labels.modeBilingual);

        drawBtn(_owner->chrome.transparentBtnDip, hoverdict::ui::CaptionControlHit::TransparentToggle,
                _owner->transparentMode ? "\xE2\x8C\x9C\xE2\x8C\x9D" : "\xE2\x96\xA2", _owner->transparentMode);
        drawBtn(_owner->chrome.lockBtnDip, hoverdict::ui::CaptionControlHit::LockToggle, "L");
        drawBtn(_owner->chrome.closeBtnDip, hoverdict::ui::CaptionControlHit::CloseButton, "\xC3\x97");
    } else if (bm > 0.05f || _owner->displayedSnapshot.paused) {
        hoverdict::macui::fillRoundedRect(ctx, CGRectMake(15.0, 12.5, 6.2, 6.2), 3.1, liveCol,
            0.85f * (_owner->displayedSnapshot.paused ? 1.0f : bm));
    }

    const auto& vp = _owner->chrome.bodyViewportDip;
    CGContextSaveGState(ctx);
    CGContextClipToRect(ctx, toCg(vp));

    if (_owner->visualBlocks.empty()) {
        if (!_owner->displayedSnapshot.statusText.empty()) {
            NSString* ns = hoverdict::macui::nsFromUtf8(_owner->displayedSnapshot.statusText);
            NSDictionary* attrs = @{
                NSFontAttributeName : hoverdict::macui::uiFont(13.5, NSFontWeightRegular),
                NSForegroundColorAttributeName : hoverdict::macui::toNsColor(
                    _owner->displayedSnapshot.isErrorStatus ? pal.warning : pal.textSecondary, 0.82f)
            };
            NSSize sz = [ns sizeWithAttributes:attrs];
            [ns drawAtPoint:NSMakePoint(vp.left, std::max<CGFloat>(vp.top, vp.bottom - sz.height - 4.0)) withAttributes:attrs];
        }
    } else {
        const float baseY = vp.top - _owner->scrollY;
        float runY = 2.0f;
        for (auto& blk : _owner->visualBlocks) {
            float cy = baseY + runY;
            if (blk.origLineIdx >= 0) {
                auto& rl = _owner->renderedLines[static_cast<size_t>(blk.origLineIdx)];
                float h = rl.rectDip.height();
                rl.rectDip.top = cy; rl.rectDip.bottom = cy + h;
                cy += h;
            }
            if (blk.transLineIdx >= 0) {
                if (blk.origLineIdx >= 0) cy += 2.0f;
                auto& rl = _owner->renderedLines[static_cast<size_t>(blk.transLineIdx)];
                float h = rl.rectDip.height();
                rl.rectDip.top = cy; rl.rectDip.bottom = cy + h;
                cy += h;
            }
            blk.topDip = baseY + runY;
            runY += blk.heightDip + 9.0f;
        }

        const auto& srcCur = _owner->textAnim.sourceCursor();
        const auto& trCur = _owner->textAnim.translationCursor();
        const float srcBreath = 0.58f + 0.42f * (0.5f + 0.5f * std::sin(srcCur.pulse * 6.2831853f));
        const float trBreath = 0.58f + 0.42f * (0.5f + 0.5f * std::sin(trCur.pulse * 6.2831853f));
        const hoverdict::ui::RgbaColor srcCol = srcCur.correcting
            ? hoverdict::ui::RgbaColor{ 1.0f, 0.76f, 0.24f, 1.0f }
            : ((_owner->dark || transMix > 0.25f)
                   ? hoverdict::ui::RgbaColor{ 0.22f, 0.74f, 0.97f, 1.0f }
                   : hoverdict::ui::RgbaColor{ 0.01f, 0.52f, 0.78f, 1.0f });
        const hoverdict::ui::RgbaColor trCol = trCur.correcting
            ? hoverdict::ui::RgbaColor{ 1.0f, 0.58f, 0.24f, 1.0f }
            : ((_owner->dark || transMix > 0.25f)
                   ? hoverdict::ui::RgbaColor{ 0.20f, 0.83f, 0.60f, 1.0f }
                   : hoverdict::ui::RgbaColor{ 0.02f, 0.59f, 0.41f, 1.0f });

        for (const auto& blk : _owner->visualBlocks) {
            auto drawMacLine = [&](int lineIdx, float caretAlpha, const hoverdict::ui::RgbaColor& caretCol) {
                if (lineIdx < 0) return;
                const auto& rl = _owner->renderedLines[static_cast<size_t>(lineIdx)];
                if (!rl.layoutManager || !rl.container) return;
                float lx = rl.rectDip.left;
                float ly = rl.rectDip.top;
                const float lh = rl.rectDip.height();
                NSRange gr = [rl.layoutManager glyphRangeForTextContainer:rl.container];
                NSRect used = [rl.layoutManager usedRectForTextContainer:rl.container];
                if (!rl.isTranslation) {
                    if (const auto* tr = _owner->textAnim.findTransferForTarget(rl.segmentId)) {
                        if (tr->originCaptured) {
                            const float u = std::clamp(tr->progress, 0.0f, 1.0f);
                            const float ease = 1.0f - (1.0f - u) * (1.0f - u) * (1.0f - u);
                            const float safeFromX = std::min(tr->fromX, std::max(lx, vp.right - static_cast<float>(used.size.width) - 8.0f));
                            lx = safeFromX + (lx - safeFromX) * ease;
                            ly = tr->fromViewportY + (ly - tr->fromViewportY) * ease;
                        }
                    }
                }
                if (ly + lh <= vp.top + 1.5f || ly >= vp.bottom - 1.0f) continue;

                if (transMix > 0.02f && _owner->transStyle.lineStripAlpha > 0.01f) {
                    const CGFloat rightPad = (caretAlpha > 0.02f) ? 14.0 : 7.0;
                    CGRect sr = CGRectMake(lx - 7.0, ly - 1.5,
                                           std::min<CGFloat>(vp.width() + 12.0, used.size.width + 7.0 + rightPad),
                                           lh + 3.0);
                    hoverdict::macui::fillRoundedRect(ctx, sr, 5.0,
                        hoverdict::ui::RgbaColor{ 0.02f, 0.03f, 0.05f, _owner->transStyle.lineStripAlpha * transMix }, 1.0f);
                }
                [rl.layoutManager drawGlyphsForGlyphRange:gr atPoint:NSMakePoint(lx, ly)];

                if (caretAlpha > 0.02f && gr.length > 0) {
                    NSRect lastR = [rl.layoutManager boundingRectForGlyphRange:NSMakeRange(gr.location + gr.length - 1, 1)
                                                               inTextContainer:rl.container];
                    const float ca = std::clamp(caretAlpha, 0.0f, 1.0f);
                    const float cx = std::min(lx + static_cast<float>(NSMaxX(lastR)) + 2.2f, vp.right - 3.6f);
                    const float ch = std::max(13.0f, static_cast<float>(lastR.size.height) * 0.76f);
                    const float cyTop = ly + static_cast<float>(lastR.origin.y) +
                                        std::max(1.0f, (static_cast<float>(lastR.size.height) - ch) * 0.5f);
                    if (transMix > 0.05f) {
                        hoverdict::macui::fillRoundedRect(ctx, CGRectMake(cx - 1.1, cyTop - 1.0, 4.6, ch + 2.0), 2.1,
                            hoverdict::ui::RgbaColor{ 0.0f, 0.0f, 0.0f, 0.80f * transMix }, ca);
                    }
                    hoverdict::macui::fillRoundedRect(ctx, CGRectMake(cx, cyTop, 2.4, ch), 1.2, caretCol, 0.96f * ca);
                }
            };

            const float origA = (blk.origLineIdx >= 0 && blk.segmentId == srcCur.segId)
                ? (srcCur.alpha * (srcCur.activelyStreaming ? 1.0f : srcBreath))
                : 0.0f;
            float transA = (blk.transLineIdx >= 0 && blk.segmentId == trCur.segId)
                ? (trCur.alpha * (trCur.activelyStreaming ? 1.0f : trBreath))
                : 0.0f;
            hoverdict::ui::RgbaColor effTrCol = trCol;
            if (transA <= 0.02f && blk.origLineIdx < 0 && blk.transLineIdx >= 0 &&
                blk.segmentId == srcCur.segId && srcCur.alpha > 0.02f) {
                transA = srcCur.alpha * (srcCur.activelyStreaming ? 1.0f : srcBreath);
                effTrCol = srcCol;
            }
            drawMacLine(blk.origLineIdx, origA, srcCol);
            drawMacLine(blk.transLineIdx, transA, effTrCol);
        }
    }
    CGContextRestoreGState(ctx);

    if (!_owner->chrome.jumpLivePillDip.empty() && !_owner->locked) {
        hoverdict::macui::fillRoundedRect(ctx, toCg(_owner->chrome.jumpLivePillDip), 11.0, pal.accent, 0.96f);
        drawCenteredText(_owner->chrome.jumpLivePillDip, _owner->labels.jumpLive, [NSColor whiteColor]);
    }
}

@end

namespace hoverdict {

MacCaptionPanel::MacCaptionPanel() : impl_(std::make_unique<Impl>()) {}

MacCaptionPanel::~MacCaptionPanel() {
    hide();
    if (impl_->panel) {
        [impl_->panel close];
        impl_->panel = nil;
    }
}

void MacCaptionPanel::setCallbacks(Callbacks cbs) {
    impl_->cbs = std::move(cbs);
}

void MacCaptionPanel::show(const AppConfig& cfg, const CaptionViewSnapshot& initialSnap) {
    @autoreleasepool {
        impl_->ensurePanelCreated();
        impl_->theme = cfg.theme;
        impl_->dark = ui::resolveDarkTheme(cfg.theme);
        impl_->uiLang = resolveUiLanguage(cfg.uiLanguage);
        impl_->fontSizePt = ui::clampCaptionFontSizePt(cfg.captionFontSize);
        impl_->transparentMode = cfg.captionTransparent;
        impl_->transStyle = ui::resolveCaptionTransStyle(cfg.captionTransFontColor, cfg.captionTransBgStyle);
        macui::applyWindowAppearanceForTheme(impl_->panel, cfg.theme);

        RectI workR{}, monR{};
        impl_->queryScreenBoundsAtCursor(workR, monR);
        RectI placed = ui::computeCaptionWindowPlacement(
            cfg.captionPosX, cfg.captionPosY, cfg.captionWidth, cfg.captionHeight,
            1.0f, workR, monR);
        impl_->winLeftPts = placed.left;
        impl_->winTopPts  = placed.top;
        impl_->winWPts    = placed.width();
        impl_->winHPts    = placed.height();

        impl_->liveSnapshot = initialSnap;
        impl_->displayedSnapshot = initialSnap;
        impl_->textAnim.syncFromSegments(initialSnap.segments, /*snapImmediate=*/true);
        impl_->hoverFrozen = false;
        impl_->hasPendingFrozenSnapshot = false;
        impl_->pinnedToLive = true;
        impl_->scrollY = impl_->targetScrollY = impl_->minScrollY = impl_->maxScrollY = 0.0f;
        impl_->unlockZoneHovered = impl_->unlockPillHovered = false;
        impl_->unlockReveal = 0.0f;
        impl_->toolbarHoldUntilMs = impl_->locked ? 0 : (platform::monotonicMs() + 2200ULL);
        impl_->toolbarReveal = impl_->locked ? 0.0f : 1.0f;
        impl_->backdropMix = impl_->transparentMode ? 0.0f : 1.0f;
        impl_->glassMix = (impl_->transparentMode && !impl_->locked) ? 1.0f : 0.0f;
        if (impl_->glassView) impl_->glassView.alphaValue = std::max(impl_->backdropMix, 0.72f * impl_->glassMix);
        if (impl_->panel) impl_->panel.hasShadow = (impl_->backdropMix > 0.15f || impl_->glassMix > 0.15f) ? YES : NO;

        impl_->applyPanelQuartzRect();
        impl_->rebuildLayouts();
        impl_->visible = true;
        [impl_->panel orderFrontRegardless];
        [impl_->contentView setNeedsDisplay:YES];
        impl_->ensureMeterTimer();
        impl_->ensureAnimTimer();
    }
}

void MacCaptionPanel::hide() {
    @autoreleasepool {
        impl_->visible = false;
        impl_->hoverFrozen = false;
        impl_->hasPendingFrozenSnapshot = false;
        [impl_->animTimer invalidate];
        impl_->animTimer = nil;
        [impl_->meterTimer invalidate];
        impl_->meterTimer = nil;
        [impl_->lockHoverTimer invalidate];
        impl_->lockHoverTimer = nil;
        if (impl_->panel) [impl_->panel orderOut:nil];
    }
}

void MacCaptionPanel::applyConfig(const AppConfig& cfg) {
    @autoreleasepool {
        impl_->theme = cfg.theme;
        impl_->dark = ui::resolveDarkTheme(cfg.theme);
        impl_->uiLang = resolveUiLanguage(cfg.uiLanguage);
        impl_->fontSizePt = ui::clampCaptionFontSizePt(cfg.captionFontSize);
        impl_->transparentMode = cfg.captionTransparent;
        impl_->transStyle = ui::resolveCaptionTransStyle(cfg.captionTransFontColor, cfg.captionTransBgStyle);
        if (impl_->panel) macui::applyWindowAppearanceForTheme(impl_->panel, cfg.theme);
        if (impl_->visible) {
            impl_->rebuildLayouts();
            impl_->ensureAnimTimer();
            [impl_->contentView setNeedsDisplay:YES];
        }
    }
}

void MacCaptionPanel::applySnapshot(const CaptionViewSnapshot& snap) {
    @autoreleasepool {
        impl_->liveSnapshot = snap;
        if (impl_->hoverFrozen) {
            impl_->hasPendingFrozenSnapshot = true;
            return;
        }
        impl_->displayedSnapshot = snap;
        impl_->textAnim.syncFromSegments(snap.segments, /*snapImmediate=*/false);
        for (auto& tr : impl_->textAnim.activeTransfers()) {
            if (tr.originCaptured) continue;
            for (const auto& rl : impl_->renderedLines) {
                if (rl.segmentId != tr.fromSegId || rl.isTranslation || !rl.layoutManager || !rl.container || rl.u16.empty()) continue;
                NSUInteger splitIdx = 0;
                for (size_t k = 0; k < rl.u16.size() && k < rl.u16ToU8.size(); ++k) {
                    splitIdx = static_cast<NSUInteger>(k);
                    if (rl.u16ToU8[k] >= tr.fromSplitUtf8Byte) break;
                }
                if (splitIdx < rl.u16.size()) {
                    NSRange g = [rl.layoutManager glyphRangeForCharacterRange:NSMakeRange(splitIdx, 1) actualCharacterRange:nullptr];
                    NSRect r = [rl.layoutManager boundingRectForGlyphRange:g inTextContainer:rl.container];
                    tr.fromX = rl.rectDip.left + static_cast<float>(r.origin.x);
                    tr.fromViewportY = rl.rectDip.top + static_cast<float>(r.origin.y);
                    tr.originCaptured = true;
                }
                break;
            }
        }
        if (impl_->visible) {
            impl_->rebuildLayouts();
            [impl_->contentView setNeedsDisplay:YES];
            impl_->ensureAnimTimer();
        }
    }
}

void MacCaptionPanel::setHoverLookupFreeze(bool frozen) {
    impl_->hoverFrozen = frozen;
    if (!frozen && impl_->hasPendingFrozenSnapshot) {
        impl_->hasPendingFrozenSnapshot = false;
        applySnapshot(impl_->liveSnapshot);
    }
}

void MacCaptionPanel::setClickThroughLocked(bool locked) {
    @autoreleasepool {
        impl_->setLocked(locked);
    }
}

bool MacCaptionPanel::isClickThroughLocked() const { return impl_->locked; }
bool MacCaptionPanel::isVisible() const { return impl_->visible; }

bool MacCaptionPanel::tryResolveWordAtScreenPoint(int screenX,
                                                  int screenY,
                                                  const DictContainsFn& dictContains,
                                                  OcrHit& outHit) const {
    outHit = OcrHit{};
    if (!impl_->visible || impl_->renderedLines.empty()) return false;
    if (screenX < impl_->winLeftPts || screenX >= impl_->winLeftPts + impl_->winWPts ||
        screenY < impl_->winTopPts  || screenY >= impl_->winTopPts + impl_->winHPts) {
        return false;
    }

    const float xDip = static_cast<float>(screenX - impl_->winLeftPts);
    const float yDip = static_cast<float>(screenY - impl_->winTopPts);
    if (!impl_->chrome.bodyViewportDip.contains(xDip, yDip)) return false;

    @autoreleasepool {
        for (const auto& line : impl_->renderedLines) {
            if (!line.layoutManager || !line.container || line.u16.empty()) continue;
            if (xDip < line.rectDip.left - 3.0f || xDip > line.rectDip.right + 3.0f ||
                yDip < line.rectDip.top  - 2.5f || yDip > line.rectDip.bottom + 2.5f) {
                continue;
            }

            NSPoint localPt = NSMakePoint(xDip - line.rectDip.left, yDip - line.rectDip.top);
            CGFloat frac = 0.0;
            NSUInteger charIdx = [line.layoutManager characterIndexForPoint:localPt
                                                            inTextContainer:line.container
                                   fractionOfDistanceBetweenInsertionPoints:&frac];
            if (charIdx >= line.u16.size()) continue;

            NSRange glyphAtChar = [line.layoutManager glyphRangeForCharacterRange:NSMakeRange(charIdx, 1)
                                                             actualCharacterRange:nullptr];
            NSRect charRect = [line.layoutManager boundingRectForGlyphRange:glyphAtChar
                                                            inTextContainer:line.container];
            if (!NSPointInRect(localPt, NSInsetRect(charRect, -3.5, -3.0))) continue;

            const auto span = ui::extractCaptionWordAtUtf16(
                line.utf8, line.u16.data(), line.u16.size(), line.u16ToU8,
                static_cast<uint32_t>(charIdx), dictContains);
            if (!span.found || span.utf16Length == 0) continue;

            NSRange wordGlyphs = [line.layoutManager glyphRangeForCharacterRange:NSMakeRange(span.utf16Start, span.utf16Length)
                                                            actualCharacterRange:nullptr];
            NSRect wordBox = [line.layoutManager boundingRectForGlyphRange:wordGlyphs
                                                           inTextContainer:line.container];
            RectI wordScreen{
                impl_->winLeftPts + static_cast<int>(std::floor(line.rectDip.left + wordBox.origin.x)),
                impl_->winTopPts  + static_cast<int>(std::floor(line.rectDip.top  + wordBox.origin.y)),
                impl_->winLeftPts + static_cast<int>(std::ceil(line.rectDip.left + wordBox.origin.x + wordBox.size.width)),
                impl_->winTopPts  + static_cast<int>(std::ceil(line.rectDip.top  + wordBox.origin.y + wordBox.size.height))
            };
            RectI paraScreen{
                impl_->winLeftPts + static_cast<int>(std::floor(line.rectDip.left)),
                impl_->winTopPts  + static_cast<int>(std::floor(line.rectDip.top)),
                impl_->winLeftPts + static_cast<int>(std::ceil(line.rectDip.right)),
                impl_->winTopPts  + static_cast<int>(std::ceil(line.rectDip.bottom))
            };
            if (wordScreen.empty()) continue;

            outHit = ui::buildCaptionDirectOcrHit(span, line.utf8, wordScreen, paraScreen);
            return outHit.found;
        }
    }
    return false;
}

} // namespace hoverdict
