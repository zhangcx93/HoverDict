#include "ai/local_runtime.h"
#include "app/lookup_orchestrator.h"
#include "audio/tts_engine.h"
#include "capture/macos/screen_capture_mac.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/i18n.h"
#include "common/latest_worker.h"
#include "common/log.h"
#include "dict/dict_manager.h"
#include "input/hotkey_monitor.h"
#include "ocr/cjk_glyph_matcher.h"
#include "ocr/macos/vision_ocr.h"
#include "platform/platform.h"
#include "ui/macos/macos_presenters.h"

#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>

#include <cstring>
#include <memory>

namespace hoverdict {

class MacHoverDictController {
public:
    bool init(bool preview) {
        std::string dataDir = platform::getUserDataDirUtf8();
        ensureDirRecursiveUtf8(dataDir);
        Logger::instance().initUtf8(platform::getAppCacheDirUtf8() + "/hoverdict.log");
        logInfo("HoverDict macOS starting...");

        configPath_ = getDefaultConfigPathUtf8();
        if (!loadConfigUtf8(configPath_, cfg_)) {
            applyFreshInstallLanguageDefaults(cfg_);
            cfg_.ai.managedLlama.serverExe = platform::defaultLlamaServerRelPath();
            saveConfigUtf8(configPath_, cfg_);
        }

        popup_.setSpeakCallback([this](const std::string& text) { return tts_.speakAsync(text); });
        popup_.setStateCallback([this](bool vis, const RectI& card, const RectI& word,
                                       bool isNewShow, bool pinned, bool requireEnter) {
            hotkeys_.updatePopupState(vis, card, word, isNewShow, pinned, requireEnter);
        });

        lookup_.attach({
            &capture_, &ocr_, &cjkGlyphMatcher_, &dictMgr_, &popup_, &wordHighlight_, &cfg_,
            [this](UiEvent ev) {
                auto sharedEv = std::make_shared<UiEvent>(std::move(ev));
                dispatch_async(dispatch_get_main_queue(), ^{
                    handleUiEvent(std::move(*sharedEv));
                });
            }
        });
        lookup_.start();
        bgWorker_.start();
        tts_.start([](uint64_t, bool) {});

        bgWorker_.submit([this, paths = cfg_.dictionaries](const std::atomic<bool>&) {
            dictMgr_.loadFromPaths(paths);
        });

        hotkeys_.start([this](const HookEvent& ev) {
            HookEvent copy = ev;
            dispatch_async(dispatch_get_main_queue(), ^{
                handleHookEvent(copy);
            });
        }, cfg_);

        if (preview) {
            triggerPreview();
        }
        return true;
    }

    void triggerPreview() {
        lookup_.triggerPreviewCard([this](BoundedTaskWorker::Task t) { bgWorker_.submit(std::move(t)); });
    }

    void shutdown() {
        hotkeys_.stop();
        lookup_.stop();
        cjkGlyphMatcher_.stop();
        tts_.stop();
        bgWorker_.stop();
        localRuntime_.stopManagedLlama();
        Logger::instance().shutdown();
    }

private:
    void handleHookEvent(const HookEvent& ev) {
        switch (ev.kind) {
            case HookEventKind::Prefetch:
                lookup_.beginPrefetchAt(ev.point.x, ev.point.y);
                break;
            case HookEventKind::CancelPrefetch:
                lookup_.cancelPrefetch();
                break;
            case HookEventKind::Trigger:
                lookup_.onHoldTriggeredAt(ev.point.x, ev.point.y);
                break;
            case HookEventKind::Dismiss:
                lookup_.onPopupDismissed(ev.dismissReason == DismissReason::Escape);
                break;
            case HookEventKind::RegionCommit:
                lookup_.startParagraphTranslate(ev.rect);
                break;
            default:
                break;
        }
    }

    void handleUiEvent(UiEvent ev) {
        switch (ev.kind) {
            case UiEvent::Kind::OfflineReady:
                if (ev.offline) lookup_.handleOfflineReady(std::move(ev.offline));
                break;
            case UiEvent::Kind::LookupMissed:
                lookup_.handleLookupMissed(ev.requestId, ev.flag);
                break;
            case UiEvent::Kind::AiResult:
                if (ev.ai) lookup_.handleAiResult(std::move(ev.ai));
                break;
            case UiEvent::Kind::AiDone:
                lookup_.handleAiDone(ev.requestId, ev.flag, ev.text);
                break;
            case UiEvent::Kind::ParagraphStarted:
                if (ev.paragraph) lookup_.handleParagraphStarted(std::move(ev.paragraph));
                break;
            case UiEvent::Kind::ParagraphChunk:
                lookup_.handleParagraphChunk(ev.requestId, ev.text);
                break;
            case UiEvent::Kind::ParagraphDone:
                lookup_.handleParagraphDone(ev.requestId, ev.flag, ev.text, ev.extraText);
                break;
            default:
                break;
        }
    }

    std::string configPath_;
    AppConfig cfg_;
    MacScreenCapture capture_;
    VisionOcrEngine ocr_;
    CjkGlyphMatcher cjkGlyphMatcher_;
    DictManager dictMgr_;
    MacPopupPresenter popup_;
    MacWordHighlightPresenter wordHighlight_;
    TtsEngine tts_;
    HotkeyMonitor hotkeys_;
    LocalRuntimeManager localRuntime_;
    BoundedTaskWorker bgWorker_;
    LookupOrchestrator lookup_;
};

} // namespace hoverdict

@interface HoverDictAppDelegate : NSObject <NSApplicationDelegate>
@property (nonatomic, strong) NSStatusItem* statusItem;
@property (nonatomic, assign) hoverdict::MacHoverDictController* controller;
@property (nonatomic, assign) bool previewMode;
@end

@implementation HoverDictAppDelegate

- (void)applicationDidFinishLaunching:(NSNotification*)notification {
    (void)notification;
    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    self.statusItem.button.title = @"H";

    NSMenu* menu = [[NSMenu alloc] initWithTitle:@"HoverDict"];
    [menu addItemWithTitle:@"Preview Popup" action:@selector(onPreview:) keyEquivalent:@"p"];
    [menu addItem:[NSMenuItem separatorItem]];
    [menu addItemWithTitle:@"Quit HoverDict" action:@selector(onQuit:) keyEquivalent:@"q"];
    for (NSMenuItem* item in menu.itemArray) item.target = self;
    self.statusItem.menu = menu;

    self.controller->init(self.previewMode);
}

- (void)applicationWillTerminate:(NSNotification*)notification {
    (void)notification;
    if (self.controller) self.controller->shutdown();
}

- (void)onPreview:(id)sender {
    (void)sender;
    if (self.controller) self.controller->triggerPreview();
}

- (void)onQuit:(id)sender {
    (void)sender;
    [NSApp terminate:nil];
}

@end

int main(int argc, const char* argv[]) {
    bool preview = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--preview") == 0) preview = true;
    }

    @autoreleasepool {
        NSApplication* app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];

        hoverdict::MacHoverDictController controller;
        HoverDictAppDelegate* delegate = [[HoverDictAppDelegate alloc] init];
        delegate.controller = &controller;
        delegate.previewMode = preview;
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
