#include "ui/macos/macos_main_window.h"
#include "ui/macos/macos_ui_common.h"
#include "ai/ai_client.h"
#include "capture/macos/screen_capture_mac.h"
#include "common/i18n.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "ui/dict_view_model.h"
#include "ui/speaker_controller.h"
#include "ui/theme_tokens.h"

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <deque>
#include <string>
#include <vector>

static NSToolbarItemIdentifier const kTbHoverToggle = @"hoverdict.tb.hover";
static NSToolbarItemIdentifier const kTbPreview     = @"hoverdict.tb.preview";
static NSToolbarItemIdentifier const kTbSnip        = @"hoverdict.tb.snip";
static NSToolbarItemIdentifier const kTbSettings    = @"hoverdict.tb.settings";

@interface HoverDictMainDelegate : NSObject <NSWindowDelegate, NSSearchFieldDelegate, NSToolbarDelegate, NSTextViewDelegate>
@property (nonatomic, assign) hoverdict::MacMainWindow::Impl* owner;
- (void)onLookupAction:(id)sender;
- (void)onHoverToggleAction:(id)sender;
- (void)onPreviewAction:(id)sender;
- (void)onSnipAction:(id)sender;
- (void)onSettingsAction:(id)sender;
- (void)onOnboardingAction:(id)sender;
- (void)onSpeakWordAction:(id)sender;
- (void)onSpeakSentenceAction:(id)sender;
- (void)onCopyResultAction:(id)sender;
- (void)onQuickChipAction:(id)sender;
@end

namespace hoverdict {

struct MacMainWindow::Impl {
    NSWindow* window = nil;
    HoverDictMainDelegate* delegate = nil;

    // Unified Liquid Glass toolbar items
    NSToolbar* toolbar = nil;
    NSToolbarItem* hoverToggleItem = nil;
    NSToolbarItem* previewItem = nil;
    NSToolbarItem* snipItem = nil;
    NSToolbarItem* settingsItem = nil;

    // Permissions / setup banner
    NSBox* bannerBox = nil;
    NSImageView* bannerIcon = nil;
    NSTextField* bannerLabel = nil;
    NSButton* bannerActionBtn = nil;

    // Search bar
    NSSearchField* searchField = nil;
    NSButton* lookupBtn = nil;

    // Result card controls
    NSBox* resultCardBox = nil;
    NSScrollView* resultScroll = nil;
    NSTextView* resultTextView = nil;
    NSButton* speakWordBtn = nil;
    NSButton* speakSentBtn = nil;
    NSButton* copyResultBtn = nil;

    // Sandbox + quick chips
    NSStackView* quickChipRow = nil;

    // Bottom status bar
    NSImageView* statusDot = nil;
    NSTextField* statusLabel = nil;

    AppConfig cfg{};
    size_t totalDictEntries = 0;
    bool hasSystemDict = false;
    std::string aiStatusText;
    bool aiStatusReady = false;
    Callbacks cbs;

    uint64_t nextReqId = 1;
    uint64_t activeReqId = 0;
    std::string currentQuery;
    DictEntry currentDict;
    std::vector<bool> expandedBlocks;
    AiExplainResult currentAi;
    bool hasQuery = false;
    bool aiLoading = false;
    std::deque<std::string> recentQueries;
    SpeakerController speaker;

    void applyThemeAppearance() {
        if (!window) return;
        macui::applyWindowAppearanceForTheme(window, cfg.theme);
        if (resultTextView) {
            resultTextView.drawsBackground = NO;
            resultTextView.textColor = [NSColor labelColor];
        }
        if (resultScroll) {
            resultScroll.drawsBackground = NO;
        }
    }

