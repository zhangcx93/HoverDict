#include "ui/macos/macos_presenters.h"
#include "ui/popup_layout.h"
#include "ui/theme_tokens.h"

#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <cmath>

namespace hoverdict {

namespace {

NSColor* toNsColor(const ui::RgbaColor& c) {
    return [NSColor colorWithSRGBRed:c.r green:c.g blue:c.b alpha:c.a];
}

} // namespace

struct MacPopupPresenter::Impl {
    NSPanel* panel = nil;
    NSTextField* titleField = nil;
    NSTextField* bodyField = nil;
    SpeakCallback onSpeak;
    StateCallback onState;
    uint64_t activeReqId = 0;
    std::string currentWord;
    std::string paragraphText;
    RectI wordRect{};

    void ensurePanel(bool dark) {
        if (!panel) {
            NSRect frame = NSMakeRect(200, 200, 396, 160);
            panel = [[NSPanel alloc] initWithContentRect:frame
                                               styleMask:(NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel)
                                                 backing:NSBackingStoreBuffered
                                                   defer:NO];
            panel.level = NSPopUpMenuWindowLevel;
            panel.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary;
            panel.opaque = NO;
            panel.hasShadow = YES;
            panel.backgroundColor = [NSColor clearColor];
            panel.hidesOnDeactivate = NO;

            NSView* content = panel.contentView;
            content.wantsLayer = YES;
            content.layer.cornerRadius = 12.0;
            content.layer.borderWidth = 1.0;

            titleField = [NSTextField labelWithString:@""];
            titleField.frame = NSMakeRect(16, 118, 364, 26);
            titleField.font = [NSFont systemFontOfSize:17 weight:NSFontWeightSemibold];
            [content addSubview:titleField];

            bodyField = [NSTextField wrappingLabelWithString:@""];
            bodyField.frame = NSMakeRect(16, 14, 364, 98);
            bodyField.font = [NSFont systemFontOfSize:12.5 weight:NSFontWeightRegular];
            [content addSubview:bodyField];
        }
        const ui::ThemePalette pal = ui::getThemePalette(dark);
        panel.contentView.layer.backgroundColor = toNsColor(pal.popupBg).CGColor;
        panel.contentView.layer.borderColor = toNsColor(pal.popupBorder).CGColor;
        titleField.textColor = toNsColor(pal.textPrimary);
        bodyField.textColor = toNsColor(pal.textSecondary);
    }

