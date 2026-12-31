#include "ui/macos/macos_onboarding_window.h"
#include "ui/macos/macos_ui_common.h"
#include "ui/settings_presets.h"
#include "ai/ai_client.h"
#include "ai/ai_decision.h"
#include "ai/local_runtime.h"
#include "capture/macos/screen_capture_mac.h"
#include "common/config.h"
#include "common/i18n.h"
#include "common/utf8.h"
#include "input/touchpad_gesture.h"
#include "platform/platform.h"

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

@interface HoverDictOnboardingDelegate : NSObject <NSWindowDelegate, NSTextFieldDelegate>
@property (nonatomic, assign) hoverdict::MacOnboardingWindow::Impl* owner;
- (void)onBack:(id)sender;
- (void)onNext:(id)sender;
- (void)onFinish:(id)sender;
- (void)onFinishOpenSettings:(id)sender;
- (void)onUiLangChanged:(id)sender;
- (void)onTargetLangChanged:(id)sender;
- (void)onSourceLangToggled:(id)sender;
- (void)onRequestScreenPerm:(id)sender;
- (void)onOpenScreenSettings:(id)sender;
- (void)onRequestAxPerm:(id)sender;
- (void)onOpenAxSettings:(id)sender;
- (void)onRelaunchApp:(id)sender;
- (void)onDownloadDict:(id)sender;
- (void)onDownloadModel:(id)sender;
- (void)onAutoDetectOllama:(id)sender;
- (void)onChooseOfflineOnly:(id)sender;
- (void)onCloudOfficialModeChanged:(id)sender;
- (void)onTestCloudKey:(id)sender;
- (void)applicationDidHide:(NSNotification*)notification;
- (void)applicationDidUnhide:(NSNotification*)notification;
@end

namespace hoverdict {
namespace {

std::string localizedAiModeLabel(UiLang lang, const AppConfig& cfg) {
    switch (cfg.ai.effectiveProvider()) {
        case AiProvider::Off:           return trUtf8(lang, StrId::SetProvOffTitle);
        case AiProvider::BuiltinLocal:  return trUtf8(lang, StrId::SetProvBuiltinTitle);
        case AiProvider::ExternalLocal: return trUtf8(lang, StrId::SetProvExternalTitle);
        case AiProvider::CloudApi: {
            CloudApiMode cm = inferCloudApiMode(cfg.ai);
            if (cm != CloudApiMode::Custom) return trUtf8(lang, settings_ui::officialCloudModeLabelId(cm));
            return trUtf8(lang, StrId::SetProvCloudTitle);
        }
    }
    return trUtf8(lang, StrId::SetProvOffTitle);
}

} // namespace

struct MacOnboardingWindow::Impl {
    NSWindow* window = nil;
    HoverDictOnboardingDelegate* delegate = nil;
    NSTimer* permTimer = nil;

    NSStackView* stepStack = nil;
    NSTextField* stepBadge = nil;
    NSTextField* titleLabel = nil;
    NSTextField* subtitleLabel = nil;
    NSButton* backBtn = nil;
    NSButton* nextBtn = nil;
    NSButton* finishSettingsBtn = nil;

    // Step 2 live permission indicators
    NSTextField* screenStatusLbl = nil;
    NSTextField* axStatusLbl = nil;
    NSTextField* permSummaryLbl = nil;
    NSButton* relaunchBtn = nil;
    bool lastScreenGranted = false;
    bool lastAxGranted = false;

    // Step 3 live download & AI detect status
    NSTextField* dictStatusLbl = nil;
    NSTextField* aiStatusLbl = nil;
    NSSecureTextField* cloudKeyTf = nil;
    CloudApiMode cloudOfficialMode = CloudApiMode::GeminiOfficial;
    uint64_t cloudTestGen = 0;

    AppConfig draftCfg{};
    DictDownloader* dictDl = nullptr;
    ModelManager* modelMgr = nullptr;
    FinishCallback onFinish;
    std::function<void()> onPermissionsGranted;
    ProgressCallback onSaveProgress;
    std::function<void()> onClosed;
    bool open = false;
    int step = 0; // 0=Languages, 1=Permissions, 2=Dict&AI, 3=Ready
    std::shared_ptr<std::atomic<bool>> aliveToken = std::make_shared<std::atomic<bool>>(true);

    ~Impl() {
        aliveToken->store(false, std::memory_order_release);
        ++cloudTestGen;
        stopPermTimer();
        if (cloudKeyTf) cloudKeyTf.delegate = nil;
        if (window) {
            window.delegate = nil;
            [window orderOut:nil];
        }
        if (delegate) {
            [[NSNotificationCenter defaultCenter] removeObserver:delegate];
            delegate.owner = nullptr;
            delegate = nil;
        }
    }

    void persistDraftProgress() {
        draftCfg.onboardingStep = std::clamp(step, 0, 3);
        if (onSaveProgress) onSaveProgress(draftCfg);
    }

    void stopPermTimer() {
        if (permTimer) {
            [permTimer invalidate];
            permTimer = nil;
        }
    }

    void syncPermTimer() {
        if (!open || !window || window.isMiniaturized || [NSApp isHidden]) {
            stopPermTimer();
            return;
        }
        lastScreenGranted = MacScreenCapture::hasScreenCapturePermission();
        lastAxGranted = AXIsProcessTrusted() == true;
        if (lastScreenGranted && lastAxGranted) {
            stopPermTimer();
            return;
        }
        if (permTimer) return;
        Impl* self = this;
        permTimer = [NSTimer scheduledTimerWithTimeInterval:0.75 repeats:YES block:^(NSTimer* /*t*/) {
            self->pollPermissions();
        }];
        permTimer.tolerance = 0.25;
    }

    void pollPermissions() {
        bool sc = MacScreenCapture::hasScreenCapturePermission();
        bool ax = AXIsProcessTrusted() == true;
        bool newlyGranted = (!lastAxGranted && ax) || (!lastScreenGranted && sc);
        lastScreenGranted = sc;
        lastAxGranted = ax;
        if (newlyGranted && onPermissionsGranted) {
            onPermissionsGranted();
        }
        if (step == 1) updatePermLabels();
        if (sc && ax) stopPermTimer();
    }

    void updatePermLabels() {
        UiLang lang = resolveUiLanguage(draftCfg.uiLanguage);
        const bool scOk = MacScreenCapture::hasScreenCapturePermission();
        const bool axOk = AXIsProcessTrusted() == true;

        if (axStatusLbl) {
            axStatusLbl.stringValue = macui::nsFromUtf8(
                trUtf8(lang, axOk ? StrId::MacPermGranted : StrId::MacPermNotGranted));
            axStatusLbl.textColor = axOk ? [NSColor systemGreenColor] : [NSColor systemOrangeColor];
        }
        if (screenStatusLbl) {
            screenStatusLbl.stringValue = macui::nsFromUtf8(
                trUtf8(lang, scOk ? StrId::MacPermGranted : StrId::MacPermNotGranted));
            screenStatusLbl.textColor = scOk ? [NSColor systemGreenColor] : [NSColor systemOrangeColor];
        }
        if (permSummaryLbl) {
            if (axOk && scOk) {
                permSummaryLbl.stringValue = macui::nsFromUtf8(trUtf8(lang, StrId::MacPermAllReady));
                permSummaryLbl.textColor = [NSColor systemGreenColor];
            } else {
                permSummaryLbl.stringValue = macui::nsFromUtf8(trUtf8(lang, StrId::OnbMacRestartHint));
                permSummaryLbl.textColor = [NSColor secondaryLabelColor];
            }
        }
        if (relaunchBtn) {
            relaunchBtn.hidden = (axOk && scOk);
        }
    }

    void ensureWindow() {
        if (window) return;
        delegate = [[HoverDictOnboardingDelegate alloc] init];
        delegate.owner = this;

        NSRect frame = NSMakeRect(0, 0, 680, 650);
        window = [[HoverDictStandardWindow alloc] initWithContentRect:frame
                                                            styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                                       NSWindowStyleMaskFullSizeContentView)
                                                              backing:NSBackingStoreBuffered
                                                                defer:NO];
        window.titlebarAppearsTransparent = YES;
        window.titleVisibility = NSWindowTitleHidden;
        window.titlebarSeparatorStyle = NSTitlebarSeparatorStyleNone;
        window.movableByWindowBackground = YES;
        window.delegate = delegate;
        window.releasedWhenClosed = NO;
        [window center];
        NSNotificationCenter* nc = [NSNotificationCenter defaultCenter];
        [nc addObserver:delegate selector:@selector(applicationDidHide:) name:NSApplicationDidHideNotification object:NSApp];
        [nc addObserver:delegate selector:@selector(applicationDidUnhide:) name:NSApplicationDidUnhideNotification object:NSApp];