    void ensureWindow() {
        if (window) return;
        delegate = [[HoverDictMainDelegate alloc] init];
        delegate.owner = this;

        NSRect frame = NSMakeRect(0, 0, 760, 588);
        NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                  NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable |
                                  NSWindowStyleMaskFullSizeContentView;
        window = [[NSWindow alloc] initWithContentRect:frame styleMask:style backing:NSBackingStoreBuffered defer:NO];
        window.title = @"HoverDict";
        window.titleVisibility = NSWindowTitleHidden;
        window.titlebarAppearsTransparent = YES;
        window.toolbarStyle = NSWindowToolbarStyleUnifiedCompact;
        window.titlebarSeparatorStyle = NSTitlebarSeparatorStyleNone;
        window.minSize = NSMakeSize(640, 480);
        window.delegate = delegate;
        window.releasedWhenClosed = NO;
        [window center];

        // Official macOS 26/27 compact Liquid Glass toolbar (clean, icon-only floating pills)
        toolbar = [[NSToolbar alloc] initWithIdentifier:@"HoverDictMainToolbar"];
        toolbar.delegate = delegate;
        toolbar.displayMode = NSToolbarDisplayModeIconOnly;
        toolbar.allowsUserCustomization = NO;
        toolbar.showsBaselineSeparator = NO;
        window.toolbar = toolbar;

        // Translucent macOS window material backdrop
        macui::installWindowBackdrop(window, NSVisualEffectMaterialUnderWindowBackground);

        NSView* root = window.contentView;
        NSStackView* mainStack = [[NSStackView alloc] init];
        mainStack.orientation = NSUserInterfaceLayoutOrientationVertical;
        mainStack.alignment = NSLayoutAttributeLeading;
        mainStack.spacing = 14.0;
        mainStack.edgeInsets = NSEdgeInsetsMake(8, 20, 14, 20);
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
        [bannerBox.widthAnchor constraintEqualToAnchor:mainStack.widthAnchor constant:-40.0].active = YES;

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

        // 3) Quick Example / Recent Chips + Audio Actions Row (batched in NSGlassEffectContainerView)
        NSStackView* toolsRow = [[NSStackView alloc] init];
        toolsRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        toolsRow.alignment = NSLayoutAttributeCenterY;
        toolsRow.spacing = 6.0;
        toolsRow.translatesAutoresizingMaskIntoConstraints = NO;

        quickChipRow = [[NSStackView alloc] init];
        quickChipRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        quickChipRow.spacing = 6.0;
        [quickChipRow setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];

        speakWordBtn = [NSButton buttonWithTitle:@"" target:delegate action:@selector(onSpeakWordAction:)];
        speakWordBtn.image = macui::symbolImage(@"speaker.wave.2", nil, 12.0);
        speakWordBtn.imagePosition = NSImageLeading;
        macui::styleGlassButton(speakWordBtn, true);
        speakWordBtn.hidden = YES;

        speakSentBtn = [NSButton buttonWithTitle:@"" target:delegate action:@selector(onSpeakSentenceAction:)];
        speakSentBtn.image = macui::symbolImage(@"waveform", nil, 12.0);
        speakSentBtn.imagePosition = NSImageLeading;
        macui::styleGlassButton(speakSentBtn, true);
        speakSentBtn.hidden = YES;

        copyResultBtn = [NSButton buttonWithTitle:@"" target:delegate action:@selector(onCopyResultAction:)];
        copyResultBtn.image = macui::symbolImage(@"doc.on.doc", nil, 12.0);
        copyResultBtn.imagePosition = NSImageLeading;
        macui::styleGlassButton(copyResultBtn, true);
        copyResultBtn.hidden = YES;

        [toolsRow addArrangedSubview:quickChipRow];
        [toolsRow addArrangedSubview:speakWordBtn];
        [toolsRow addArrangedSubview:speakSentBtn];
        [toolsRow addArrangedSubview:copyResultBtn];

        NSView* glassToolsContainer = macui::makeGlassContainer(6.0, toolsRow);
        [mainStack addArrangedSubview:glassToolsContainer];
        [glassToolsContainer.widthAnchor constraintEqualToAnchor:mainStack.widthAnchor constant:-40.0].active = YES;

        // 4) Main Scrollable Result / Sandbox Surface Card (dynamic Dark/Light adaptive card)
        resultCardBox = macui::makeGroupedCardBox(14.0);

        resultScroll = [[NSScrollView alloc] init];
        resultScroll.hasVerticalScroller = YES;
        resultScroll.borderType = NSNoBorder;
        resultScroll.drawsBackground = NO;
        resultScroll.autohidesScrollers = YES;
        resultScroll.translatesAutoresizingMaskIntoConstraints = NO;

        resultTextView = [[NSTextView alloc] initWithFrame:NSMakeRect(0, 0, 680, 320)];
        resultTextView.editable = NO;
        resultTextView.selectable = YES;
        resultTextView.richText = YES;
        resultTextView.drawsBackground = NO;
        resultTextView.delegate = delegate;
        resultTextView.linkTextAttributes = @{
            NSForegroundColorAttributeName : [NSColor controlAccentColor],
            NSCursorAttributeName : [NSCursor pointingHandCursor],
        };
        resultTextView.textContainerInset = NSMakeSize(20, 18);
        resultTextView.autoresizingMask = NSViewWidthSizable;
        resultTextView.verticallyResizable = YES;
        resultTextView.horizontallyResizable = NO;
        resultTextView.textContainer.widthTracksTextView = YES;
        resultScroll.documentView = resultTextView;

        [resultCardBox.contentView addSubview:resultScroll];
        [NSLayoutConstraint activateConstraints:@[
            [resultScroll.topAnchor constraintEqualToAnchor:resultCardBox.contentView.topAnchor],
            [resultScroll.bottomAnchor constraintEqualToAnchor:resultCardBox.contentView.bottomAnchor],
            [resultScroll.leadingAnchor constraintEqualToAnchor:resultCardBox.contentView.leadingAnchor],
            [resultScroll.trailingAnchor constraintEqualToAnchor:resultCardBox.contentView.trailingAnchor],
        ]];

        [mainStack addArrangedSubview:resultCardBox];
        [resultCardBox.widthAnchor constraintEqualToAnchor:mainStack.widthAnchor constant:-40.0].active = YES;
        [resultCardBox.heightAnchor constraintGreaterThanOrEqualToConstant:230.0].active = YES;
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

        [statusRow addArrangedSubview:statusDot];
        [statusRow addArrangedSubview:statusLabel];
        [mainStack addArrangedSubview:statusRow];
        [statusRow.widthAnchor constraintEqualToAnchor:mainStack.widthAnchor constant:-40.0].active = YES;

        applyThemeAppearance();
        refreshQuickChips();
        refreshUiLabels();
        renderResultDocument();
    }