    void positionNear(const PopupPlacement& pl, const RectI& monitorRect) {
        if (!panel) return;
        CGFloat primaryH = [NSScreen screens].count > 0 ? [NSScreen screens][0].frame.size.height : 900.0;
        CGFloat w = pl.cardWidthDip;
        CGFloat h = std::max(120.0f, pl.initialHeightDip);
        CGFloat x = pl.cardLeftPx;
        CGFloat y = primaryH - (pl.cardTopPx + h);
        (void)monitorRect;
        [panel setFrame:NSMakeRect(x, y, w, h) display:YES];
        titleField.frame = NSMakeRect(16, h - 40, w - 32, 26);
        bodyField.frame = NSMakeRect(16, 14, w - 32, h - 60);
    }
};

MacPopupPresenter::MacPopupPresenter() : impl_(std::make_unique<Impl>()) {}
MacPopupPresenter::~MacPopupPresenter() { hide(); }

void MacPopupPresenter::setSpeakCallback(SpeakCallback cb) { impl_->onSpeak = std::move(cb); }
void MacPopupPresenter::setStateCallback(StateCallback cb) { impl_->onState = std::move(cb); }

void MacPopupPresenter::showOffline(uint64_t requestId, const DictEntry& entry, const OcrHit& ocrHit,
                                    const CapturedImage& capInfo, const AppConfig& cfg, bool aiPending) {
    @autoreleasepool {
        impl_->activeReqId = requestId;
        impl_->currentWord = entry.headword.empty() ? ocrHit.word : entry.headword;
        impl_->wordRect = ocrHit.wordRect;
        impl_->ensurePanel(ui::resolveDarkTheme(cfg.theme));

        std::string title = impl_->currentWord;
        if (!entry.phonetic.empty()) title += "  /" + entry.phonetic + "/";
        std::string body;
        for (size_t i = 0; i < entry.senses.size() && i < 4; ++i) {
            if (!body.empty()) body += "\n";
            if (!entry.senses[i].pos.empty()) body += entry.senses[i].pos + " ";
            body += entry.senses[i].zh;
        }
        if (body.empty() && aiPending) body = "Translating with AI...";

        impl_->titleField.stringValue = [NSString stringWithUTF8String:title.c_str()];
        impl_->bodyField.stringValue = [NSString stringWithUTF8String:body.c_str()];

        PopupPlacement pl = computePopupPlacement(
            ocrHit.wordRect, capInfo.monitorRect, capInfo.workRect, capInfo.isFullscreenApp,
            capInfo.dpi, static_cast<float>(cfg.popupWidth), static_cast<float>(cfg.popupMinHeight),
            static_cast<float>(cfg.popupMaxHeight), 150.0f);
        impl_->positionNear(pl, capInfo.monitorRect);
        [impl_->panel orderFrontRegardless];

        if (impl_->onState) {
            RectI cardRect{ pl.cardLeftPx, pl.cardTopPx,
                            pl.cardLeftPx + static_cast<int>(pl.cardWidthDip),
                            pl.cardTopPx + static_cast<int>(pl.initialHeightDip) };
            impl_->onState(true, cardRect, ocrHit.wordRect, true, false, false);
        }
    }
}

void MacPopupPresenter::showVisionFallbackPending(uint64_t requestId, const CapturedImage& capInfo, const AppConfig& cfg) {
    DictEntry placeholder;
    placeholder.headword = "Recognizing...";
    OcrHit hit;
    hit.word = "Recognizing...";
    hit.wordRect = { capInfo.cursorX - 24, capInfo.cursorY - 12, capInfo.cursorX + 24, capInfo.cursorY + 12 };
    showOffline(requestId, placeholder, hit, capInfo, cfg, true);
}

void MacPopupPresenter::applyAiResult(uint64_t requestId, const AiExplainResult& ai, const DictEntry* correctedDict) {
    if (requestId != impl_->activeReqId || !impl_->panel) return;
    @autoreleasepool {
        if (correctedDict && !correctedDict->headword.empty()) {
            impl_->currentWord = correctedDict->headword;
            impl_->titleField.stringValue = [NSString stringWithUTF8String:impl_->currentWord.c_str()];
        }
        std::string body;
        if (!ai.contextMeaning.empty()) body += ai.contextMeaning;
        if (!ai.translation.text.empty()) {
            if (!body.empty()) body += "\n\n";
            body += ai.translation.text;
        }
        if (!body.empty()) {
            impl_->bodyField.stringValue = [NSString stringWithUTF8String:body.c_str()];
        }
    }
}

void MacPopupPresenter::finishAiPending(uint64_t requestId, bool hideIfBlank, const std::string& errorMessage) {
    if (requestId != impl_->activeReqId) return;
    if (hideIfBlank && errorMessage.empty()) {
        hide();
        return;
    }
    if (!errorMessage.empty() && impl_->bodyField) {
        @autoreleasepool {
            impl_->bodyField.stringValue = [NSString stringWithUTF8String:errorMessage.c_str()];
        }
    }
}

void MacPopupPresenter::showParagraphPending(uint64_t requestId, const RectI& regionRect,
                                             const CapturedImage& capInfo, const AppConfig& cfg,
                                             const std::string& providerLabel) {
    @autoreleasepool {
        impl_->activeReqId = requestId;
        impl_->paragraphText.clear();
        impl_->ensurePanel(ui::resolveDarkTheme(cfg.theme));
        impl_->titleField.stringValue = [NSString stringWithUTF8String:(providerLabel.empty() ? "Translation" : providerLabel).c_str()];
        impl_->bodyField.stringValue = @"Translating...";

        PopupPlacement pl = computeSidePopupPlacement(
            regionRect, capInfo.monitorRect, capInfo.workRect, capInfo.isFullscreenApp,
            capInfo.dpi, static_cast<float>(cfg.popupWidth), static_cast<float>(cfg.popupMinHeight),
            static_cast<float>(cfg.popupMaxHeight), 200.0f);
        impl_->positionNear(pl, capInfo.monitorRect);
        [impl_->panel orderFrontRegardless];
    }
}

void MacPopupPresenter::appendParagraphStreamChunk(uint64_t requestId, const std::string& deltaUtf8) {
    if (requestId != impl_->activeReqId || !impl_->bodyField) return;
    impl_->paragraphText += deltaUtf8;
    @autoreleasepool {
        impl_->bodyField.stringValue = [NSString stringWithUTF8String:impl_->paragraphText.c_str()];
    }
}

void MacPopupPresenter::finishParagraphStream(uint64_t requestId, bool ok,
                                              const std::string& /*finalProviderLabel*/,
                                              const std::string& errorMessage) {
    if (requestId != impl_->activeReqId || !impl_->bodyField) return;
    if (!ok && !errorMessage.empty()) {
        @autoreleasepool {
            impl_->bodyField.stringValue = [NSString stringWithUTF8String:errorMessage.c_str()];
        }
    }
}

void MacPopupPresenter::speakWord() {
    if (impl_->onSpeak && !impl_->currentWord.empty()) {
        impl_->onSpeak(impl_->currentWord);
    }
}

void MacPopupPresenter::hide() {
    @autoreleasepool {
        if (impl_->panel) [impl_->panel orderOut:nil];
    }
    if (impl_->onState) impl_->onState(false, {}, {}, false, false, false);
}

void MacWordHighlightPresenter::showWord(uint64_t requestId, const RectI&, uint32_t, const RectI&,
                                         const WordBackdropStyle&, const WordContentSignature&,
                                         const WordHighlightAnchor&, float, bool armed) {
    activeReqId_ = requestId;
    armed_ = armed;
    visible_ = true;
}

bool MacWordHighlightPresenter::promoteOrAcknowledgeArmed(uint64_t requestId) {
    if (!visible_ || activeReqId_ != requestId) return false;
    armed_ = true;
    return true;
}

void MacWordHighlightPresenter::cancelUnarmed(uint64_t requestId) {
    if (!armed_ && (requestId == 0 || activeReqId_ == requestId)) visible_ = false;
}

void MacWordHighlightPresenter::onPopupDismissed(bool /*quickFade*/) { visible_ = false; }
void MacWordHighlightPresenter::hideImmediate() { visible_ = false; }

} // namespace hoverdict