        macui::installWindowBackdrop(window, NSVisualEffectMaterialUnderWindowBackground);
        NSView* root = window.contentView;

        // Top-to-bottom AutoLayout root stack (macOS Setup Assistant proportions)
        NSStackView* outer = [[NSStackView alloc] init];
        outer.orientation = NSUserInterfaceLayoutOrientationVertical;
        outer.alignment = NSLayoutAttributeLeading;
        outer.spacing = 12.0;
        outer.edgeInsets = NSEdgeInsetsMake(40, 28, 16, 28);
        outer.translatesAutoresizingMaskIntoConstraints = NO;
        [root addSubview:outer];

        // Footer divider & control bar
        NSBox* sep = macui::makeHairlineSeparator();
        [root addSubview:sep];

        NSView* footer = [[NSView alloc] init];
        footer.translatesAutoresizingMaskIntoConstraints = NO;
        [root addSubview:footer];

        [NSLayoutConstraint activateConstraints:@[
            [outer.topAnchor constraintEqualToAnchor:root.topAnchor],
            [outer.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
            [outer.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],
            [outer.bottomAnchor constraintEqualToAnchor:sep.topAnchor],

            [sep.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:24.0],
            [sep.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-24.0],
            [sep.bottomAnchor constraintEqualToAnchor:footer.topAnchor],

            [footer.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
            [footer.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],
            [footer.bottomAnchor constraintEqualToAnchor:root.bottomAnchor],
            [footer.heightAnchor constraintEqualToConstant:60.0],
        ]];

        // Floating Liquid Glass step indicator capsule
        NSView* badgePill = macui::makeGlassSurface(
            NSMakeRect(0, 0, 200, 26), 13.0, /*interactive=*/false,
            [[NSColor controlAccentColor] colorWithAlphaComponent:0.12],
            NSVisualEffectMaterialHUDWindow);
        badgePill.translatesAutoresizingMaskIntoConstraints = NO;
        [badgePill.heightAnchor constraintEqualToConstant:26.0].active = YES;

        NSStackView* badgeStack = [[NSStackView alloc] init];
        badgeStack.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        badgeStack.alignment = NSLayoutAttributeCenterY;
        badgeStack.edgeInsets = NSEdgeInsetsMake(0, 12, 0, 12);

        stepBadge = [NSTextField labelWithString:@""];
        stepBadge.font = macui::uiFont(11.5, NSFontWeightSemibold);
        stepBadge.textColor = [NSColor controlAccentColor];
        [badgeStack addArrangedSubview:stepBadge];
        macui::attachContentToGlassSurface(badgePill, badgeStack, /*useAutoLayout=*/true);
        [outer addArrangedSubview:badgePill];

        // Header title & subtitle
        titleLabel = [NSTextField labelWithString:@""];
        titleLabel.font = macui::uiFont(22.0, NSFontWeightBold);
        titleLabel.textColor = [NSColor labelColor];
        [outer addArrangedSubview:titleLabel];

        subtitleLabel = [NSTextField wrappingLabelWithString:@""];
        subtitleLabel.font = macui::uiFont(12.5, NSFontWeightRegular);
        subtitleLabel.textColor = [NSColor secondaryLabelColor];
        [subtitleLabel setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
        [outer addArrangedSubview:subtitleLabel];
        [subtitleLabel.widthAnchor constraintEqualToAnchor:outer.widthAnchor constant:-56.0].active = YES;
        [outer setCustomSpacing:16.0 afterView:subtitleLabel];

        // Dynamic step content container (hugs intrinsic card height while bottomSpacer absorbs vertical slack)
        stepStack = [[NSStackView alloc] init];
        stepStack.orientation = NSUserInterfaceLayoutOrientationVertical;
        stepStack.alignment = NSLayoutAttributeLeading;
        stepStack.spacing = 12.0;
        stepStack.translatesAutoresizingMaskIntoConstraints = NO;
        [stepStack setContentHuggingPriority:NSLayoutPriorityDefaultHigh
                              forOrientation:NSLayoutConstraintOrientationVertical];
        [outer addArrangedSubview:stepStack];
        [stepStack.widthAnchor constraintEqualToAnchor:outer.widthAnchor constant:-56.0].active = YES;
        [outer setCustomSpacing:0.0 afterView:stepStack];

        NSView* bottomSpacer = [[NSView alloc] init];
        bottomSpacer.translatesAutoresizingMaskIntoConstraints = NO;
        [bottomSpacer setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationVertical];
        [bottomSpacer setContentCompressionResistancePriority:1 forOrientation:NSLayoutConstraintOrientationVertical];
        [outer addArrangedSubview:bottomSpacer];

        // Footer capsule glass/primary navigation buttons
        backBtn = [NSButton buttonWithTitle:@"" target:delegate action:@selector(onBack:)];
        backBtn.controlSize = NSControlSizeLarge;
        macui::styleGlassButton(backBtn, true);
        backBtn.translatesAutoresizingMaskIntoConstraints = NO;
        [footer addSubview:backBtn];

        NSStackView* rightBtns = [[NSStackView alloc] init];
        rightBtns.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        rightBtns.alignment = NSLayoutAttributeCenterY;
        rightBtns.spacing = 10.0;
        rightBtns.translatesAutoresizingMaskIntoConstraints = NO;

        finishSettingsBtn = [NSButton buttonWithTitle:@"" target:delegate action:@selector(onFinishOpenSettings:)];
        finishSettingsBtn.controlSize = NSControlSizeLarge;
        macui::styleGlassButton(finishSettingsBtn, true);
        finishSettingsBtn.hidden = YES;

        nextBtn = [NSButton buttonWithTitle:@"" target:delegate action:@selector(onNext:)];
        nextBtn.controlSize = NSControlSizeLarge;
        macui::stylePrimaryButton(nextBtn);
        nextBtn.keyEquivalent = @"\r";

        [rightBtns addArrangedSubview:finishSettingsBtn];
        [rightBtns addArrangedSubview:nextBtn];
        NSView* rightContainer = macui::makeGlassContainer(10.0, rightBtns);
        [footer addSubview:rightContainer];

        [NSLayoutConstraint activateConstraints:@[
            [backBtn.centerYAnchor constraintEqualToAnchor:footer.centerYAnchor],
            [backBtn.leadingAnchor constraintEqualToAnchor:footer.leadingAnchor constant:28.0],
            [rightContainer.centerYAnchor constraintEqualToAnchor:footer.centerYAnchor],
            [rightContainer.trailingAnchor constraintEqualToAnchor:footer.trailingAnchor constant:-28.0],
        ]];
    }

    NSStackView* addCard(CGFloat spacing = 8.0, NSEdgeInsets insets = NSEdgeInsetsMake(12, 16, 12, 16)) {
        NSBox* box = macui::makeGroupedCardBox(14.0);
        NSStackView* inner = [[NSStackView alloc] init];
        inner.orientation = NSUserInterfaceLayoutOrientationVertical;
        inner.alignment = NSLayoutAttributeLeading;
        inner.spacing = spacing;
        inner.edgeInsets = insets;
        inner.translatesAutoresizingMaskIntoConstraints = NO;
        [box.contentView addSubview:inner];
        [NSLayoutConstraint activateConstraints:@[
            [inner.topAnchor constraintEqualToAnchor:box.contentView.topAnchor],
            [inner.bottomAnchor constraintEqualToAnchor:box.contentView.bottomAnchor],
            [inner.leadingAnchor constraintEqualToAnchor:box.contentView.leadingAnchor],
            [inner.trailingAnchor constraintEqualToAnchor:box.contentView.trailingAnchor],
        ]];
        [stepStack addArrangedSubview:box];
        [box.widthAnchor constraintEqualToAnchor:stepStack.widthAnchor].active = YES;
        return inner;
    }

    void pinCardChild(NSStackView* cardStack, NSView* child) {
        child.translatesAutoresizingMaskIntoConstraints = NO;
        [cardStack addArrangedSubview:child];
        [child.leadingAnchor constraintEqualToAnchor:cardStack.leadingAnchor constant:cardStack.edgeInsets.left].active = YES;
        [child.trailingAnchor constraintEqualToAnchor:cardStack.trailingAnchor constant:-cardStack.edgeInsets.right].active = YES;
    }

    void clearStepView() {
        ++cloudTestGen;
        if (cloudKeyTf) cloudKeyTf.delegate = nil;
        screenStatusLbl = nil;
        axStatusLbl = nil;
        permSummaryLbl = nil;
        relaunchBtn = nil;
        dictStatusLbl = nil;
        aiStatusLbl = nil;
        cloudKeyTf = nil;
        for (NSView* v in [stepStack.arrangedSubviews copy]) {
            [stepStack removeArrangedSubview:v];
            [v removeFromSuperview];
        }
    }

    void rebuildStep() {
        clearStepView();
        UiLang lang = resolveUiLanguage(draftCfg.uiLanguage);

        if (window) {
            window.title = macui::nsFromUtf8(trUtf8(lang, StrId::OnbWindowTitle));
            macui::applyWindowAppearanceForTheme(window, draftCfg.theme);
        }
        backBtn.title = macui::nsFromUtf8(trUtf8(lang, StrId::Back));
        finishSettingsBtn.title = macui::nsFromUtf8(trUtf8(lang, StrId::OnbBtnOpenSettings));
        backBtn.hidden = (step == 0);
        finishSettingsBtn.hidden = (step != 3);
        if (step == 3) {
            nextBtn.title = macui::nsFromUtf8(trUtf8(lang, StrId::OnbBtnStart));
            nextBtn.action = @selector(onFinish:);
        } else {
            nextBtn.title = macui::nsFromUtf8(trUtf8(lang, StrId::Next));
            nextBtn.action = @selector(onNext:);
        }

        if (step == 0) buildStepLanguages(lang);
        else if (step == 1) buildStepPermissions(lang);
        else if (step == 2) buildStepDictAndAi(lang);
        else buildStepReady(lang);
    }

    // Step 1: Languages
    void buildStepLanguages(UiLang lang) {
        stepBadge.stringValue = macui::nsFromUtf8(
            trFmtUtf8(lang, StrId::OnbStepBadgeFmt, "1", trUtf8(lang, StrId::OnbStep1Name)));
        titleLabel.stringValue = macui::nsFromUtf8(trUtf8(lang, StrId::OnbStep1Title));
        subtitleLabel.stringValue = macui::nsFromUtf8(trUtf8(lang, StrId::OnbStep1Sub));

        // Card 1: Interface & Target language selectors
        NSStackView* langCard = addCard(0.0, NSEdgeInsetsMake(0, 0, 0, 0));

        auto addPickerRow = [&](const std::string& label, NSPopUpButton* pop, bool divider) {
            if (divider) {
                NSView* dHolder = [[NSView alloc] init];
                dHolder.translatesAutoresizingMaskIntoConstraints = NO;
                NSBox* l = macui::makeHairlineSeparator();
                [dHolder addSubview:l];
                [NSLayoutConstraint activateConstraints:@[
                    [l.topAnchor constraintEqualToAnchor:dHolder.topAnchor],
                    [l.bottomAnchor constraintEqualToAnchor:dHolder.bottomAnchor],
                    [l.leadingAnchor constraintEqualToAnchor:dHolder.leadingAnchor constant:16.0],
                    [l.trailingAnchor constraintEqualToAnchor:dHolder.trailingAnchor constant:-16.0],
                ]];
                [langCard addArrangedSubview:dHolder];
                [dHolder.widthAnchor constraintEqualToAnchor:langCard.widthAnchor].active = YES;
            }
            NSStackView* r = [[NSStackView alloc] init];
            r.orientation = NSUserInterfaceLayoutOrientationHorizontal;
            r.alignment = NSLayoutAttributeCenterY;
            r.spacing = 12.0;
            r.edgeInsets = NSEdgeInsetsMake(10, 16, 10, 16);
            NSTextField* lbl = [NSTextField labelWithString:macui::nsFromUtf8(label)];
            lbl.font = macui::uiFont(13.0, NSFontWeightMedium);
            [lbl setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
            [pop.widthAnchor constraintEqualToConstant:260.0].active = YES;
            [r addArrangedSubview:lbl];
            [r addArrangedSubview:pop];
            [langCard addArrangedSubview:r];
            [r.widthAnchor constraintEqualToAnchor:langCard.widthAnchor].active = YES;
        };

        NSPopUpButton* uiPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
        const auto& uiPresets = uiLanguagePresets();
        int selUi = 0;
        for (size_t i = 0; i < uiPresets.size(); ++i) {
            std::string lbl = (i == 0) ? wideToUtf8(localizedUiLangAutoLabel(lang)) : wideToUtf8(uiPresets[i].nativeLabel);
            [uiPop addItemWithTitle:macui::nsFromUtf8(lbl)];
            if (draftCfg.uiLanguage == uiPresets[i].code) selUi = static_cast<int>(i);
        }
        [uiPop selectItemAtIndex:selUi];
        uiPop.target = delegate;
        uiPop.action = @selector(onUiLangChanged:);
        addPickerRow(trUtf8(lang, StrId::SetLblUiLanguage), uiPop, false);

        NSPopUpButton* tgtPop = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
        const auto& tPresets = targetLanguagePresets();
        int selT = 0;
        for (size_t i = 0; i < tPresets.size(); ++i) {
            [tgtPop addItemWithTitle:macui::nsFromUtf8(wideToUtf8(tPresets[i].label))];
            if (draftCfg.targetLanguage == tPresets[i].value) selT = static_cast<int>(i);
        }
        [tgtPop selectItemAtIndex:selT];
        tgtPop.target = delegate;
        tgtPop.action = @selector(onTargetLangChanged:);
        addPickerRow(trUtf8(lang, StrId::OnbStep1TargetLbl), tgtPop, true);

        // Card 2: Reading / Lookup Languages Grid
        NSStackView* srcCard = addCard(8.0, NSEdgeInsetsMake(14, 16, 14, 16));
        NSTextField* srcLbl = [NSTextField labelWithString:macui::nsFromUtf8(trUtf8(lang, StrId::OnbStep1SourceLbl))];
        srcLbl.font = macui::uiFont(13.0, NSFontWeightSemibold);
        [srcCard addArrangedSubview:srcLbl];

        NSTextField* srcHint = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(trUtf8(lang, StrId::OnbStep1SourceHint))];
        srcHint.font = macui::uiFont(11.5, NSFontWeightRegular);
        srcHint.textColor = [NSColor secondaryLabelColor];
        [srcHint setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
        pinCardChild(srcCard, srcHint);

        const auto& srcPresets = sourceLanguagePresets();
        NSMutableArray<NSArray<NSView*>*>* gridRows = [NSMutableArray array];
        for (size_t r = 0; r < srcPresets.size(); r += 4) {
            NSMutableArray<NSView*>* cells = [NSMutableArray array];
            for (size_t c = 0; c < 4; ++c) {
                size_t idx = r + c;
                if (idx < srcPresets.size()) {
                    NSButton* cb = [NSButton checkboxWithTitle:macui::nsFromUtf8(wideToUtf8(srcPresets[idx].nativeLabel))
                                                        target:delegate action:@selector(onSourceLangToggled:)];
                    cb.tag = static_cast<NSInteger>(idx);
                    bool checked = std::find(draftCfg.sourceLanguages.begin(), draftCfg.sourceLanguages.end(),
                                             std::string(srcPresets[idx].code)) != draftCfg.sourceLanguages.end();
                    cb.state = checked ? NSControlStateValueOn : NSControlStateValueOff;
                    [cells addObject:cb];
                } else {
                    [cells addObject:[NSGridCell emptyContentView]];
                }
            }
            [gridRows addObject:cells];
        }
        NSGridView* grid = [NSGridView gridViewWithViews:gridRows];
        grid.rowSpacing = 8.0;
        grid.columnSpacing = 12.0;
        grid.xPlacement = NSGridCellPlacementLeading;
        grid.yPlacement = NSGridCellPlacementCenter;
        [grid setContentHuggingPriority:NSLayoutPriorityRequired
                         forOrientation:NSLayoutConstraintOrientationVertical];
        for (NSInteger c = 0; c < grid.numberOfColumns; ++c) {
            [grid columnAtIndex:c].width = 136.0;
        }
        [srcCard addArrangedSubview:grid];
    }

    // Step 2: Zero-Confusion 2-Permission Guide
    void buildStepPermissions(UiLang lang) {
        stepBadge.stringValue = macui::nsFromUtf8(
            trFmtUtf8(lang, StrId::OnbStepBadgeFmt, "2", trUtf8(lang, StrId::OnbMacStep2Name)));
        titleLabel.stringValue = macui::nsFromUtf8(trUtf8(lang, StrId::OnbMacStep2Title));
        subtitleLabel.stringValue = macui::nsFromUtf8(trUtf8(lang, StrId::OnbMacStep2Sub));

        auto buildPermCard = [&](NSString* sym, NSColor* tint, StrId titleId, StrId descId,
                                 SEL reqSel, SEL openSel) -> NSTextField* {
            NSStackView* c = addCard(8.0, NSEdgeInsetsMake(12, 16, 12, 16));
            NSStackView* hdr = [[NSStackView alloc] init];
            hdr.orientation = NSUserInterfaceLayoutOrientationHorizontal;
            hdr.alignment = NSLayoutAttributeCenterY;
            hdr.spacing = 10.0;
            [hdr addArrangedSubview:macui::makeSymbolBadge(sym, tint, 26.0)];

            NSTextField* t = [NSTextField labelWithString:macui::nsFromUtf8(trUtf8(lang, titleId))];
            t.font = macui::uiFont(13.5, NSFontWeightSemibold);
            [t setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
            [hdr addArrangedSubview:t];

            NSTextField* statusLbl = [NSTextField labelWithString:@""];
            statusLbl.font = macui::uiFont(12.0, NSFontWeightSemibold);
            [hdr addArrangedSubview:statusLbl];
            pinCardChild(c, hdr);

            NSTextField* d = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(trUtf8(lang, descId))];
            d.font = macui::uiFont(12.0, NSFontWeightRegular);
            d.textColor = [NSColor secondaryLabelColor];
            [d setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
            pinCardChild(c, d);

            NSStackView* actions = [[NSStackView alloc] init];
            actions.orientation = NSUserInterfaceLayoutOrientationHorizontal;
            actions.spacing = 8.0;
            NSView* sp = [[NSView alloc] init];
            [sp setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
            NSButton* reqBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::OnbMacBtnRequest))
                                                  target:delegate action:reqSel];
            macui::styleGlassButton(reqBtn, true);
            NSButton* openBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::OnbMacBtnOpenSettings))
                                                   target:delegate action:openSel];
            macui::styleGlassButton(openBtn, true);
            [actions addArrangedSubview:sp];
            [actions addArrangedSubview:reqBtn];
            [actions addArrangedSubview:openBtn];
            pinCardChild(c, macui::makeGlassContainer(8.0, actions));
            return statusLbl;
        };