    void refreshQuickChips() {
        if (!quickChipRow) return;
        for (NSView* v in [quickChipRow.arrangedSubviews copy]) {
            [quickChipRow removeArrangedSubview:v];
            [v removeFromSuperview];
        }
        std::vector<std::string> chips;
        if (!recentQueries.empty()) {
            for (size_t i = 0; i < recentQueries.size() && i < 5; ++i) chips.push_back(recentQueries[i]);
        } else {
            chips = { "ephemeral", "resilient", "ubiquitous", "serendipity" };
        }
        for (const auto& word : chips) {
            NSButton* b = [NSButton buttonWithTitle:macui::nsFromUtf8(word)
                                             target:delegate
                                             action:@selector(onQuickChipAction:)];
            b.controlSize = NSControlSizeSmall;
            macui::styleGlassButton(b, true);
            b.font = macui::uiFont(11.5, NSFontWeightMedium);
            [quickChipRow addArrangedSubview:b];
        }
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
        } else {
            bannerBox.hidden = YES;
        }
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
            // Keep toolbar toggle compact and icon-only (standard macOS toolbar pill, no oversized slab)
            hoverToggleItem.title = @"";
            hoverToggleItem.label = macui::nsFromUtf8(hoverShort);
            hoverToggleItem.toolTip = macui::nsFromUtf8(hoverTip);
            hoverToggleItem.image = macui::symbolImage(cfg.enabled ? @"cursorarrow.rays" : @"pause.circle",
                                                       macui::nsFromUtf8(hoverShort));
        }
        if (previewItem) {
            NSString* t = macui::nsFromUtf8(trUtf8(lang, StrId::MainPreviewPopup));
            previewItem.label = t;
            previewItem.toolTip = t;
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
        speakWordBtn.title = macui::nsFromUtf8(trUtf8(lang, StrId::MainSpeakWord));
        speakSentBtn.title = macui::nsFromUtf8(trUtf8(lang, StrId::MainSpeakSentence));
        copyResultBtn.title = macui::nsFromUtf8(trUtf8(lang, StrId::Copy));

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

    void renderResultDocument() {
        if (!resultTextView) return;
        const bool dark = ui::resolveDarkTheme(cfg.theme);
        const auto pal = ui::getThemePalette(dark);
        UiLang lang = resolveUiLanguage(cfg.uiLanguage);

        NSMutableAttributedString* doc = [[NSMutableAttributedString alloc] init];
        auto appendStyled = [&](const std::string& s, NSFont* font, NSColor* color,
                                CGFloat spaceAfter = 4.0, CGFloat spaceBefore = 0.0,
                                CGFloat firstIndent = 0.0, CGFloat headIndent = 0.0,
                                CGFloat lineSpacing = 3.5, NSString* linkUrl = nil) {
            if (s.empty()) return;
            NSMutableParagraphStyle* ps = [[NSMutableParagraphStyle alloc] init];
            ps.lineSpacing = lineSpacing;
            ps.paragraphSpacing = spaceAfter;
            ps.paragraphSpacingBefore = spaceBefore;
            ps.firstLineHeadIndent = firstIndent;
            ps.headIndent = headIndent;
            NSMutableDictionary* attrs = [NSMutableDictionary dictionaryWithDictionary:@{
                NSFontAttributeName : font,
                NSForegroundColorAttributeName : color,
                NSParagraphStyleAttributeName : ps
            }];
            if (linkUrl) attrs[NSLinkAttributeName] = linkUrl;
            [doc appendAttributedString:[[NSAttributedString alloc] initWithString:macui::nsFromUtf8(s) attributes:attrs]];
        };
        auto appendStr = [&](const std::string& s, NSFont* font, NSColor* color, CGFloat spaceAfter = 4.0) {
            appendStyled(s, font, color, spaceAfter);
        };

        if (!hasQuery) {
            speakWordBtn.hidden = YES;
            speakSentBtn.hidden = YES;
            copyResultBtn.hidden = YES;

            std::string sc = macui::formatMacShortcut(cfg.shortcutVks);
            appendStr(trFmtUtf8(lang, StrId::MainSandboxHeaderFmt, sc) + "\n",
                      macui::uiFont(11.0, NSFontWeightSemibold), macui::toNsColor(pal.accentText), 8.0);
            appendStr(trFmtUtf8(lang, StrId::MainSandboxSampleFmt, sc, std::to_string(cfg.holdMs)) + "\n",
                      macui::uiFont(15.0, NSFontWeightRegular), macui::toNsColor(pal.textPrimary), 14.0);
            appendStr(trFmtUtf8(lang, StrId::MainStatusHoldFmt, sc, std::to_string(cfg.holdMs)) + "\n",
                      macui::uiFont(12.5, NSFontWeightRegular), macui::toNsColor(pal.textMuted), 8.0);
            if (cfg.paragraphTranslateEnabled) {
                std::string dragSc = macui::formatMacShortcut(cfg.paragraphDragVks);
                std::string snipSc = macui::formatMacShortcut(cfg.paragraphShortcutVks);
                appendStr(trFmtUtf8(lang, StrId::MainSandboxSnipFmt, dragSc, snipSc),
                          macui::uiFont(12.5, NSFontWeightRegular), macui::toNsColor(pal.textMuted), 4.0);
            }
        } else {
            const bool isSentence = currentQuery.find(' ') != std::string::npos || currentQuery.size() > 40;
            speakWordBtn.hidden = isSentence;
            speakSentBtn.hidden = currentAi.sentence.text.empty();
            copyResultBtn.hidden = false;

            if (!isSentence) {
                ui::DictCardModel model = ui::buildDictCardModel(
                    currentDict, cfg.targetLanguage, lang, expandedBlocks, ui::DictCollapsePolicy::SpaciousMain);
                if (expandedBlocks.size() < model.blocks.size()) {
                    expandedBlocks.resize(model.blocks.size(), false);
                }

                std::string hw = !model.headword.empty() ? model.headword : currentQuery;
                appendStr(hw, macui::uiFont(23.0, NSFontWeightBold), macui::toNsColor(pal.textPrimary), 4.0);
                if (!model.phonetic.empty()) {
                    appendStr("   " + model.phonetic, macui::uiFont(13.5, NSFontWeightRegular), macui::toNsColor(pal.textMuted), 4.0);
                }
                if (!model.tags.empty()) {
                    appendStr("   [" + model.tags + "]", macui::uiFont(11.5, NSFontWeightMedium), macui::toNsColor(pal.accentText), 4.0);
                }
                appendStr("\n", macui::uiFont(8.0, NSFontWeightRegular), macui::toNsColor(pal.textPrimary), 8.0);

                if (!model.blocks.empty()) {
                    for (size_t bi = 0; bi < model.blocks.size(); ++bi) {
                        const auto& vb = model.blocks[bi];
                        const std::string metaCaption = ui::formatDictBlockMeta(vb);
                        const bool inlineSourceOnLastLine = !vb.canExpand && !metaCaption.empty();

                        for (size_t li = 0; li < vb.lines.size(); ++li) {
                            const auto& ln = vb.lines[li];
                            const bool isFirst = (li == 0);
                            const bool isLast = (li + 1 == vb.lines.size());
                            const CGFloat spaceBefore = (isFirst && bi > 0) ? 12.0 : ((ln.kind == ui::DictLineKind::AppendixHeading) ? 6.0 : 0.0);

                            if (ln.kind == ui::DictLineKind::AppendixHeading) {
                                appendStyled(ln.text + "\n",
                                             macui::uiFont(10.5, NSFontWeightSemibold),
                                             macui::toNsColor(pal.textMuted),
                                             2.5, spaceBefore, 0.0, 0.0, 2.0);
                                continue;
                            }

                            const bool isIndented = (ln.kind == ui::DictLineKind::Example || ln.kind == ui::DictLineKind::SubSense);
                            const CGFloat fIndent = isIndented ? 12.0 : 0.0;
                            const CGFloat hIndent = isIndented ? 22.0 : 12.0;
                            const CGFloat spAfter = isIndented ? 3.0 : 4.0;
                            NSFont* lf = (isIndented || ln.kind == ui::DictLineKind::MetaNote)
                                ? macui::uiFont(13.0, NSFontWeightRegular)
                                : macui::uiFont(14.0, NSFontWeightRegular);
                            NSColor* lc = (ln.kind == ui::DictLineKind::MetaNote)
                                ? macui::toNsColor(pal.textMuted)
                                : macui::toNsColor(isIndented ? pal.textSecondary : pal.textPrimary);

                            // Inline POS directly on the SAME line (never wastes its own line!)
                            if (!ln.pos.empty()) {
                                appendStyled(ln.pos + "  ",
                                             macui::uiFont(12.5, NSFontWeightSemibold),
                                             macui::toNsColor(pal.accentText),
                                             spAfter, spaceBefore, fIndent, hIndent, 3.5);
                            }
                            appendStyled(ln.text, lf, lc, spAfter, ln.pos.empty() ? spaceBefore : 0.0, fIndent, hIndent, 3.5);

                            if (isLast && inlineSourceOnLastLine) {
                                appendStyled("   \xC2\xB7   " + metaCaption,
                                             macui::uiFont(11.5, NSFontWeightRegular),
                                             macui::toNsColor(pal.textMuted),
                                             spAfter, 0.0, fIndent, hIndent, 3.5);
                            }
                            appendStyled("\n", lf, lc, spAfter, 0.0, fIndent, hIndent, 3.5);
                        }

                        // Compact inline source + clickable More/Less toggle on a single tight row when expandable
                        if (vb.canExpand) {
                            if (!metaCaption.empty()) {
                                appendStyled(metaCaption + "   ",
                                             macui::uiFont(11.5, NSFontWeightRegular),
                                             macui::toNsColor(pal.textMuted),
                                             5.0, 1.0, 0.0, 0.0, 2.0);
                            }
                            std::string toggleText = vb.toggleLabel + (vb.expanded ? " \xE2\x96\xB4" : " \xE2\x96\xBE");
                            NSString* linkStr = [NSString stringWithFormat:@"hoverdict-toggle://%zu", vb.blockIndex];
                            appendStyled(toggleText + "\n",
                                         macui::uiFont(11.5, NSFontWeightMedium),
                                         macui::toNsColor(pal.accentText),
                                         5.0, 1.0, 0.0, 0.0, 2.0, linkStr);
                        }
                    }
                } else if (aiLoading) {
                    appendStr(std::string(trUtf8(lang, StrId::MainWordMissingLoading)) + "\n",
                              macui::uiFont(13.5, NSFontWeightRegular), macui::toNsColor(pal.textMuted), 8.0);
                } else if (!currentAi.ok) {
                    appendStr(std::string(trUtf8(lang, StrId::PopupNotFound)) + "\n",
                              macui::uiFont(13.5, NSFontWeightRegular), macui::toNsColor(pal.textMuted), 8.0);
                }
            } else {
                appendStr(currentQuery + "\n", macui::uiFont(15.0, NSFontWeightMedium), macui::toNsColor(pal.textPrimary), 10.0);
            }

            // AI section
            if (aiLoading) {
                appendStr("\n" + std::string(trUtf8(lang, StrId::MainAiCardLoadingTitle)) + "\n",
                          macui::uiFont(12.0, NSFontWeightSemibold), macui::toNsColor(pal.accentText), 4.0);
                appendStr(trFmtUtf8(lang, StrId::MainAiAnalyzingFmt, aiStatusText.empty() ? "AI" : aiStatusText) + "\n",
                          macui::uiFont(13.5, NSFontWeightRegular), macui::toNsColor(pal.textMuted), 4.0);
            } else if (currentAi.ok) {
                std::string hdr = trUtf8(lang, isSentence ? StrId::MainAiSentenceHeader : StrId::MainAiWordHeader);
                if (!currentAi.providerLabel.empty()) hdr += "   \xC2\xB7   " + currentAi.providerLabel;
                appendStr("\n" + hdr + "\n", macui::uiFont(12.0, NSFontWeightSemibold), macui::toNsColor(pal.accentText), 6.0);
                if (!currentAi.contextMeaning.empty()) {
                    appendStr(currentAi.contextMeaning + "\n", macui::uiFont(14.0, NSFontWeightRegular), macui::toNsColor(pal.textPrimary), 8.0);
                }
                if (!currentAi.sentence.text.empty()) {
                    appendStr(currentAi.sentence.text + "\n", macui::uiFont(14.0, NSFontWeightRegular), macui::toNsColor(pal.textPrimary), 4.0);
                }
                if (!currentAi.translation.text.empty()) {
                    appendStr(currentAi.translation.text + "\n", macui::uiFont(14.0, NSFontWeightRegular), macui::toNsColor(pal.textSecondary), 6.0);
                }
            } else if (!currentAi.errorMessage.empty()) {
                appendStr("\n" + trFmtUtf8(lang, StrId::PopupAiErrorFmt, currentAi.errorMessage) + "\n",
                          macui::uiFont(12.5, NSFontWeightRegular), macui::toNsColor(pal.warning), 4.0);
            }
        }

        [resultTextView.textStorage setAttributedString:doc];
    }

    void executeLookup(const std::string& raw) {
        std::string q = trimAscii(raw);
        if (q.empty()) {
            hasQuery = false;
            aiLoading = false;
            currentQuery.clear();
            currentDict = {};
            currentAi = {};
            renderResultDocument();
            return;
        }
        currentQuery = q;
        hasQuery = true;
        currentAi = {};
        currentDict = {};
        expandedBlocks.clear();

        auto it = std::find(recentQueries.begin(), recentQueries.end(), q);
        if (it != recentQueries.end()) recentQueries.erase(it);
        recentQueries.push_front(q);
        if (recentQueries.size() > 8) recentQueries.pop_back();
        refreshQuickChips();

        if (q.find(' ') == std::string::npos && cbs.onOfflineLookup) {
            currentDict = cbs.onOfflineLookup(q);
        }
        if (isAiEffectivelyConfigured(cfg) && cbs.onAiQuery) {
            aiLoading = true;
            activeReqId = ++nextReqId;
            cbs.onAiQuery(activeReqId, q);
        } else {
            aiLoading = false;
        }
        renderResultDocument();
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

- (void)onPreviewAction:(id)sender {
    (void)sender;
    if (self.owner && self.owner->cbs.onPreviewPopup) self.owner->cbs.onPreviewPopup();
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
    self.owner->speaker.clickWord(w, self.owner->cbs.onSpeak);
}

- (void)onSpeakSentenceAction:(id)sender {
    (void)sender;
    if (!self.owner || !self.owner->cbs.onSpeak) return;
    auto stopFn = [o = self.owner]() { if (o->cbs.onStopSpeak) o->cbs.onStopSpeak(); };
    self.owner->speaker.clickSentence(self.owner->currentAi.sentence.text, self.owner->cbs.onSpeak, stopFn);
}

- (void)onCopyResultAction:(id)sender {
    (void)sender;
    if (!self.owner || !self.owner->resultTextView) return;
    NSString* txt = self.owner->resultTextView.string;
    if (txt.length > 0) {
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        [pb setString:txt forType:NSPasteboardTypeString];
    }
}

- (void)onQuickChipAction:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSButton class]]) return;
    NSButton* b = (NSButton*)sender;
    self.owner->searchField.stringValue = b.title;
    self.owner->executeLookup(hoverdict::macui::utf8FromNs(b.title));
}