        axStatusLbl = buildPermCard(@"accessibility", [NSColor systemBlueColor],
                                    StrId::OnbMacCardAxTitle, StrId::OnbMacCardAxDesc,
                                    @selector(onRequestAxPerm:), @selector(onOpenAxSettings:));
        screenStatusLbl = buildPermCard(@"rectangle.dashed.badge.record", [NSColor systemPurpleColor],
                                        StrId::OnbMacCardScTitle, StrId::OnbMacCardScDesc,
                                        @selector(onRequestScreenPerm:), @selector(onOpenScreenSettings:));

        // Bottom relaunch helper row
        NSStackView* relaunchRow = [[NSStackView alloc] init];
        relaunchRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        relaunchRow.alignment = NSLayoutAttributeCenterY;
        relaunchRow.spacing = 12.0;

        permSummaryLbl = [NSTextField wrappingLabelWithString:@""];
        permSummaryLbl.font = macui::uiFont(11.8, NSFontWeightMedium);
        [permSummaryLbl setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
        [permSummaryLbl setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];

        relaunchBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::OnbMacBtnRelaunch))
                                         target:delegate action:@selector(onRelaunchApp:)];
        macui::styleGlassButton(relaunchBtn, true);

        [relaunchRow addArrangedSubview:permSummaryLbl];
        [relaunchRow addArrangedSubview:relaunchBtn];
        [stepStack addArrangedSubview:relaunchRow];
        [relaunchRow.widthAnchor constraintEqualToAnchor:stepStack.widthAnchor].active = YES;

        updatePermLabels();
    }

    // Step 3: Dictionaries & AI Engine
    void buildStepDictAndAi(UiLang lang) {
        stepBadge.stringValue = macui::nsFromUtf8(
            trFmtUtf8(lang, StrId::OnbStepBadgeFmt, "3", trUtf8(lang, StrId::OnbStep3Name)));
        titleLabel.stringValue = macui::nsFromUtf8(trUtf8(lang, StrId::OnbMacStep3Title));
        subtitleLabel.stringValue = macui::nsFromUtf8(trUtf8(lang, StrId::OnbMacStep3Sub));

        // Dictionary Card
        NSStackView* dictCard = addCard(8.0, NSEdgeInsetsMake(12, 16, 12, 16));
        NSStackView* dictHdr = [[NSStackView alloc] init];
        dictHdr.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        dictHdr.alignment = NSLayoutAttributeCenterY;
        dictHdr.spacing = 10.0;
        [dictHdr addArrangedSubview:macui::makeSymbolBadge(@"books.vertical", [NSColor systemTealColor], 26.0)];
        NSTextField* dictTitle = [NSTextField labelWithString:macui::nsFromUtf8(trUtf8(lang, StrId::OnbStep2RecommendedTitle))];
        dictTitle.font = macui::uiFont(13.5, NSFontWeightSemibold);
        [dictHdr addArrangedSubview:dictTitle];
        pinCardChild(dictCard, dictHdr);

        NSTextField* sysLbl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(trUtf8(lang, StrId::OnbMacSysDictReady))];
        sysLbl.font = macui::uiFont(12.0, NSFontWeightMedium);
        sysLbl.textColor = [NSColor systemGreenColor];
        pinCardChild(dictCard, sysLbl);

        auto recIds = recommendedDictIdsForConfig(draftCfg.sourceLanguages, draftCfg.targetLanguage);
        const OfficialDictSpec* rec = !recIds.empty() ? findOfficialDictById(recIds[0]) : nullptr;
        if (!rec && !getOfficialDictCatalog().empty()) rec = &getOfficialDictCatalog()[0];

        std::string dictDesc = rec
            ? (rec->displayName + " (" + rec->approxEntriesLabel + " · " + formatBytesHuman(rec->approxDownloadBytes) + ") — " + rec->summary)
            : std::string(trUtf8(lang, StrId::OnbStep2NoDictTip));
        NSTextField* dlDesc = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(dictDesc)];
        dlDesc.font = macui::uiFont(11.8, NSFontWeightRegular);
        dlDesc.textColor = [NSColor secondaryLabelColor];
        [dlDesc setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
        pinCardChild(dictCard, dlDesc);

        NSStackView* dictFoot = [[NSStackView alloc] init];
        dictFoot.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        dictFoot.alignment = NSLayoutAttributeCenterY;
        dictFoot.spacing = 10.0;

        dictStatusLbl = [NSTextField labelWithString:@""];
        dictStatusLbl.font = macui::uiFont(12.0, NSFontWeightMedium);
        dictStatusLbl.textColor = [NSColor secondaryLabelColor];
        dictStatusLbl.lineBreakMode = NSLineBreakByTruncatingMiddle;
        [dictStatusLbl setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
        [dictStatusLbl setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
        [dictFoot addArrangedSubview:dictStatusLbl];

        if (rec && dictDl) {
            std::string existing = dictDl->findInstalledPath(*rec);
            NSButton* dlBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(
                                    trUtf8(lang, existing.empty() ? StrId::Download : StrId::SetDictInstalledBadge))
                                                 target:delegate action:@selector(onDownloadDict:)];
            macui::styleGlassButton(dlBtn, true);
            dlBtn.enabled = existing.empty() && !dictDl->isDownloading();
            if (!existing.empty()) {
                dlBtn.contentTintColor = [NSColor systemGreenColor];
                dictStatusLbl.stringValue = macui::nsFromUtf8(
                    std::string(trUtf8(lang, StrId::SetDictInstalledBadge)) + "  " + existing);
                if (std::find(draftCfg.dictionaries.begin(), draftCfg.dictionaries.end(), existing) == draftCfg.dictionaries.end()) {
                    draftCfg.dictionaries.push_back(existing);
                }
            }
            [dictFoot addArrangedSubview:dlBtn];
        }
        pinCardChild(dictCard, dictFoot);

        // AI Engine Quick Card (inline Official Gemini / OpenAI key setup + local options)
        NSStackView* aiCard = addCard(8.0, NSEdgeInsetsMake(12, 16, 12, 16));
        NSStackView* aiHdr = [[NSStackView alloc] init];
        aiHdr.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        aiHdr.alignment = NSLayoutAttributeCenterY;
        aiHdr.spacing = 10.0;
        [aiHdr addArrangedSubview:macui::makeSymbolBadge(@"sparkles", [NSColor systemIndigoColor], 26.0)];
        NSTextField* aiTitle = [NSTextField labelWithString:macui::nsFromUtf8(trUtf8(lang, StrId::OnbCloudCardTitle))];
        aiTitle.font = macui::uiFont(13.5, NSFontWeightSemibold);
        [aiTitle setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
        [aiHdr addArrangedSubview:aiTitle];

        NSSegmentedControl* cloudSeg = [NSSegmentedControl segmentedControlWithLabels:@[
            macui::nsFromUtf8(trUtf8(lang, StrId::SetCloudModeGemini)),
            macui::nsFromUtf8(trUtf8(lang, StrId::SetCloudModeBailian)),
            macui::nsFromUtf8(trUtf8(lang, StrId::SetCloudModeOpenAi))
        ] trackingMode:NSSegmentSwitchTrackingSelectOne target:delegate action:@selector(onCloudOfficialModeChanged:)];
        cloudSeg.selectedSegment = (cloudOfficialMode == CloudApiMode::GeminiOfficial) ? 0
                                 : ((cloudOfficialMode == CloudApiMode::BailianOfficial) ? 1 : 2);
        [aiHdr addArrangedSubview:cloudSeg];
        pinCardChild(aiCard, aiHdr);

        NSStackView* keyRow = [[NSStackView alloc] init];
        keyRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        keyRow.alignment = NSLayoutAttributeCenterY;
        keyRow.spacing = 8.0;

        cloudKeyTf = [[NSSecureTextField alloc] initWithFrame:NSZeroRect];
        cloudKeyTf.placeholderString = macui::nsFromUtf8(
            trUtf8(lang, settings_ui::onboardingCloudKeyCueId(cloudOfficialMode)));
        const std::string savedModeKey = cloudApiKeyForMode(draftCfg.ai, cloudOfficialMode);
        if (!savedModeKey.empty()) {
            cloudKeyTf.stringValue = macui::nsFromUtf8(savedModeKey);
        }
        cloudKeyTf.delegate = delegate;
        [cloudKeyTf setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
        [keyRow addArrangedSubview:cloudKeyTf];

        NSButton* testKeyBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetBtnTestConn))
                                                  target:delegate action:@selector(onTestCloudKey:)];
        macui::styleGlassButton(testKeyBtn, true);
        [keyRow addArrangedSubview:testKeyBtn];
        pinCardChild(aiCard, keyRow);

        NSTextField* aiDesc = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(
            trUtf8(lang, settings_ui::officialCloudDescId(cloudOfficialMode)))];
        aiDesc.font = macui::uiFont(11.5, NSFontWeightRegular);
        aiDesc.textColor = [NSColor secondaryLabelColor];
        [aiDesc setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
        pinCardChild(aiCard, aiDesc);

        aiStatusLbl = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(
            trFmtUtf8(lang, StrId::OnbMacStep3ModeFmt, localizedAiModeLabel(lang, draftCfg)))];
        aiStatusLbl.font = macui::uiFont(12.0, NSFontWeightMedium);
        aiStatusLbl.textColor = [NSColor controlAccentColor];
        [aiStatusLbl setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
        pinCardChild(aiCard, aiStatusLbl);

        NSStackView* aiBtns = [[NSStackView alloc] init];
        aiBtns.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        aiBtns.spacing = 8.0;
        NSButton* detectBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetBtnAutoDetect))
                                                 target:delegate action:@selector(onAutoDetectOllama:)];
        macui::styleGlassButton(detectBtn, true);
        NSButton* dlModelBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::OnbMacBtnDownloadQwen))
                                                  target:delegate action:@selector(onDownloadModel:)];
        macui::styleGlassButton(dlModelBtn, true);
        NSButton* offBtn = [NSButton buttonWithTitle:macui::nsFromUtf8(trUtf8(lang, StrId::SetProvOffTitle))
                                              target:delegate action:@selector(onChooseOfflineOnly:)];
        macui::styleGlassButton(offBtn, true);
        [aiBtns addArrangedSubview:detectBtn];
        [aiBtns addArrangedSubview:dlModelBtn];
        [aiBtns addArrangedSubview:offBtn];
        pinCardChild(aiCard, macui::makeGlassContainer(8.0, aiBtns));
    }

    // Step 4: Ready
    void buildStepReady(UiLang lang) {
        stepBadge.stringValue = macui::nsFromUtf8(
            trFmtUtf8(lang, StrId::OnbStepBadgeFmt, "4", trUtf8(lang, StrId::OnbStep4Name)));
        titleLabel.stringValue = macui::nsFromUtf8(trUtf8(lang, StrId::OnbStep4Title));
        subtitleLabel.stringValue = macui::nsFromUtf8(trUtf8(lang, StrId::OnbMacStep4Sub));

        std::string sc = macui::formatMacShortcut(draftCfg.shortcutVks);
        std::string dragSc = macui::formatMacShortcut(draftCfg.paragraphDragVks);
        std::string snipSc = macui::formatMacShortcut(draftCfg.paragraphShortcutVks);

        struct TipRow {
            NSString* symbol;
            NSColor* tint;
            std::string title;
            std::string body;
        };
        const auto tpCaps = platform::detectTouchpadCapabilities();
        const bool touchpadActive = tpCaps.hasTouchpad &&
            parseTouchpadLookupMode(draftCfg.trackpadLookupGesture) != TouchpadLookupMode::Off;
        std::vector<TipRow> tips = {
            { @"hand.tap", [NSColor systemBlueColor],
              touchpadActive ? trFmtUtf8(lang, StrId::OnbMacTip1TitleFmt, sc, std::to_string(draftCfg.holdMs))
                             : std::string(trUtf8(lang, StrId::OnbTip1Title)),
              touchpadActive ? std::string(trUtf8(lang, StrId::OnbMacTip1Body))
                             : trFmtUtf8(lang, StrId::OnbTip1BodyFmt, sc, std::to_string(draftCfg.holdMs)) },
            { @"viewfinder", [NSColor systemPurpleColor],
              tpCaps.hasTouchpad ? trFmtUtf8(lang, StrId::OnbMacTip2TitleFmt, dragSc, snipSc)
                                 : std::string(trUtf8(lang, StrId::MainSnipRegion)),
              tpCaps.hasTouchpad ? std::string(trUtf8(lang, StrId::OnbMacTip2Body))
                                 : trFmtUtf8(lang, StrId::MainSandboxSnipFmt, dragSc, snipSc) },
            { @"menubar.rectangle", [NSColor systemTealColor],
              trUtf8(lang, StrId::OnbMacTip3Title),
              trUtf8(lang, StrId::OnbMacTip3Body) }
        };

        for (const auto& t : tips) {
            NSStackView* card = addCard(0.0, NSEdgeInsetsMake(12, 16, 12, 16));
            NSStackView* row = [[NSStackView alloc] init];
            row.orientation = NSUserInterfaceLayoutOrientationHorizontal;
            row.alignment = NSLayoutAttributeCenterY;
            row.spacing = 14.0;
            [row addArrangedSubview:macui::makeSymbolBadge(t.symbol, t.tint, 34.0)];

            NSStackView* col = [[NSStackView alloc] init];
            col.orientation = NSUserInterfaceLayoutOrientationVertical;
            col.alignment = NSLayoutAttributeLeading;
            col.spacing = 3.0;
            [col setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];

            NSTextField* h = [NSTextField labelWithString:macui::nsFromUtf8(t.title)];
            h.font = macui::uiFont(13.5, NSFontWeightSemibold);
            [col addArrangedSubview:h];

            NSTextField* b = [NSTextField wrappingLabelWithString:macui::nsFromUtf8(t.body)];
            b.font = macui::uiFont(12.0, NSFontWeightRegular);
            b.textColor = [NSColor secondaryLabelColor];
            [b setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
            [col addArrangedSubview:b];

            [row addArrangedSubview:col];
            pinCardChild(card, row);
        }
    }

    void relaunchSelf() {
        persistDraftProgress();
        NSString* bundlePath = [[NSBundle mainBundle] bundlePath];
        if (!bundlePath || bundlePath.length == 0) return;

        NSString* escaped = [bundlePath stringByReplacingOccurrencesOfString:@"'" withString:@"'\\''"];
        NSString* cmd = [NSString stringWithFormat:@"sleep 0.35; open -n '%@'", escaped];

        NSTask* task = [[NSTask alloc] init];
        task.executableURL = [NSURL fileURLWithPath:@"/bin/sh"];
        task.arguments = @[ @"-c", cmd ];
        NSError* err = nil;
        [task launchAndReturnError:&err];
        [NSApp terminate:nil];
    }

    void complete(bool openSettingsAfter) {
        draftCfg.onboardingCompleted = true;
        draftCfg.onboardingStep = 0;
        open = false;
        stopPermTimer();
        if (window) {
            [window makeFirstResponder:nil];
            [window orderOut:nil];
        }
        if (onFinish) onFinish(draftCfg, openSettingsAfter);
        if (onClosed) onClosed();
    }
};

} // namespace hoverdict

@implementation HoverDictOnboardingDelegate

- (void)onBack:(id)sender {
    (void)sender;
    if (!self.owner || self.owner->step <= 0) return;
    self.owner->step--;
    self.owner->persistDraftProgress();
    self.owner->rebuildStep();
}

- (void)onNext:(id)sender {
    (void)sender;
    if (!self.owner || self.owner->step >= 3) return;
    self.owner->step++;
    self.owner->persistDraftProgress();
    self.owner->rebuildStep();
}

- (void)onFinish:(id)sender {
    (void)sender;
    if (self.owner) self.owner->complete(false);
}

- (void)onFinishOpenSettings:(id)sender {
    (void)sender;
    if (self.owner) self.owner->complete(true);
}

- (void)onUiLangChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSPopUpButton class]]) return;
    NSInteger idx = [(NSPopUpButton*)sender indexOfSelectedItem];
    const auto& presets = hoverdict::uiLanguagePresets();
    if (idx >= 0 && static_cast<size_t>(idx) < presets.size()) {
        self.owner->draftCfg.uiLanguage = presets[static_cast<size_t>(idx)].code;
        self.owner->persistDraftProgress();
        self.owner->rebuildStep();
    }
}

- (void)onTargetLangChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSPopUpButton class]]) return;
    NSInteger idx = [(NSPopUpButton*)sender indexOfSelectedItem];
    const auto& presets = hoverdict::targetLanguagePresets();
    if (idx >= 0 && static_cast<size_t>(idx) < presets.size()) {
        self.owner->draftCfg.targetLanguage = presets[static_cast<size_t>(idx)].value;
        self.owner->persistDraftProgress();
    }
}