- (NSArray<NSToolbarItemIdentifier>*)toolbarDefaultItemIdentifiers:(NSToolbar*)toolbar {
    (void)toolbar;
    return @[ NSToolbarFlexibleSpaceItemIdentifier, kTbHoverToggle, kTbSnip, kTbPreview, kTbSettings ];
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
    if ([itemIdentifier isEqualToString:kTbPreview]) {
        NSToolbarItem* item = [[NSToolbarItem alloc] initWithItemIdentifier:itemIdentifier];
        item.bordered = YES;
        item.target = self;
        item.action = @selector(onPreviewAction:);
        item.image = hoverdict::macui::symbolImage(@"sparkles.rectangle.stack");
        self.owner->previewItem = item;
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

- (BOOL)textView:(NSTextView*)textView clickedOnLink:(id)link atIndex:(NSUInteger)charIndex {
    (void)textView; (void)charIndex;
    if (!self.owner) return NO;
    NSString* s = [link isKindOfClass:[NSURL class]] ? [(NSURL*)link absoluteString]
                : ([link isKindOfClass:[NSString class]] ? (NSString*)link : nil);
    NSString* prefix = @"hoverdict-toggle://";
    if (s && [s hasPrefix:prefix]) {
        NSInteger idx = [[s substringFromIndex:prefix.length] integerValue];
        if (idx >= 0) {
            size_t ui = static_cast<size_t>(idx);
            if (ui >= self.owner->expandedBlocks.size()) self.owner->expandedBlocks.resize(ui + 1, false);
            self.owner->expandedBlocks[ui] = !self.owner->expandedBlocks[ui];
            NSPoint savedOrigin = self.owner->resultScroll ? self.owner->resultScroll.contentView.bounds.origin : NSZeroPoint;
            self.owner->renderResultDocument();
            if (self.owner->resultScroll) {
                [self.owner->resultScroll.contentView scrollToPoint:savedOrigin];
                [self.owner->resultScroll reflectScrolledClipView:self.owner->resultScroll.contentView];
            }
            return YES;
        }
    }
    return NO;
}

- (BOOL)windowShouldClose:(NSWindow*)sender {
    // Keep app running quietly in menu bar when main window is closed.
    [sender orderOut:nil];
    return NO;
}

@end

namespace hoverdict {

MacMainWindow::MacMainWindow() : impl_(std::make_unique<Impl>()) {}
MacMainWindow::~MacMainWindow() { close(); }

void MacMainWindow::init(const AppConfig& cfg, size_t totalDictEntries, Callbacks cbs, bool hasSystemDict) {
    impl_->cfg = cfg;
    impl_->totalDictEntries = totalDictEntries;
    impl_->hasSystemDict = hasSystemDict;
    impl_->cbs = std::move(cbs);
}

void MacMainWindow::showAndFocus() {
    @autoreleasepool {
        impl_->ensureWindow();
        impl_->refreshUiLabels();
        impl_->renderResultDocument();
        [NSApp activateIgnoringOtherApps:YES];
        [impl_->window makeKeyAndOrderFront:nil];
        [impl_->window makeFirstResponder:impl_->searchField];
    }
}

void MacMainWindow::close() {
    @autoreleasepool {
        if (impl_ && impl_->window) [impl_->window orderOut:nil];
    }
}

bool MacMainWindow::isVisible() const {
    return impl_ && impl_->window && impl_->window.isVisible;
}

void MacMainWindow::updateConfig(const AppConfig& cfg, size_t totalDictEntries, bool hasSystemDict) {
    impl_->cfg = cfg;
    impl_->totalDictEntries = totalDictEntries;
    impl_->hasSystemDict = hasSystemDict;
    @autoreleasepool {
        if (impl_->window) {
            impl_->applyThemeAppearance();
            impl_->refreshUiLabels();
            impl_->renderResultDocument();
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

void MacMainWindow::applyAiResult(uint64_t reqId, const AiExplainResult& ai) {
    if (reqId != impl_->activeReqId) return;
    impl_->aiLoading = false;
    impl_->currentAi = ai;
    @autoreleasepool {
        if (impl_->window) impl_->renderResultDocument();
    }
}

void MacMainWindow::onTtsStateChanged(uint64_t gen, bool speaking) {
    impl_->speaker.onTtsState(gen, speaking);
}

void MacMainWindow::refreshPermissionsBanner() {
    @autoreleasepool {
        if (impl_->window) impl_->refreshBanner();
    }
}

} // namespace hoverdict