- (void)onSourceLangToggled:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSButton class]]) return;
    NSButton* cb = (NSButton*)sender;
    const auto& presets = hoverdict::sourceLanguagePresets();
    if (cb.tag < 0 || static_cast<size_t>(cb.tag) >= presets.size()) return;
    std::string code = presets[static_cast<size_t>(cb.tag)].code;
    auto& list = self.owner->draftCfg.sourceLanguages;
    if (cb.state == NSControlStateValueOn) {
        if (std::find(list.begin(), list.end(), code) == list.end()) list.push_back(code);
    } else {
        list.erase(std::remove(list.begin(), list.end(), code), list.end());
        if (list.empty()) {
            list.push_back("en");
            self.owner->rebuildStep();
        }
    }
    self.owner->persistDraftProgress();
}

- (void)onRequestScreenPerm:(id)sender {
    (void)sender;
    if (self.owner) self.owner->persistDraftProgress();
    hoverdict::MacScreenCapture::requestScreenCapturePermission();
    if (self.owner) self.owner->pollPermissions();
}

- (void)onOpenScreenSettings:(id)sender {
    (void)sender;
    if (self.owner) self.owner->persistDraftProgress();
    NSURL* u = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture"];
    if (u) [[NSWorkspace sharedWorkspace] openURL:u];
}

- (void)onRequestAxPerm:(id)sender {
    (void)sender;
    if (self.owner) self.owner->persistDraftProgress();
    NSDictionary* opts = @{ (__bridge NSString*)kAXTrustedCheckOptionPrompt : @YES };
    AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)opts);
    if (self.owner) self.owner->pollPermissions();
}

- (void)onOpenAxSettings:(id)sender {
    (void)sender;
    if (self.owner) self.owner->persistDraftProgress();
    NSURL* u = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"];
    if (u) [[NSWorkspace sharedWorkspace] openURL:u];
}

- (void)onRelaunchApp:(id)sender {
    (void)sender;
    if (self.owner) self.owner->relaunchSelf();
}

- (void)onDownloadDict:(id)sender {
    if (!self.owner || !self.owner->dictDl) return;
    auto recIds = hoverdict::recommendedDictIdsForConfig(self.owner->draftCfg.sourceLanguages,
                                                         self.owner->draftCfg.targetLanguage);
    const hoverdict::OfficialDictSpec* rec = !recIds.empty() ? hoverdict::findOfficialDictById(recIds[0]) : nullptr;
    if (!rec && !hoverdict::getOfficialDictCatalog().empty()) rec = &hoverdict::getOfficialDictCatalog()[0];
    if (!rec) return;

    if ([sender isKindOfClass:[NSButton class]]) [(NSButton*)sender setEnabled:NO];
    auto token = self.owner->aliveToken;
    auto* owner = self.owner;
    owner->dictDl->startDownload(*rec, [owner, token](const hoverdict::DictDownloadSnapshot& snap) {
        hoverdict::DictDownloadSnapshot copy = snap;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!token->load(std::memory_order_acquire) || !owner->dictStatusLbl) return;
            hoverdict::UiLang lang = hoverdict::resolveUiLanguage(owner->draftCfg.uiLanguage);
            if (copy.active) {
                int pct = copy.totalBytes > 0 ? static_cast<int>((copy.downloadedBytes * 100ULL) / copy.totalBytes) : 0;
                owner->dictStatusLbl.stringValue = hoverdict::macui::nsFromUtf8(
                    hoverdict::trFmtUtf8(lang, hoverdict::StrId::SetFooterDownloadingFmt, copy.displayName, std::to_string(pct)));
            } else if (copy.finished && copy.ok) {
                owner->dictStatusLbl.stringValue = hoverdict::macui::nsFromUtf8(
                    std::string(hoverdict::trUtf8(lang, hoverdict::StrId::SetDictInstalledBadge)) + "  " + copy.installedPath);
                if (!copy.installedPath.empty() &&
                    std::find(owner->draftCfg.dictionaries.begin(), owner->draftCfg.dictionaries.end(), copy.installedPath) ==
                        owner->draftCfg.dictionaries.end()) {
                    owner->draftCfg.dictionaries.push_back(copy.installedPath);
                }
                owner->persistDraftProgress();
            } else if (copy.finished) {
                owner->dictStatusLbl.stringValue = hoverdict::macui::nsFromUtf8(
                    hoverdict::trFmtUtf8(lang, hoverdict::StrId::SetFooterDownloadFailedFmt, copy.error));
            }
        });
    });
}

- (void)onDownloadModel:(id)sender {
    (void)sender;
    if (!self.owner || !self.owner->modelMgr) return;
    ++self.owner->cloudTestGen;
    const auto* spec = hoverdict::findOfficialModelById("qwen3-vl-4b");
    if (!spec && !hoverdict::getOfficialModelCatalog().empty()) spec = &hoverdict::getOfficialModelCatalog()[0];
    if (!spec) return;

    auto token = self.owner->aliveToken;
    auto* owner = self.owner;
    owner->modelMgr->startDownloadOfficial(*spec, owner->draftCfg.ai.hfMirrorUrl, owner->draftCfg.ai.hfToken,
        [owner, token](const hoverdict::DownloadStateSnapshot& snap) {
            hoverdict::DownloadStateSnapshot copy = snap;
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!token->load(std::memory_order_acquire) || !owner->aiStatusLbl) return;
                hoverdict::UiLang lang = hoverdict::resolveUiLanguage(owner->draftCfg.uiLanguage);
                if (copy.active) {
                    int pct = copy.totalBytes > 0 ? static_cast<int>((copy.downloadedBytes * 100ULL) / copy.totalBytes) : 0;
                    owner->aiStatusLbl.stringValue = hoverdict::macui::nsFromUtf8(
                        hoverdict::trFmtUtf8(lang, hoverdict::StrId::SetFooterDownloadingFmt, copy.displayName, std::to_string(pct)));
                } else if (copy.finished && copy.ok) {
                    auto installed = owner->modelMgr->scanInstalledModels();
                    for (const auto& m : installed) {
                        if (m.id == copy.modelId) {
                            owner->draftCfg.ai.enabled = true;
                            owner->draftCfg.ai.provider = "builtin_local";
                            hoverdict::ModelManager::applyLocalModelSelection(owner->draftCfg, &m, nullptr);
                            break;
                        }
                    }
                    owner->persistDraftProgress();
                    owner->aiStatusLbl.stringValue = hoverdict::macui::nsFromUtf8(
                        hoverdict::trFmtUtf8(lang, hoverdict::StrId::SetFooterDownloadedModelFmt, copy.displayName));
                } else if (copy.finished) {
                    owner->aiStatusLbl.stringValue = hoverdict::macui::nsFromUtf8(
                        hoverdict::trFmtUtf8(lang, hoverdict::StrId::SetFooterDownloadFailedFmt, copy.error));
                }
            });
        });
}

- (void)onAutoDetectOllama:(id)sender {
    (void)sender;
    if (!self.owner) return;
    const uint64_t reqGen = ++self.owner->cloudTestGen;
    auto token = self.owner->aliveToken;
    auto* owner = self.owner;
    hoverdict::UiLang lang = hoverdict::resolveUiLanguage(owner->draftCfg.uiLanguage);
    if (owner->aiStatusLbl) {
        owner->aiStatusLbl.stringValue = hoverdict::macui::nsFromUtf8(
            hoverdict::trUtf8(lang, hoverdict::StrId::SetStatusScanningExt));
    }
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        auto det = hoverdict::LocalRuntimeManager::probeExternalServers();
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!token->load(std::memory_order_acquire) || owner->cloudTestGen != reqGen || !owner->aiStatusLbl) return;
            hoverdict::UiLang l = hoverdict::resolveUiLanguage(owner->draftCfg.uiLanguage);
            if (det.found) {
                owner->draftCfg.ai.enabled = true;
                owner->draftCfg.ai.provider = "external_local";
                owner->draftCfg.ai.externalEndpoint = det.endpoint;
                if (!det.suggestedVlmModel.empty()) owner->draftCfg.ai.externalModel = det.suggestedVlmModel;
                else if (!det.models.empty()) owner->draftCfg.ai.externalModel = det.models[0];
                owner->persistDraftProgress();
                owner->aiStatusLbl.stringValue = hoverdict::macui::nsFromUtf8(
                    hoverdict::trFmtUtf8(l, hoverdict::StrId::SetStatusDetectedFmt,
                                         det.runtimeName + " (" + owner->draftCfg.ai.externalModel + ")"));
            } else {
                owner->aiStatusLbl.stringValue = hoverdict::macui::nsFromUtf8(
                    hoverdict::trUtf8(l, hoverdict::StrId::SetStatusNoExtFound));
            }
        });
    });
}

- (void)onChooseOfflineOnly:(id)sender {
    (void)sender;
    if (!self.owner) return;
    ++self.owner->cloudTestGen;
    self.owner->draftCfg.ai.enabled = false;
    self.owner->draftCfg.ai.provider = "off";
    self.owner->draftCfg.ai.mode = "off";
    self.owner->draftCfg.ai.managedLlama.autoStart = false;
    self.owner->draftCfg.ai.managedLlama.translateAutoStart = false;
    self.owner->persistDraftProgress();
    if (self.owner->aiStatusLbl) {
        hoverdict::UiLang lang = hoverdict::resolveUiLanguage(self.owner->draftCfg.uiLanguage);
        self.owner->aiStatusLbl.stringValue = hoverdict::macui::nsFromUtf8(
            hoverdict::trUtf8(lang, hoverdict::StrId::SetPipeOffline));
        self.owner->aiStatusLbl.textColor = [NSColor controlAccentColor];
    }
}

- (void)onCloudOfficialModeChanged:(id)sender {
    if (!self.owner || ![sender isKindOfClass:[NSSegmentedControl class]]) return;
    ++self.owner->cloudTestGen;
    if (self.owner->cloudKeyTf) {
        hoverdict::setCloudApiKeyForMode(
            self.owner->draftCfg.ai,
            self.owner->cloudOfficialMode,
            hoverdict::trimAscii(hoverdict::macui::utf8FromNs(self.owner->cloudKeyTf.stringValue)));
    }
    NSInteger seg = [(NSSegmentedControl*)sender selectedSegment];
    self.owner->cloudOfficialMode = (seg == 1)
        ? hoverdict::CloudApiMode::BailianOfficial
        : ((seg == 2) ? hoverdict::CloudApiMode::OpenAiOfficial : hoverdict::CloudApiMode::GeminiOfficial);
    const std::string nextKey = hoverdict::trimAscii(
        hoverdict::cloudApiKeyForMode(self.owner->draftCfg.ai, self.owner->cloudOfficialMode));
    if (!nextKey.empty()) {
        self.owner->draftCfg.ai.enabled = true;
        self.owner->draftCfg.ai.provider = "cloud_api";
        self.owner->draftCfg.ai.mode = "openai_api";
        self.owner->draftCfg.ai.managedLlama.autoStart = false;
        self.owner->draftCfg.ai.managedLlama.translateAutoStart = false;
        self.owner->draftCfg.ai.cloudVisionEnabled = true;
        hoverdict::activateCloudProfile(self.owner->draftCfg, self.owner->cloudOfficialMode);
    }
    self.owner->persistDraftProgress();
    self.owner->rebuildStep();
    if (self.owner->cloudKeyTf && self.owner->window) {
        [self.owner->window makeFirstResponder:self.owner->cloudKeyTf];
    }
}

- (void)controlTextDidChange:(NSNotification*)notification {
    if (!self.owner || !self.owner->cloudKeyTf || notification.object != self.owner->cloudKeyTf) return;
    ++self.owner->cloudTestGen;
    std::string key = hoverdict::trimAscii(hoverdict::macui::utf8FromNs(self.owner->cloudKeyTf.stringValue));
    hoverdict::UiLang lang = hoverdict::resolveUiLanguage(self.owner->draftCfg.uiLanguage);
    hoverdict::setCloudApiKeyForMode(self.owner->draftCfg.ai, self.owner->cloudOfficialMode, key);
    if (!key.empty()) {
        self.owner->draftCfg.ai.enabled = true;
        self.owner->draftCfg.ai.provider = "cloud_api";
        self.owner->draftCfg.ai.mode = "openai_api";
        self.owner->draftCfg.ai.managedLlama.autoStart = false;
        self.owner->draftCfg.ai.managedLlama.translateAutoStart = false;
        self.owner->draftCfg.ai.cloudVisionEnabled = true;
        hoverdict::activateCloudProfile(self.owner->draftCfg, self.owner->cloudOfficialMode);
        if (self.owner->aiStatusLbl) {
            self.owner->aiStatusLbl.stringValue = hoverdict::macui::nsFromUtf8(
                hoverdict::trUtf8(lang, hoverdict::settings_ui::onboardingCloudReadyId(self.owner->cloudOfficialMode)));
            self.owner->aiStatusLbl.textColor = [NSColor systemGreenColor];
        }
    } else {
        const hoverdict::CloudApiMode kModes[3] = {
            hoverdict::CloudApiMode::GeminiOfficial,
            hoverdict::CloudApiMode::BailianOfficial,
            hoverdict::CloudApiMode::OpenAiOfficial
        };
        bool fallbackActivated = false;
        for (hoverdict::CloudApiMode alt : kModes) {
            if (alt != self.owner->cloudOfficialMode &&
                !hoverdict::trimAscii(hoverdict::cloudApiKeyForMode(self.owner->draftCfg.ai, alt)).empty()) {
                self.owner->draftCfg.ai.enabled = true;
                self.owner->draftCfg.ai.provider = "cloud_api";
                self.owner->draftCfg.ai.mode = "openai_api";
                hoverdict::activateCloudProfile(self.owner->draftCfg, alt);
                fallbackActivated = true;
                break;
            }
        }
        if (!fallbackActivated &&
            self.owner->draftCfg.ai.effectiveProvider() == hoverdict::AiProvider::CloudApi &&
            self.owner->draftCfg.ai.isExplicitOfficialCloudMode()) {
            self.owner->draftCfg.ai.cloudApiKey.clear();
            self.owner->draftCfg.ai.provider = "builtin_local";
            self.owner->draftCfg.ai.mode = "local_vlm";
        }
        if (self.owner->aiStatusLbl) {
            self.owner->aiStatusLbl.stringValue = hoverdict::macui::nsFromUtf8(
                hoverdict::trFmtUtf8(lang, hoverdict::StrId::OnbMacStep3ModeFmt,
                                     hoverdict::localizedAiModeLabel(lang, self.owner->draftCfg)));
            self.owner->aiStatusLbl.textColor = [NSColor controlAccentColor];
        }
    }
    self.owner->persistDraftProgress();
}

- (void)onTestCloudKey:(id)sender {
    (void)sender;
    if (!self.owner) return;
    hoverdict::UiLang lang = hoverdict::resolveUiLanguage(self.owner->draftCfg.uiLanguage);
    std::string key = self.owner->cloudKeyTf
        ? hoverdict::trimAscii(hoverdict::macui::utf8FromNs(self.owner->cloudKeyTf.stringValue))
        : std::string{};
    if (key.empty()) {
        if (self.owner->aiStatusLbl) {
            self.owner->aiStatusLbl.stringValue = hoverdict::macui::nsFromUtf8(
                hoverdict::trUtf8(lang, hoverdict::StrId::SetStatusNeedApiKey));
            self.owner->aiStatusLbl.textColor = [NSColor systemOrangeColor];
        }
        if (self.owner->cloudKeyTf && self.owner->window) {
            [self.owner->window makeFirstResponder:self.owner->cloudKeyTf];
        }
        return;
    }

    hoverdict::setCloudApiKeyForMode(self.owner->draftCfg.ai, self.owner->cloudOfficialMode, key);
    self.owner->draftCfg.ai.enabled = true;
    self.owner->draftCfg.ai.provider = "cloud_api";
    self.owner->draftCfg.ai.mode = "openai_api";
    self.owner->draftCfg.ai.managedLlama.autoStart = false;
    self.owner->draftCfg.ai.managedLlama.translateAutoStart = false;
    self.owner->draftCfg.ai.cloudVisionEnabled = true;
    hoverdict::activateCloudProfile(self.owner->draftCfg, self.owner->cloudOfficialMode);
    self.owner->persistDraftProgress();

    if (self.owner->aiStatusLbl) {
        self.owner->aiStatusLbl.stringValue = hoverdict::macui::nsFromUtf8(
            hoverdict::trUtf8(lang, hoverdict::StrId::SetStatusTestingCloud));
        self.owner->aiStatusLbl.textColor = [NSColor secondaryLabelColor];
    }

    const auto& spec = hoverdict::officialCloudApiSpec(self.owner->cloudOfficialMode);
    const std::string ep = spec.endpoint;
    const std::string md = spec.primaryModel;
    const std::string trMd = spec.fastPipeline ? std::string(spec.translateModel) : std::string{};
    const std::string decMd = spec.fastPipeline ? std::string(spec.decisionModel) : std::string{};
    const uint64_t reqGen = ++self.owner->cloudTestGen;
    auto token = self.owner->aliveToken;
    auto* owner = self.owner;

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        std::string msg;
        bool ok = hoverdict::AiClient::testConnection(ep, md, key, msg);
        if (ok && !trMd.empty() && trMd != md && token->load(std::memory_order_acquire)) {
            std::string trMsg;
            if (!hoverdict::AiClient::testConnection(ep, trMd, key, trMsg)) {
                ok = false;
                msg = "Primary OK, translator " + trMsg;
            } else {
                msg += " \xC2\xB7 Translate OK";
            }
        }
        const bool distinctDec = !decMd.empty() &&
            (hoverdict::isGeminiDecisionsTarget(ep, decMd) ||
             hoverdict::isBailianDecisionsTarget(ep, decMd) ||
             (decMd != md && decMd != trMd));
        if (ok && distinctDec && token->load(std::memory_order_acquire)) {
            std::string decMsg;
            if (!hoverdict::testDecisionConnection(ep, decMd, key, decMsg)) {
                ok = false;
                msg = "Primary OK, decision " + decMsg;
            } else {
                msg += " \xC2\xB7 Decision OK";
            }
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!token->load(std::memory_order_acquire) || owner->cloudTestGen != reqGen || !owner->aiStatusLbl) return;
            owner->aiStatusLbl.stringValue = hoverdict::macui::nsFromUtf8(msg);
            owner->aiStatusLbl.textColor = ok ? [NSColor systemGreenColor] : [NSColor systemRedColor];
        });
    });
}

- (void)windowWillClose:(NSNotification*)notification {
    (void)notification;
    if (self.owner) {
        self.owner->open = false;
        if (self.owner->window) [self.owner->window makeFirstResponder:nil];
        self.owner->persistDraftProgress();
        self.owner->stopPermTimer();
        if (self.owner->onClosed) self.owner->onClosed();
    }
}

- (void)windowDidMiniaturize:(NSNotification*)notification {
    (void)notification;
    if (self.owner) {
        if (self.owner->window) [self.owner->window makeFirstResponder:nil];
        self.owner->stopPermTimer();
    }
}

- (void)windowDidDeminiaturize:(NSNotification*)notification {
    (void)notification;
    if (self.owner && self.owner->open) {
        self.owner->pollPermissions();
        self.owner->syncPermTimer();
    }
}

- (void)applicationDidHide:(NSNotification*)notification {
    (void)notification;
    if (self.owner) {
        if (self.owner->window) [self.owner->window makeFirstResponder:nil];
        self.owner->stopPermTimer();
    }
}

- (void)applicationDidUnhide:(NSNotification*)notification {
    (void)notification;
    if (self.owner && self.owner->open) {
        self.owner->pollPermissions();
        self.owner->syncPermTimer();
    }
}

@end

namespace hoverdict {

MacOnboardingWindow::MacOnboardingWindow() : impl_(std::make_unique<Impl>()) {}
MacOnboardingWindow::~MacOnboardingWindow() { close(); }

void MacOnboardingWindow::show(const AppConfig& currentCfg,
                               DictDownloader* dictDownloader,
                               ModelManager* modelMgr,
                               FinishCallback onFinish,
                               std::function<void()> onPermissionsGranted,
                               ProgressCallback onSaveProgress) {
    @autoreleasepool {
        impl_->draftCfg = currentCfg;
        syncCloudProfilesOnLoad(impl_->draftCfg);
        const CloudApiMode inferred = inferCloudApiMode(impl_->draftCfg.ai);
        impl_->cloudOfficialMode = (inferred == CloudApiMode::OpenAiOfficial)
            ? CloudApiMode::OpenAiOfficial
            : (inferred == CloudApiMode::BailianOfficial ? CloudApiMode::BailianOfficial : CloudApiMode::GeminiOfficial);
        impl_->dictDl = dictDownloader;
        impl_->modelMgr = modelMgr;
        impl_->onFinish = std::move(onFinish);
        impl_->onPermissionsGranted = std::move(onPermissionsGranted);
        impl_->onSaveProgress = std::move(onSaveProgress);
        impl_->step = currentCfg.onboardingCompleted ? 0 : std::clamp(currentCfg.onboardingStep, 0, 3);
        impl_->open = true;
        impl_->ensureWindow();
        impl_->rebuildStep();
        macui::presentStandardWindow(impl_->window);
        impl_->syncPermTimer();
    }
}

void MacOnboardingWindow::close() {
    @autoreleasepool {
        if (impl_) {
            impl_->open = false;
            impl_->stopPermTimer();
            if (impl_->window) {
                [impl_->window makeFirstResponder:nil];
                [impl_->window orderOut:nil];
            }
        }
    }
}

void MacOnboardingWindow::setClosedCallback(std::function<void()> cb) {
    if (impl_) impl_->onClosed = std::move(cb);
}

void MacOnboardingWindow::syncRuntimeState(const AppConfig& liveCfg) {
    if (impl_) syncRuntimeOverlayState(impl_->draftCfg, liveCfg);
}

bool MacOnboardingWindow::isOpen() const {
    return impl_ && impl_->open;
}

bool MacOnboardingWindow::isVisible() const {
    return impl_ && impl_->window && impl_->window.isVisible;
}

void MacOnboardingWindow::refreshPermissions() {
    @autoreleasepool {
        if (impl_ && impl_->open && impl_->window && impl_->window.isVisible &&
            !impl_->window.isMiniaturized && ![NSApp isHidden]) {
            impl_->pollPermissions();
            impl_->syncPermTimer();
        }
    }
}

} // namespace hoverdict
